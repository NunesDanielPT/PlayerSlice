#include "video/VideoPlayer.h"
#include "core/Log.h"
#include "core/ThreadPool.h"
#include "core/Settings.h"
#include "audio/AudioEngine.h"
#include "gfx/TextRender.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
}
#include <hap.h>
#include <deque>
#include <functional>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace ps {

// ===========================================================================
// VideoSystem
// ===========================================================================
static AVBufferRef* g_hwDevice = nullptr;
static std::atomic<int> g_pendingDeletes{0};

static void ffLog(void* avcl, int level, const char* fmt, va_list vl) {
    if (level > AV_LOG_WARNING) return;
    char line[1024]; int prefix = 1;
    av_log_format_line2(avcl, level, fmt, vl, line, sizeof(line), &prefix);
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    if (level <= AV_LOG_ERROR) PS_ERROR("ffmpeg: %s", line);
    else                       PS_WARN("ffmpeg: %s", line);
}

static void lockCtx(void* p)   { static_cast<std::recursive_mutex*>(p)->lock(); }
static void unlockCtx(void* p) { static_cast<std::recursive_mutex*>(p)->unlock(); }

bool VideoSystem::init() {
    av_log_set_level(AV_LOG_WARNING);
    av_log_set_callback(ffLog);

    g_hwDevice = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (g_hwDevice) {
        auto* dc = reinterpret_cast<AVHWDeviceContext*>(g_hwDevice->data);
        auto* d3d = static_cast<AVD3D11VADeviceContext*>(dc->hwctx);
        d3d->device = gfx().dev();
        d3d->device->AddRef();
        d3d->lock = lockCtx;
        d3d->unlock = unlockCtx;
        d3d->lock_ctx = &gfx().ctxMutex();
        if (av_hwdevice_ctx_init(g_hwDevice) < 0) {
            PS_WARN("D3D11VA indisponível — vídeos H.264/H.265 serão descodificados pela CPU");
            av_buffer_unref(&g_hwDevice);
        } else {
            PS_INFO("Descodificação por hardware D3D11VA ativa");
        }
    }
    return true;
}

void VideoSystem::shutdown() {
    // esperar (até 3 s) pelos players a serem destruídos em segundo plano
    for (int i = 0; i < 300 && g_pendingDeletes.load() > 0; ++i) Sleep(10);
    av_buffer_unref(&g_hwDevice);
}
AVBufferRef* VideoSystem::hwDevice() { return g_hwDevice; }

// ===========================================================================
// helpers
// ===========================================================================
static bool hapFormatToDxgi(unsigned hf, DXGI_FORMAT& fmt, unsigned& blockBytes) {
    switch (hf) {
    case HapTextureFormat_RGB_DXT1:        fmt = DXGI_FORMAT_BC1_UNORM; blockBytes = 8;  return true;
    case HapTextureFormat_RGBA_DXT5:       fmt = DXGI_FORMAT_BC3_UNORM; blockBytes = 16; return true;
    case HapTextureFormat_YCoCg_DXT5:      fmt = DXGI_FORMAT_BC3_UNORM; blockBytes = 16; return true;
    case HapTextureFormat_A_RGTC1:         fmt = DXGI_FORMAT_BC4_UNORM; blockBytes = 8;  return true;
    case HapTextureFormat_RGBA_BPTC_UNORM: fmt = DXGI_FORMAT_BC7_UNORM; blockBytes = 16; return true;
    case HapTextureFormat_RGB_BPTC_UNSIGNED_FLOAT: fmt = DXGI_FORMAT_BC6H_UF16; blockBytes = 16; return true;
    case HapTextureFormat_RGB_BPTC_SIGNED_FLOAT:   fmt = DXGI_FORMAT_BC6H_SF16; blockBytes = 16; return true;
    default: return false;
    }
}

static void hapParallel(HapDecodeWorkFunction function, void* p, unsigned int count, void*) {
    ThreadPool::get().parallelFor(count, [&](unsigned i) { function(p, i); });
}

static enum AVPixelFormat getHwFormat(AVCodecContext* ctx, const enum AVPixelFormat* fmts) {
    for (const enum AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p)
        if (*p == AV_PIX_FMT_D3D11) return *p;
    PS_WARN("Descodificador sem suporte D3D11 para este ficheiro — a usar CPU");
    return avcodec_default_get_format(ctx, fmts);
}

static bool codecLikesHw(AVCodecID id) {
    switch (id) {
    case AV_CODEC_ID_H264: case AV_CODEC_ID_HEVC: case AV_CODEC_ID_VP9:
    case AV_CODEC_ID_AV1:  case AV_CODEC_ID_MPEG2VIDEO: case AV_CODEC_ID_VC1:
        return true;
    default: return false;
    }
}

static std::string codecName(AVCodecID id, const char* fallback) {
    switch (id) {
    case AV_CODEC_ID_H264: return "H.264";
    case AV_CODEC_ID_HEVC: return "H.265";
    case AV_CODEC_ID_PRORES: return "ProRes";
    case AV_CODEC_ID_DNXHD: return "DNxHD/HR";
    default: break;
    }
    const AVCodecDescriptor* d = avcodec_descriptor_get(id);
    return d ? d->name : fallback;
}

// ===========================================================================
// VideoPlayer
// ===========================================================================
VideoPlayer::Frame::~Frame() { if (hw) av_frame_free(&hw); }


