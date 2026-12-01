#include "gfx/TextRender.h"
#include "core/Log.h"
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace ps {

namespace {
struct Factories {
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> dw;
    ComPtr<IWICImagingFactory> wic;
    bool ok = false;
};
Factories& fac() {
    static Factories f;
    static std::once_flag once;
    std::call_once(once, [] {
        HRESULT hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, f.d2d.GetAddressOf());
        if (SUCCEEDED(hr)) hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)f.dw.GetAddressOf());
        if (SUCCEEDED(hr)) hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f.wic));
        f.ok = SUCCEEDED(hr);
        if (!f.ok) PS_ERROR("Texto: DirectWrite/Direct2D indisponível (0x%08lx)", (unsigned long)hr);
    });
    return f;
}
} // namespace

bool renderTextRGBA(const TextParams& t, int w, int h, std::vector<uint8_t>& rgba) {
    Factories& f = fac();
    if (!f.ok || w <= 0 || h <= 0) return false;
    w = std::min(w, 16384); h = std::min(h, 16384);
    ComPtr<IWICBitmap> bmp;
    if (FAILED(f.wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return false;
    D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(f.d2d->CreateWicBitmapRenderTarget(bmp.Get(), rp, &rt))) return false;

    std::wstring text = fromUtf8(t.text), font = fromUtf8(t.font.empty() ? std::string("Segoe UI") : t.font);
    ComPtr<IDWriteTextFormat> fmt;
    HRESULT hr = f.dw->CreateTextFormat(font.c_str(), nullptr, t.bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                                        t.italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                        std::clamp(t.size, 4.f, 4000.f), L"pt-pt", &fmt);
    if (FAILED(hr)) return false;
    fmt->SetTextAlignment(t.align == 0 ? DWRITE_TEXT_ALIGNMENT_LEADING : t.align == 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_CENTER);
    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
    const float margin = std::max(8.f, w * 0.03f);
    ComPtr<IDWriteTextLayout> lay;
    if (FAILED(f.dw->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt.Get(), w - margin * 2, (float)h, &lay))) return false;

    const float r = (t.color & 0xFF) / 255.f, g = ((t.color >> 8) & 0xFF) / 255.f, b = ((t.color >> 16) & 0xFF) / 255.f;
    ComPtr<ID2D1SolidColorBrush> br;
    if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(r, g, b, 1.f), &br))) return false;
    rt->BeginDraw();
    rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    rt->DrawTextLayout(D2D1::Point2F(margin, 0), lay.Get(), br.Get());
    if (FAILED(rt->EndDraw())) return false;

    // BGRA pré-multiplicado → RGBA com alfa direto
    rgba.resize((size_t)w * h * 4);
    WICRect rc{0, 0, w, h};
    if (FAILED(bmp->CopyPixels(&rc, w * 4, (UINT)rgba.size(), rgba.data()))) return false;
    for (size_t i = 0; i < rgba.size(); i += 4) {
        uint8_t B = rgba[i], G = rgba[i + 1], R = rgba[i + 2], A = rgba[i + 3];
        if (A > 0 && A < 255) { R = (uint8_t)std::min(255, R * 255 / A); G = (uint8_t)std::min(255, G * 255 / A); B = (uint8_t)std::min(255, B * 255 / A); }
        rgba[i] = R; rgba[i + 1] = G; rgba[i + 2] = B; rgba[i + 3] = A;
    }
    return true;
}

const std::vector<std::string>& systemFonts() {
    static std::vector<std::string> names;
    static bool done = false;
    if (done) return names;
    done = true;
    Factories& f = fac();
    if (!f.ok) return names;
    ComPtr<IDWriteFontCollection> col;
    if (FAILED(f.dw->GetSystemFontCollection(&col))) return names;
    UINT32 n = col->GetFontFamilyCount();
    for (UINT32 i = 0; i < n; ++i) {
        ComPtr<IDWriteFontFamily> fam;
        ComPtr<IDWriteLocalizedStrings> ns;
        if (FAILED(col->GetFontFamily(i, &fam)) || FAILED(fam->GetFamilyNames(&ns))) continue;
        UINT32 idx = 0; BOOL exists = FALSE;
        ns->FindLocaleName(L"en-us", &idx, &exists);
        if (!exists) idx = 0;
        UINT32 len = 0;
        if (FAILED(ns->GetStringLength(idx, &len))) continue;
        std::wstring s(len + 1, L'\0');
        if (FAILED(ns->GetString(idx, s.data(), len + 1))) continue;
        s.resize(len);
        names.push_back(toUtf8(s));
    }
    std::sort(names.begin(), names.end());
    return names;
}

} // namespace ps