VideoPlayer::VideoPlayer(const std::string& pathUtf8, LoopMode loop, float speed, double trimIn, double trimOut)
    : m_path(pathUtf8), m_loop(loop), m_speed(speed) {
    m_in = std::max(0.0, trimIn);
    m_out = trimOut > 0 ? std::max(trimOut, m_in.load() + 0.04) : 0.0;
    m_maxQueue = (size_t)std::clamp(settings().decodeBuffer, 3, 16);
    m_audio = AudioEngine::get().createSource();
    if (isSyntheticPath(m_path)) {
        // gerador / texto: sem ficheiro nem descodificador
        m_synthetic = true;
        m_state = State::Playing;
        std::lock_guard<std::mutex> lk(m_mtx);
        m_info.codec = isTextPath(m_path) ? "Texto" : "Gerador";
        return;
    }
    m_thread = std::thread([this] { threadMain(); });
}

VideoPlayer::~VideoPlayer() {
    if (m_audio) m_audio->setMix(0, 0, 0, false);   // calar já
    m_stop = true;
    m_cv.notify_all();
    if (m_thread.joinable()) m_thread.join();
    std::lock_guard<std::mutex> lk(m_mtx);
    for (auto& f : m_queue) if (f->hw) av_frame_free(&f->hw);
    m_queue.clear();
}

void VideoPlayer::destroyAsync(std::unique_ptr<VideoPlayer> p) {
    if (!p) return;
    p->m_stop = true;
    p->m_cv.notify_all();
    VideoPlayer* raw = p.release();
    g_pendingDeletes++;
    std::thread([raw] { delete raw; g_pendingDeletes--; }).detach();
}

bool VideoPlayer::finished() const {
    if (m_loop.load() == LoopMode::Loop) return false;
    std::lock_guard<std::mutex> lk(m_mtx);
    return m_eof.load() && m_queue.empty() && m_started;
}

std::string VideoPlayer::error() const { std::lock_guard<std::mutex> lk(m_mtx); return m_error; }
MediaInfo VideoPlayer::info() const { std::lock_guard<std::mutex> lk(m_mtx); return m_info; }
int VideoPlayer::queued() const { std::lock_guard<std::mutex> lk(m_mtx); return (int)m_queue.size(); }

void VideoPlayer::fail(const std::string& msg) {
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_error = msg;
    }
    m_state = State::Error;
    PS_ERROR("%s — %s", msg.c_str(), m_path.c_str());
}

void VideoPlayer::restart() {
    m_gen++;
    m_restartReq = true;
    m_cv.notify_all();
    m_started = false;
}

void VideoPlayer::chase(double t) {
    m_chase = true;
    m_chaseT = t;
}

void VideoPlayer::renderSynthetic(const Clip& c, int w, int h, double timeSec, double beats, const std::vector<float>* polys) {
    if (!m_synthetic || w <= 0 || h <= 0) return;
    Gfx& G = gfx();
    if (isTextPath(m_path)) {
        const TextParams& t = c.txt;
        char sz[96];
        snprintf(sz, sizeof(sz), "|%d|%d|%.2f|%d|%d|%08x|%d", w, h, t.size, t.bold, t.italic, t.color, t.align);
        std::string key = t.text + "|" + t.font + sz;
        if (key != m_textKey || !m_tex.valid()) {
            std::vector<uint8_t> px;
            if (renderTextRGBA(t, w, h, px)) {
                D3D11_TEXTURE2D_DESC td{};
                td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
                td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                D3D11_SUBRESOURCE_DATA sd{px.data(), (UINT)w * 4, 0};
                VideoTexture nt;
                if (SUCCEEDED(G.dev()->CreateTexture2D(&td, &sd, &nt.tex[0])) &&
                    SUCCEEDED(G.dev()->CreateShaderResourceView(nt.tex[0].Get(), nullptr, &nt.srv[0]))) {
                    nt.fmt = td.Format; nt.w = w; nt.h = h;
                    m_tex = nt;
                }
            }
            m_textKey = key;
        }
    } else {
        if (!m_genRT.valid() || m_genRT.w != w || m_genRT.h != h) {
            if (!G.createRT(m_genRT, w, h)) return;
            m_tex = {};
            m_tex.tex[0] = m_genRT.tex; m_tex.srv[0] = m_genRT.srv;
            m_tex.fmt = DXGI_FORMAT_R8G8B8A8_UNORM; m_tex.w = w; m_tex.h = h;
        }
        const GenParams& g = c.gen;
        QuadParams q;
        const float pos[4][2] = {{-1, 1}, {1, 1}, {-1, -1}, {1, -1}};
        memcpy(q.pos, pos, sizeof(pos));
        q.ps = PSKind::Gen;
        q.blend = Blend::Opaque;
        q.fxA[0] = (float)g.type; q.fxA[1] = g.speed; q.fxA[2] = g.size; q.fxA[3] = g.intensity;
        q.fxA[4] = g.complexity; q.fxA[5] = std::clamp(g.beatDiv, 0.0625f, 16.f); q.fxA[6] = g.beatSync ? 1.f : 0.f; q.fxA[7] = g.pulse;
        q.fxA[8] = g.transparent ? 1.f : 0.f;
        q.fxA[9] = (float)g.mode; q.fxA[10] = (float)std::clamp(g.traces, 1, 4); q.fxA[11] = g.fill;
        if (polys && !polys->empty()) { q.polys = polys->data(); q.polyCount = (int)(polys->size() / 8); }
        q.color[0] = (g.colorA & 0xFF) / 255.f; q.color[1] = ((g.colorA >> 8) & 0xFF) / 255.f; q.color[2] = ((g.colorA >> 16) & 0xFF) / 255.f; q.color[3] = 1;
        q.adjust[0] = (g.colorB & 0xFF) / 255.f; q.adjust[1] = ((g.colorB >> 8) & 0xFF) / 255.f; q.adjust[2] = ((g.colorB >> 16) & 0xFF) / 255.f;
        q.vid[0] = (float)std::fmod(timeSec, 100000.0); q.vid[1] = (float)std::fmod(beats, 65536.0); q.vid[2] = (float)w; q.vid[3] = (float)h;
        G.setTarget(m_genRT.rtv.Get(), w, h);
        G.clear(m_genRT.rtv.Get(), 0, 0, 0, 0);
        G.drawQuad(q);
    }
    if (!m_tex.valid()) return;
    m_psKind = PSKind::RGBA;
    m_uvMax[0] = m_uvMax[1] = 1;
    m_hasFrame = true;
    std::lock_guard<std::mutex> lk(m_mtx);
    m_info.width = m_tex.w; m_info.height = m_tex.h;
}

void VideoPlayer::setSpeed(float s) {
    // rebase do relógio para não saltar
    if (m_started) {
        double now = nowSeconds();
        m_clockT = m_clockT + (now - m_clockBase) * (m_paused ? 0.0 : m_speed.load());
        m_clockBase = now;
    }
    m_speed = std::clamp(s, 0.0f, 8.0f);
}

void VideoPlayer::setPaused(bool p) {
    if (p == m_paused) return;
    if (m_started) {
        double now = nowSeconds();
        m_clockT = m_clockT + (now - m_clockBase) * (m_paused ? 0.0 : m_speed.load());
        m_clockBase = now;
    }
    m_paused = p;
}

void VideoPlayer::seek(double t) {
    m_seekT = std::max(0.0, t);
    m_gen++;
    m_seekReq = true;
    m_started = false;          // o relógio recomeça no primeiro frame depois do salto
    m_cv.notify_all();
}

void VideoPlayer::setTrim(double in, double out) {
    in = std::max(0.0, in);
    out = out > 0 ? std::max(out, in + 0.04) : 0.0;
    if (std::fabs(in - m_in.load()) < 1e-6 && std::fabs(out - m_out.load()) < 1e-6) return;
    m_in = in; m_out = out;
}

double VideoPlayer::trimLength() const {
    double d;
    { std::lock_guard<std::mutex> lk(m_mtx); d = m_info.duration; }
    double out = m_out.load();
    double end = out > 0 ? (d > 0 ? std::min(out, d) : out) : d;
    return std::max(0.0, end - m_in.load());
}

std::unique_ptr<VideoPlayer::Frame> VideoPlayer::takeFree() {
    std::lock_guard<std::mutex> lk(m_mtx);
    if (!m_free.empty()) {
        auto f = std::move(m_free.back());
        m_free.pop_back();
        return f;
    }
    return std::make_unique<Frame>();
}

void VideoPlayer::recycle(std::unique_ptr<Frame> f) {
    if (f->hw) av_frame_free(&f->hw);
    std::lock_guard<std::mutex> lk(m_mtx);
    if (m_free.size() < 4) m_free.push_back(std::move(f));
}

void VideoPlayer::pushFrame(std::unique_ptr<Frame> f) {
    std::lock_guard<std::mutex> lk(m_mtx);
    m_queue.push_back(std::move(f));
}

void VideoPlayer::threadMain() {
    using SetDescFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    static auto setDesc = (SetDescFn)(void*)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription");
    if (setDesc) setDesc(GetCurrentThread(), L"PLAYERSLICE decoder");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    try {
        openAndRun();
    } catch (const std::exception& e) {
        fail(std::string("Exceção no descodificador: ") + e.what());
    } catch (...) {
        fail("Exceção desconhecida no descodificador");
    }
}

namespace {
struct FFGuard {
    AVFormatContext* fmt = nullptr;
    AVCodecContext* dec = nullptr;
    AVPacket* pkt = nullptr;
    AVFrame* fr = nullptr;
    SwsContext* sws = nullptr;
    AVCodecContext* adec = nullptr;
    SwrContext* swr = nullptr;
    AVFrame* afr = nullptr;
    ~FFGuard() {
        if (swr) swr_free(&swr);
        if (afr) av_frame_free(&afr);
        if (adec) avcodec_free_context(&adec);
        if (sws) sws_free_context(&sws);
        if (fr) av_frame_free(&fr);
        if (pkt) av_packet_free(&pkt);
        if (dec) avcodec_free_context(&dec);
        if (fmt) avformat_close_input(&fmt);
    }
};
}

bool VideoPlayer::openAndRun() {
    FFGuard g;
    char errbuf[256];

    int r = avformat_open_input(&g.fmt, m_path.c_str(), nullptr, nullptr);
    if (r < 0) { av_strerror(r, errbuf, sizeof(errbuf)); fail(std::string("Não foi possível abrir: ") + errbuf); return false; }
    avformat_find_stream_info(g.fmt, nullptr);

    int vs = av_find_best_stream(g.fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vs < 0) { fail("O ficheiro não tem vídeo"); return false; }
    // som: a faixa de áudio principal (se a placa de som estiver a funcionar)
    int as = av_find_best_stream(g.fmt, AVMEDIA_TYPE_AUDIO, -1, vs, nullptr, 0);
    int outRate = AudioEngine::get().sampleRate();
    if (as >= 0) {
        AVCodecParameters* ap = g.fmt->streams[as]->codecpar;
        const AVCodec* acodec = avcodec_find_decoder(ap->codec_id);
        bool ok = acodec != nullptr;
        if (ok) { g.adec = avcodec_alloc_context3(acodec); ok = g.adec && avcodec_parameters_to_context(g.adec, ap) >= 0; }
        if (ok) { g.adec->thread_count = 1; ok = avcodec_open2(g.adec, acodec, nullptr) >= 0; }
        if (ok) {
            AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
            ok = swr_alloc_set_opts2(&g.swr, &stereo, AV_SAMPLE_FMT_FLT, outRate, &g.adec->ch_layout, g.adec->sample_fmt, g.adec->sample_rate, 0, nullptr) >= 0 &&
                 swr_init(g.swr) >= 0;
        }
        if (ok) {
            g.afr = av_frame_alloc();
            m_audio->m_rate = outRate;
            std::lock_guard<std::mutex> lk(m_mtx);
            m_info.audioChannels = g.adec->ch_layout.nb_channels;
            m_info.audioRate = g.adec->sample_rate;
            m_info.audioCodec = acodec->long_name ? acodec->long_name : acodec->name;
        } else {
            PS_WARN("Som não suportado em %s", m_path.c_str());
            as = -1;
        }
    }
    for (unsigned i = 0; i < g.fmt->nb_streams; ++i)
        if ((int)i != vs && (int)i != as) g.fmt->streams[i]->discard = AVDISCARD_ALL;

    AVStream* st = g.fmt->streams[vs];
    AVCodecParameters* par = st->codecpar;
    const AVRational tb = st->time_base;
    const int64_t startPts = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
    double fps = av_q2d(st->avg_frame_rate);
    if (fps <= 0 || fps > 1000) fps = av_q2d(st->r_frame_rate);
    if (fps <= 0 || fps > 1000) fps = 25.0;
    const double frameDur = 1.0 / fps;
    double duration = st->duration != AV_NOPTS_VALUE ? st->duration * av_q2d(tb)
                    : (g.fmt->duration > 0 ? g.fmt->duration / (double)AV_TIME_BASE : 0);

    const bool isHap = par->codec_id == AV_CODEC_ID_HAP;
    DecodePath path = isHap ? DecodePath::Hap : DecodePath::Software;
    std::string codecLabel;

    if (!isHap) {
        const AVCodec* codec = avcodec_find_decoder(par->codec_id);
        if (!codec) { fail("Codec não suportado"); return false; }
        g.dec = avcodec_alloc_context3(codec);
        avcodec_parameters_to_context(g.dec, par);
        g.dec->pkt_timebase = tb;

        bool hw = false;
        if (settings().hwDecode && VideoSystem::hwDevice() && codecLikesHw(par->codec_id)) {
            for (int i = 0;; ++i) {
                const AVCodecHWConfig* c = avcodec_get_hw_config(codec, i);
                if (!c) break;
                if (c->device_type == AV_HWDEVICE_TYPE_D3D11VA && (c->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) { hw = true; break; }
            }
        }
        if (hw) {
            g.dec->hw_device_ctx = av_buffer_ref(VideoSystem::hwDevice());
            g.dec->get_format = getHwFormat;
            g.dec->extra_hw_frames = (int)m_maxQueue + 4;
            g.dec->thread_count = 1;
            path = DecodePath::Hardware;
        } else {
            g.dec->thread_count = 0;  // automático
            g.dec->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
        }
        r = avcodec_open2(g.dec, codec, nullptr);
        if (r < 0) { av_strerror(r, errbuf, sizeof(errbuf)); fail(std::string("Erro a abrir o descodificador: ") + errbuf); return false; }
        codecLabel = codecName(par->codec_id, codec->name);
    } else {
        codecLabel = "HAP";
        if (par->codec_tag == MKTAG('H', 'a', 'p', '5')) codecLabel = "HAP Alpha";
        else if (par->codec_tag == MKTAG('H', 'a', 'p', 'Y')) codecLabel = "HAP Q";
        else if (par->codec_tag == MKTAG('H', 'a', 'p', 'M')) codecLabel = "HAP Q Alpha";
        else if (par->codec_tag == MKTAG('H', 'a', 'p', '7')) codecLabel = "HAP R";
    }

    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_info.width = par->width;
        m_info.height = par->height;
        m_info.fps = fps;
        m_info.duration = duration;
        m_info.codec = codecLabel + (path == DecodePath::Hardware ? " (GPU)" : path == DecodePath::Software ? " (CPU)" : "");
    }
    PS_INFO("Abrir %s — %dx%d %.2ffps %s", m_path.c_str(), par->width, par->height, fps, m_info.codec.c_str());

    g.pkt = av_packet_alloc();
    g.fr = av_frame_alloc();

    // relógio e loops
    double loopOffset = 0;
    double loopLen = duration > 0 ? duration : 0;
    double maxRelT = 0;
    double lastT = -frameDur;
    int consecutiveErrors = 0;
    bool firstPushed = false;
    double seekTarget = -1;      // depois de um salto: ignorar frames antes deste tempo
    int gen = m_gen.load();
    int swW = 0, swH = 0, swFmt = -1;
    const YuvMatrix yuv709 = makeYuvMatrix(true, false), yuv601 = makeYuvMatrix(false, false);
    const YuvMatrix yuv709f = makeYuvMatrix(true, true), yuv601f = makeYuvMatrix(false, true);

    bool hitOut = false;           // passou o Trim Out → tratar como fim do ficheiro
    auto relTime = [&](int64_t pts) -> double {
        if (pts == AV_NOPTS_VALUE) return lastT + frameDur - loopOffset;
        return (pts - startPts) * av_q2d(tb) - m_in.load();   // relativo ao Trim In
    };
    auto pastOut = [&](double rel) {
        double out = m_out.load();
        return out > 0 && rel + m_in.load() >= out - frameDur * 0.25;
    };

    const double vStart = startPts * av_q2d(tb);
    const AVRational atb = as >= 0 ? g.fmt->streams[as]->time_base : AVRational{1, 1};
    std::vector<float> abuf;
    double aNext = 0;
    double aLast = -1e9;                  // fim do último som entregue (tempo do clip, com loops)
    // pacotes de vídeo lidos à frente (ficheiros com o som intercalado em blocos grandes)
    std::deque<AVPacket*> vpend;
    bool eofPending = false;
    auto clearPend = [&] {
        for (auto* pk : vpend) av_packet_free(&pk);
        vpend.clear();
        eofPending = false;
    };
    struct PendGuard { std::function<void()> f; ~PendGuard() { f(); } } pendGuard{clearPend};
    auto audioPacket = [&](AVPacket* pk) {
        if (!g.adec) return;
        if (avcodec_send_packet(g.adec, pk) < 0) return;
        while (avcodec_receive_frame(g.adec, g.afr) >= 0) {
            double rel = g.afr->best_effort_timestamp != AV_NOPTS_VALUE ? g.afr->best_effort_timestamp * av_q2d(atb) - vStart - m_in.load() : aNext;
            aNext = rel + (double)g.afr->nb_samples / std::max(1, g.afr->sample_rate);
            double out = m_out.load();
            bool keep = rel >= -0.5 && !(out > 0 && rel + m_in.load() >= out);
            if (keep) {
                int maxOut = swr_get_out_samples(g.swr, g.afr->nb_samples) + 32;
                abuf.resize((size_t)maxOut * 2);
                uint8_t* outp[1] = {(uint8_t*)abuf.data()};
                int n = swr_convert(g.swr, outp, maxOut, (const uint8_t**)g.afr->extended_data, g.afr->nb_samples);
                if (n > 0) {
                    m_audio->push(rel + loopOffset, abuf.data(), n);
                    aLast = rel + loopOffset + (double)n / std::max(1, outRate);
                }
            }
            av_frame_unref(g.afr);
        }
    };
    auto audioReset = [&](bool clearChunks) {
        if (g.adec) avcodec_flush_buffers(g.adec);
        if (clearChunks) m_audio->clear();
    };

    auto clearQueue = [&] {
        std::deque<std::unique_ptr<Frame>> old;
        { std::lock_guard<std::mutex> lk(m_mtx); old.swap(m_queue); }
        for (auto& f : old) recycle(std::move(f));
    };

    auto seekStart = [&] {
        double in = m_in.load();
        av_seek_frame(g.fmt, vs, startPts + (int64_t)(in / av_q2d(tb)), AVSEEK_FLAG_BACKWARD);
        if (g.dec) avcodec_flush_buffers(g.dec);
        audioReset(false);
        hitOut = false;
    };

    auto emitDecoded = [&](AVFrame* fr) {
        double rel = relTime(fr->best_effort_timestamp);
        if (rel < -frameDur * 0.5) return;                 // antes do Trim In (depois de um salto)
        if (pastOut(rel)) { hitOut = true; return; }
        double t = rel + loopOffset;
        maxRelT = std::max(maxRelT, rel);
        lastT = t;
        if (seekTarget >= 0) { if (t < seekTarget - frameDur * 0.5) return; seekTarget = -1; }
        // descartar frames muito atrasados (exceto o primeiro)
        if (firstPushed && t < m_playhead.load() - frameDur * 1.5) { m_dropped++; return; }

        auto f = takeFree();
        f->t = t;
        f->gen = gen;
        f->w = fr->width; f->h = fr->height;
        bool full = fr->color_range == AVCOL_RANGE_JPEG;
        // formatos "J" (MJPEG) estão obsoletos no swscale: usar o equivalente normal com gama completa
        int srcFmt = fr->format;
        switch (srcFmt) {
        case AV_PIX_FMT_YUVJ420P: srcFmt = AV_PIX_FMT_YUV420P; full = true; break;
        case AV_PIX_FMT_YUVJ422P: srcFmt = AV_PIX_FMT_YUV422P; full = true; break;
        case AV_PIX_FMT_YUVJ444P: srcFmt = AV_PIX_FMT_YUV444P; full = true; break;
        case AV_PIX_FMT_YUVJ440P: srcFmt = AV_PIX_FMT_YUV440P; full = true; break;
        default: break;
        }
        bool bt709 = fr->colorspace == AVCOL_SPC_BT709 || (fr->colorspace == AVCOL_SPC_UNSPECIFIED && fr->height >= 720);
        if (fr->format == AV_PIX_FMT_D3D11) {
            f->hw = av_frame_clone(fr);
            auto* tex = reinterpret_cast<ID3D11Texture2D*>(fr->data[0]);
            D3D11_TEXTURE2D_DESC td; tex->GetDesc(&td);
            f->fmt = td.Format;
            f->ps = PSKind::YUV;
            f->buf[0].clear();
            // matriz guardada no próprio frame (pitch[0] usado como flag)
            f->pitch[0] = (bt709 ? 1u : 0u) | (full ? 2u : 0u);
        } else {
            if (fr->width != swW || fr->height != swH || fr->format != swFmt || !g.sws) {
                if (g.sws) sws_free_context(&g.sws);
                g.sws = sws_alloc_context();
                av_opt_set_int(g.sws, "srcw", fr->width, 0);
                av_opt_set_int(g.sws, "srch", fr->height, 0);
                av_opt_set_int(g.sws, "src_format", srcFmt, 0);
                av_opt_set_int(g.sws, "dstw", fr->width, 0);
                av_opt_set_int(g.sws, "dsth", fr->height, 0);
                av_opt_set_int(g.sws, "dst_format", AV_PIX_FMT_BGRA, 0);
                av_opt_set_int(g.sws, "sws_flags", SWS_BILINEAR, 0);
                av_opt_set_int(g.sws, "threads", 0, 0);
                if (sws_init_context(g.sws, nullptr, nullptr) < 0) { sws_free_context(&g.sws); fail("Formato de píxeis não suportado"); return; }
                const int* coefs = sws_getCoefficients(bt709 ? SWS_CS_ITU709 : SWS_CS_ITU601);
                const int* dstc = sws_getCoefficients(SWS_CS_DEFAULT);
                sws_setColorspaceDetails(g.sws, coefs, full ? 1 : 0, dstc, 1, 0, 1 << 16, 1 << 16);
                swW = fr->width; swH = fr->height; swFmt = fr->format;
            }
            f->pitch[0] = (uint32_t)fr->width * 4;
            f->buf[0].resize((size_t)f->pitch[0] * fr->height);
            uint8_t* dst[4] = {f->buf[0].data(), nullptr, nullptr, nullptr};
            int dstStride[4] = {(int)f->pitch[0], 0, 0, 0};
            sws_scale(g.sws, fr->data, fr->linesize, 0, fr->height, dst, dstStride);
            f->fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
            f->ps = PSKind::RGBA;
        }
        (void)yuv709; (void)yuv601; (void)yuv709f; (void)yuv601f;
        pushFrame(std::move(f));
        firstPushed = true;
        m_state = State::Playing;
    };

    auto drainDecoder = [&] {
        while (true) {
            int rr = avcodec_receive_frame(g.dec, g.fr);
            if (rr < 0) break;
            emitDecoded(g.fr);
            av_frame_unref(g.fr);
        }
    };

    while (!m_stop.load()) {
        if (m_restartReq.exchange(false)) {
            gen = m_gen.load();
            seekStart();
            clearQueue();
            loopOffset = 0; lastT = -frameDur;
            m_eof = false; firstPushed = false;
            m_playhead = 0;
            seekTarget = -1;
            audioReset(true);
            clearPend(); aLast = -1e9;
        }
        if (m_seekReq.exchange(false)) {
            gen = m_gen.load();
            double t = std::max(0.0, m_seekT.load());
            double base = 0;
            double in = m_in.load(), out = m_out.load();
            double len = loopLen > 0 ? (out > 0 ? std::min(out, loopLen) : loopLen) - in : (out > 0 ? out - in : 0);
            if (len > 0 && m_loop.load() == LoopMode::Loop) base = std::floor(t / len) * len;
            else if (len > 0) t = std::min(t, std::max(0.0, len - frameDur));
            int64_t ts = startPts + (int64_t)((in + t - base) / av_q2d(tb));
            hitOut = false;
            av_seek_frame(g.fmt, vs, ts, AVSEEK_FLAG_BACKWARD);
            if (g.dec) avcodec_flush_buffers(g.dec);
            clearQueue();
            loopOffset = base; lastT = t - frameDur;
            m_eof = false; firstPushed = false;
            seekTarget = t;
            m_playhead = t;
            audioReset(true);
            clearPend(); aLast = -1e9;
        }

        // fila cheia → esperar (sem ocupar CPU); mas com som, continuar a ler para o som não ficar
        // para trás (os pacotes de vídeo ficam guardados, comprimidos, até haver lugar na fila)
        bool full;
        { std::lock_guard<std::mutex> lk(m_mtx); full = m_queue.size() >= m_maxQueue || m_eof.load(); }
        if (full) {
            bool wantAudio = as >= 0 && !m_eof.load() && !eofPending && !hitOut && vpend.size() < 900 &&
                             aLast < m_playhead.load() + 1.5;
            if (!wantAudio) {
                std::unique_lock<std::mutex> lk(m_mtx);
                m_cv.wait_for(lk, std::chrono::milliseconds(4));
                continue;
            }
            r = av_read_frame(g.fmt, g.pkt);
            if (r < 0) {
                if (r == AVERROR_EOF || avio_feof(g.fmt->pb)) eofPending = true;
                else Sleep(2);
                continue;
            }
            if (g.pkt->stream_index == as) audioPacket(g.pkt);
            else if (g.pkt->stream_index == vs) vpend.push_back(av_packet_clone(g.pkt));
            av_packet_unref(g.pkt);
            continue;
        }

        if (hitOut) { clearPend(); r = AVERROR_EOF; }
        else if (!vpend.empty()) {
            AVPacket* pk = vpend.front();
            vpend.pop_front();
            av_packet_unref(g.pkt);
            av_packet_move_ref(g.pkt, pk);
            av_packet_free(&pk);
            r = 0;
        } else if (eofPending) { eofPending = false; r = AVERROR_EOF; }
        else r = av_read_frame(g.fmt, g.pkt);
        if (r == AVERROR_EOF || (r < 0 && avio_feof(g.fmt->pb))) {
            hitOut = false;
            if (g.dec) {
                avcodec_send_packet(g.dec, nullptr);
                drainDecoder();
                avcodec_flush_buffers(g.dec);
            }
            if (m_loop.load() == LoopMode::Loop) {
                (void)loopLen;
                loopOffset += std::max(maxRelT + frameDur, frameDur);
                seekStart();
            } else {
                m_eof = true;
            }
            continue;
        }
        if (r < 0) {
            if (++consecutiveErrors > 50) { fail("Erros de leitura repetidos"); return false; }
            Sleep(2);
            continue;
        }
        if (g.pkt->stream_index == as) { audioPacket(g.pkt); av_packet_unref(g.pkt); continue; }
        if (g.pkt->stream_index != vs) { av_packet_unref(g.pkt); continue; }

        if (isHap) {
            double rel = relTime(g.pkt->pts != AV_NOPTS_VALUE ? g.pkt->pts : g.pkt->dts);
            if (rel < -frameDur * 0.5) { av_packet_unref(g.pkt); continue; }
            if (pastOut(rel)) { hitOut = true; av_packet_unref(g.pkt); continue; }
            double t = rel + loopOffset;
            maxRelT = std::max(maxRelT, rel);
            lastT = t;
            if (seekTarget >= 0) { if (t < seekTarget - frameDur * 0.5) { av_packet_unref(g.pkt); continue; } seekTarget = -1; }
            if (firstPushed && t < m_playhead.load() - frameDur * 1.5) { m_dropped++; av_packet_unref(g.pkt); continue; }

            unsigned texCount = 0;
            if (HapGetFrameTextureCount(g.pkt->data, g.pkt->size, &texCount) != HapResult_No_Error || texCount < 1 || texCount > 2) {
                if (++consecutiveErrors > 50) { fail("Frames HAP inválidos"); return false; }
                av_packet_unref(g.pkt);
                continue;
            }
            auto f = takeFree();
            f->t = t;
            f->gen = gen;
            f->w = par->width; f->h = par->height;
            const int w4 = (par->width + 3) & ~3, h4 = (par->height + 3) & ~3;
            bool ok = true;
            unsigned fmt0 = 0;
            for (unsigned ti = 0; ti < texCount && ok; ++ti) {
                f->buf[ti].resize((size_t)w4 * h4);
                unsigned long used = 0; unsigned hf = 0;
                unsigned res = HapDecode(g.pkt->data, g.pkt->size, ti, hapParallel, nullptr,
                                         f->buf[ti].data(), (unsigned long)f->buf[ti].size(), &used, &hf);
                DXGI_FORMAT df; unsigned bb;
                if (res != HapResult_No_Error || !hapFormatToDxgi(hf, df, bb)) { ok = false; break; }
                if (ti == 0) { f->fmt = df; fmt0 = hf; } else f->fmt2 = df;
                f->pitch[ti] = (uint32_t)(w4 / 4) * bb;
            }
            av_packet_unref(g.pkt);
            if (!ok) { recycle(std::move(f)); if (++consecutiveErrors > 50) { fail("Erro a descodificar HAP"); return false; } continue; }
            if (texCount == 1) f->fmt2 = DXGI_FORMAT_UNKNOWN;
            if (fmt0 == HapTextureFormat_YCoCg_DXT5) f->ps = texCount == 2 ? PSKind::YCoCgAlpha : PSKind::YCoCg;
            else f->ps = PSKind::RGBA;
            consecutiveErrors = 0;
            pushFrame(std::move(f));
            firstPushed = true;
            m_state = State::Playing;
            continue;
        }

        r = avcodec_send_packet(g.dec, g.pkt);
        av_packet_unref(g.pkt);
        if (r < 0 && r != AVERROR(EAGAIN)) {
            if (++consecutiveErrors > 100) { fail("Erros de descodificação repetidos"); return false; }
            continue;
        }
        consecutiveErrors = 0;
        drainDecoder();
        if (m_state.load() == State::Error) return false;
    }
    clearQueue();
    return true;
}

// ---------------------------------------------------------------------------
// render thread
// ---------------------------------------------------------------------------
void VideoPlayer::update(double now) {
    if (m_state.load() == State::Error) return;
    if (m_synthetic) {
        if (!m_started) { m_clockBase = now; m_started = true; }
        if (!m_paused) m_playhead = (now - m_clockBase) * m_speed.load();
        else m_clockBase = now - m_playhead.load() / std::max(0.01f, m_speed.load());
        return;
    }

    std::unique_ptr<Frame> show;
    std::vector<std::unique_ptr<Frame>> dropped;
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        // descartar frames de antes de um restart
        const int gen = m_gen.load();
        while (!m_queue.empty() && m_queue.front()->gen != gen) {
            dropped.push_back(std::move(m_queue.front()));
            m_queue.pop_front();
        }
        double fps = m_info.fps > 0 ? m_info.fps : 50;
        double fd = 1.0 / fps;
        if (m_chase) {
            // modo escravo: o playhead é o tempo pedido (timecode)
            double target = m_chaseT;
            double dur = m_info.duration;
            { double out = m_out.load(); if (out > 0) dur = dur > 0 ? std::min(dur, out) : out; dur -= m_in.load(); }
            if (target < 0) target = 0;
            if (dur > 0 && m_loop.load() != LoopMode::Loop) target = std::min(target, std::max(0.0, dur - fd));
            double lo = m_hasFrame ? m_shownT : -1, hi = lo;
            if (!m_queue.empty()) { lo = m_hasFrame ? std::min(lo, m_queue.front()->t) : m_queue.front()->t; hi = std::max(hi, m_queue.back()->t); }
            bool waiting = m_seekSentT >= 0 && now - m_seekSentAt < 1.0 && std::fabs(target - m_seekSentT) < 0.5;
            bool behind = lo >= 0 && target < lo - fd * 2.5;            // recuou
            bool ahead = hi >= 0 ? target > hi + std::max(0.4, fd * 8) : target > 0.4;   // saltou para a frente
            if (!waiting && (behind || ahead)) {
                m_seekT = target;
                m_gen++;
                m_seekReq = true;
                m_seekSentT = target; m_seekSentAt = now;
            } else if (waiting && !m_queue.empty() && m_queue.front()->gen == m_gen.load()) m_seekSentT = -1;
            const int g2 = m_gen.load();
            while (!m_queue.empty() && m_queue.front()->gen != g2) { dropped.push_back(std::move(m_queue.front())); m_queue.pop_front(); }
            while (!m_queue.empty() && m_queue.front()->t <= target + fd * 0.5) {
                if (show) dropped.push_back(std::move(show));
                show = std::move(m_queue.front());
                m_queue.pop_front();
            }
            if (!show && !m_hasFrame && !m_queue.empty()) { show = std::move(m_queue.front()); m_queue.pop_front(); }
            m_playhead = target;
            m_started = true;
            bool moving = m_lastChaseT >= 0 && std::fabs(target - m_lastChaseT) > 1e-6;
            m_lastChaseT = target;
            m_audio->setClock(target, now, 1.0, moving && m_state.load() == State::Playing);
        } else {
        if (!m_started) {
            if (m_queue.empty()) return;
            // o relógio arranca quando o primeiro frame está pronto → sem saltos no início
            m_started = true;
            m_clockBase = now;
            m_clockT = m_queue.front()->t;
        }
        double speed = m_speed.load();
        double playhead = m_clockT + (now - m_clockBase) * (m_paused ? 0.0 : speed);
        // tolerância de meio frame para evitar "jitter" com relógios quase iguais
        double tol = 0.5 * fd;
        while (!m_queue.empty() && m_queue.front()->t <= playhead + tol) {
            if (show) dropped.push_back(std::move(show));
            show = std::move(m_queue.front());
            m_queue.pop_front();
        }
        // se o descodificador ficar para trás, mostrar o primeiro disponível
        if (!show && !m_hasFrame && !m_queue.empty()) {
            show = std::move(m_queue.front());
            m_queue.pop_front();
        }
        m_playhead = playhead;
        m_audio->setClock(playhead, now, m_paused ? 0.0 : speed, m_started && !m_paused && m_state.load() == State::Playing);
        }
    }
    m_cv.notify_all();

        for (auto& d : dropped) recycle(std::move(d));
    if (show) {
        upload(*show);
        m_shownT = show->t;
        recycle(std::move(show));
    }
}

void VideoPlayer::upload(Frame& f) {
    Gfx& G = gfx();
    ID3D11DeviceContext* ctx = G.ctx();

    if (f.hw) {
        auto* src = reinterpret_cast<ID3D11Texture2D*>(f.hw->data[0]);
        UINT index = (UINT)(intptr_t)f.hw->data[1];
        int w = f.w & ~1, h = f.h & ~1;
        if (!G.ensureVideoTexture(m_tex, w, h, f.fmt)) return;
        D3D11_BOX box{0, 0, 0, (UINT)w, (UINT)h, 1};
        {
            std::lock_guard<std::recursive_mutex> lk(G.ctxMutex());
            ctx->CopySubresourceRegion(m_tex.tex[0].Get(), 0, 0, 0, 0, src, index, &box);
        }
        bool bt709 = f.pitch[0] & 1u, full = f.pitch[0] & 2u;
        m_yuv = makeYuvMatrix(bt709, full);
        m_psKind = PSKind::YUV;
        m_path_ = DecodePath::Hardware;
        m_uvMax[0] = 1; m_uvMax[1] = 1;
        m_hasFrame = true;
        return;
    }

    if (f.fmt == DXGI_FORMAT_B8G8R8A8_UNORM) {
        if (!G.ensureVideoTexture(m_tex, f.w, f.h, f.fmt, DXGI_FORMAT_UNKNOWN, true)) return;
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->Map(m_tex.tex[0].Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            const uint8_t* s = f.buf[0].data();
            uint8_t* d = (uint8_t*)m.pData;
            if (m.RowPitch == f.pitch[0]) memcpy(d, s, (size_t)f.pitch[0] * f.h);
            else for (int y = 0; y < f.h; ++y) memcpy(d + (size_t)y * m.RowPitch, s + (size_t)y * f.pitch[0], f.pitch[0]);
            ctx->Unmap(m_tex.tex[0].Get(), 0);
        }
        m_psKind = PSKind::RGBA;
        m_path_ = DecodePath::Software;
        m_uvMax[0] = 1; m_uvMax[1] = 1;
        m_hasFrame = true;
        return;
    }

    // HAP: blocos BC enviados diretamente (sem descompressão na GPU)
    const int w4 = (f.w + 3) & ~3, h4 = (f.h + 3) & ~3;
    if (!G.ensureVideoTexture(m_tex, w4, h4, f.fmt, f.fmt2)) return;
    ctx->UpdateSubresource(m_tex.tex[0].Get(), 0, nullptr, f.buf[0].data(), f.pitch[0], 0);
    if (f.fmt2 != DXGI_FORMAT_UNKNOWN && m_tex.tex[1])
        ctx->UpdateSubresource(m_tex.tex[1].Get(), 0, nullptr, f.buf[1].data(), f.pitch[1], 0);
    m_psKind = f.ps;
    m_path_ = DecodePath::Hap;
    m_uvMax[0] = (float)f.w / w4;
    m_uvMax[1] = (float)f.h / h4;
    m_hasFrame = true;
}

} // namespace ps
