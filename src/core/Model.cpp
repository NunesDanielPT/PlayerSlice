#include "core/Model.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cmath>

using nlohmann::json;

namespace ps {

uint32_t paletteColor(int i) {
    // cores parecidas às do test pattern do Resolume (RGBA little-endian → 0xAABBGGRR)
    static const uint32_t pal[] = {
        0xFF2020E0, 0xFFE020E0, 0xFFE03010, 0xFF30E030, 0xFF20D0E0,
        0xFF8020F0, 0xFFE0C020, 0xFF2080FF, 0xFF8060FF, 0xFF60E0A0,
        0xFFC0A040, 0xFF4040A0,
    };
    return pal[i % (sizeof(pal) / sizeof(pal[0]))];
}

void Slice::inputQuad(float q[4][2]) const {
    float r[4][2];
    if (inWarp) { for (int i = 0; i < 4; ++i) { r[i][0] = inPts[i][0]; r[i][1] = inPts[i][1]; } }
    else {
        r[0][0] = input.x;           r[0][1] = input.y;
        r[1][0] = input.x + input.w; r[1][1] = input.y;
        r[2][0] = input.x + input.w; r[2][1] = input.y + input.h;
        r[3][0] = input.x;           r[3][1] = input.y + input.h;
    }
    int idx[4] = {0, 1, 2, 3};
    if (flipH) { std::swap(idx[0], idx[1]); std::swap(idx[2], idx[3]); }
    if (flipV) { std::swap(idx[0], idx[3]); std::swap(idx[1], idx[2]); }
    for (int i = 0; i < 4; ++i) { q[i][0] = r[idx[i]][0]; q[i][1] = r[idx[i]][1]; }
}

void Slice::outputQuad(float q[4][2]) const {
    if (outWarp) { for (int i = 0; i < 4; ++i) { q[i][0] = outPts[i][0]; q[i][1] = outPts[i][1]; } return; }
    float hw = outW * 0.5f, hh = outH * 0.5f;
    float a = rotation * 3.14159265f / 180.f, cs = std::cos(a), sn = std::sin(a);
    const float lx[4] = {-hw, hw, hw, -hw}, ly[4] = {-hh, -hh, hh, hh};
    for (int i = 0; i < 4; ++i) {
        q[i][0] = outX + lx[i] * cs - ly[i] * sn;
        q[i][1] = outY + lx[i] * sn + ly[i] * cs;
    }
}

Layer& Project::insertLayer(int index, const std::string& name) {
    Layer l;
    l.id = newId();
    l.name = name;
    l.region = {0, 0, (float)comp.width, (float)comp.height};
    l.clips.resize(comp.columns.size());
    index = std::clamp(index, 0, (int)comp.layers.size());
    comp.layers.insert(comp.layers.begin() + index, l);
    return comp.layers[index];
}

Layer& Project::addLayer(const std::string& name) { return insertLayer(0, name); } // nova layer fica no topo

void Project::ensureColumns(int n) {
    while ((int)comp.columns.size() < n)
        comp.columns.push_back(Column{"Coluna " + std::to_string(comp.columns.size() + 1), 0});
    for (auto& l : comp.layers)
        if ((int)l.clips.size() < (int)comp.columns.size()) l.clips.resize(comp.columns.size());
}

void Project::storeActiveStack() {
    if (comp.stacks.empty()) comp.stacks.push_back(Stack{"Stack 1"});
    comp.activeStack = std::clamp(comp.activeStack, 0, (int)comp.stacks.size() - 1);
    Stack& s = comp.stacks[comp.activeStack];
    s.columns = comp.columns;
    s.clips.clear();
    for (auto& l : comp.layers) s.clips[l.id] = l.clips;
}

static void loadStack(Project& p, const Stack& s) {
    p.comp.columns = s.columns;
    for (auto& l : p.comp.layers) {
        auto it = s.clips.find(l.id);
        l.clips = it != s.clips.end() ? it->second : std::vector<Clip>{};
    }
    p.ensureColumns(std::max<int>(1, (int)p.comp.columns.size()));
    for (auto& l : p.comp.layers) l.clips.resize(p.comp.columns.size());
}

void Project::switchStack(int i) {
    if (i < 0 || i >= (int)comp.stacks.size() || i == comp.activeStack) return;
    storeActiveStack();
    comp.activeStack = i;
    loadStack(*this, comp.stacks[i]);
}

int Project::addStack(const std::string& name, bool duplicateActive) {
    storeActiveStack();
    Stack s;
    if (duplicateActive) {
        s = comp.stacks[comp.activeStack];
        for (auto& [id, v] : s.clips) for (auto& c : v) if (!c.empty()) c.id = newId();
    } else {
        int n = std::max<int>(1, (int)comp.columns.size());
        for (int i = 0; i < n; ++i) s.columns.push_back(Column{"Coluna " + std::to_string(i + 1), 0});
    }
    s.name = name;
    comp.stacks.insert(comp.stacks.begin() + comp.activeStack + 1, s);
    for (auto& q : comp.cues) if (q.stack > comp.activeStack) q.stack++;
    int idx = comp.activeStack + 1;
    comp.activeStack = idx;          // os dados em uso ainda são da stack anterior, já guardados
    loadStack(*this, comp.stacks[idx]);
    return idx;
}

void Project::removeStack(int i) {
    if (comp.stacks.size() <= 1 || i < 0 || i >= (int)comp.stacks.size()) return;
    storeActiveStack();
    comp.stacks.erase(comp.stacks.begin() + i);
    for (auto it = comp.cues.begin(); it != comp.cues.end();) {
        if (it->stack == i) { it = comp.cues.erase(it); continue; }
        if (it->stack > i) it->stack--;
        ++it;
    }
    if (comp.activeStack >= i && comp.activeStack > 0) comp.activeStack--;
    comp.activeStack = std::clamp(comp.activeStack, 0, (int)comp.stacks.size() - 1);
    loadStack(*this, comp.stacks[comp.activeStack]);
}

void Project::moveStack(int from, int to) {
    int n = (int)comp.stacks.size();
    if (from < 0 || from >= n || to < 0 || to >= n || from == to) return;
    storeActiveStack();
    Stack s = comp.stacks[from];
    comp.stacks.erase(comp.stacks.begin() + from);
    comp.stacks.insert(comp.stacks.begin() + to, s);
    for (auto& q : comp.cues) {
        if (q.stack == from) q.stack = to;
        else if (from < to && q.stack > from && q.stack <= to) q.stack--;
        else if (from > to && q.stack >= to && q.stack < from) q.stack++;
    }
    int a = comp.activeStack;
    if (a == from) a = to;
    else if (from < a && to >= a) a--;
    else if (from > a && to <= a) a++;
    comp.activeStack = a;
}

Screen& Project::addScreen(const std::string& name) {
    Screen s;
    s.id = newId();
    s.name = name;
    s.width = comp.width;
    s.height = comp.height;
    screens.push_back(s);
    return screens.back();
}

Slice& Project::addSlice(Screen& s, const std::string& name) {
    int count = 0;
    for (auto& sc : screens) count += (int)sc.slices.size();
    Slice sl;
    sl.id = newId();
    sl.name = name;
    float w = std::min(480.f, (float)comp.width), h = std::min(270.f, (float)comp.height);
    float off = 24.f * (s.slices.size() % 10);
    sl.input = {off, off, w, h};
    sl.outW = w; sl.outH = h;
    sl.outX = w * 0.5f + off; sl.outY = h * 0.5f + off;
    sl.color = paletteColor(count);
    s.slices.push_back(sl);
    return s.slices.back();
}

Screen* Project::findScreen(uint32_t id) {
    for (auto& s : screens) if (s.id == id) return &s;
    return nullptr;
}

Slice* Project::findSlice(uint32_t id, Screen** owner) {
    for (auto& s : screens)
        for (auto& sl : s.slices)
            if (sl.id == id) { if (owner) *owner = &s; return &sl; }
    return nullptr;
}

int Project::layerIndex(uint32_t layerId) const {
    for (int i = 0; i < (int)comp.layers.size(); ++i) if (comp.layers[i].id == layerId) return i;
    return -1;
}

Project Project::makeDefault() {
    Project p;
    p.comp.width = 1920; p.comp.height = 1080;
    p.ensureColumns(8);
    p.addLayer("Layer 1");
    p.addLayer("Layer 2");
    p.addLayer("Layer 3");
    Screen& s = p.addScreen("Saída 1");
    Slice& sl = p.addSlice(s, "Slice 1");
    sl.input = {0, 0, 1920, 1080};
    sl.outX = 960; sl.outY = 540; sl.outW = 1920; sl.outH = 1080;
    return p;
}

// ---------------------------------------------------------------------------
// JSON
// ---------------------------------------------------------------------------
static json fxJ(const std::vector<Effect>& fx) {
    json a = json::array();
    for (auto& e : fx) a.push_back({{"type", e.type}, {"on", e.enabled}, {"p", e.p}});
    return a;
}
static std::vector<Effect> fxFrom(const json& j) {
    std::vector<Effect> out;
    if (!j.is_array()) return out;
    for (auto& x : j) {
        if (!x.is_object() || !x.contains("type") || !x["type"].is_string()) continue;
        Effect e = makeEffect(x["type"].get<std::string>());
        if (!findEffect(e.type)) continue;
        e.enabled = x.value("on", true);
        if (x.contains("p") && x["p"].is_array())
            for (size_t i = 0; i < x["p"].size() && i < e.p.size(); ++i) if (x["p"][i].is_number()) e.p[i] = x["p"][i];
        out.push_back(e);
    }
    return out;
}

static json rectJ(const Rect& r) { return json::array({r.x, r.y, r.w, r.h}); }
static Rect rectFrom(const json& j) {
    Rect r;
    if (j.is_array() && j.size() == 4) { r.x = j[0]; r.y = j[1]; r.w = j[2]; r.h = j[3]; }
    return r;
}

static json clipJ(const Clip& cl) {
    json cj;
    if (!cl.empty()) {
        cj["id"] = cl.id; cj["path"] = cl.path; cj["name"] = cl.name;
        cj["loop"] = (int)cl.loop; cj["speed"] = cl.speed; cj["opacity"] = cl.opacity;
        cj["fit"] = (int)cl.fit; cj["offset"] = {cl.offsetX, cl.offsetY}; cj["scale"] = cl.scale;
        cj["rotation"] = cl.rotation; cj["flipH"] = cl.flipH; cj["flipV"] = cl.flipV; cj["effects"] = fxJ(cl.effects);
        cj["stretch"] = {cl.scaleX, cl.scaleY};
        if (cl.tcMode != TcMode::Off) { cj["tcMode"] = (int)cl.tcMode; cj["tcStart"] = cl.tcStart; }
        if (cl.trimIn > 0 || cl.trimOut > 0) cj["trim"] = {cl.trimIn, cl.trimOut};
        if (cl.volume != 1.f || cl.pan != 0.f || cl.mute) { cj["volume"] = cl.volume; cj["pan"] = cl.pan; cj["mute"] = cl.mute; }
        if (isGeneratorPath(cl.path)) {
            const GenParams& g = cl.gen;
            cj["gen"] = {{"type", g.type}, {"speed", g.speed}, {"size", g.size}, {"intensity", g.intensity}, {"complexity", g.complexity},
                         {"colorA", g.colorA}, {"colorB", g.colorB}, {"beatSync", g.beatSync}, {"beatDiv", g.beatDiv}, {"pulse", g.pulse},
                         {"transparent", g.transparent}, {"mode", g.mode}, {"traces", g.traces}, {"fill", g.fill}};
        }
        if (isTextPath(cl.path)) {
            const TextParams& t = cl.txt;
            cj["text"] = {{"text", t.text}, {"font", t.font}, {"size", t.size}, {"bold", t.bold}, {"italic", t.italic}, {"color", t.color}, {"align", t.align}};
        }
    }
    return cj;
}
static json columnsJ(const std::vector<Column>& cols) {
    json a = json::array();
    for (auto& col : cols) {
        json c = {{"name", col.name}, {"color", col.color}};
        if (col.tcTrigger) { c["tcTrigger"] = true; c["tcStart"] = col.tcStart; }
        a.push_back(c);
    }
    return a;
}

std::string Project::toJson() const {
    json j;
    j["app"] = "PLAYERSLICE";
    j["format"] = 1;
    j["nextId"] = nextId;
    json& c = j["composition"];
    c["name"] = comp.name; c["description"] = comp.description;
    c["width"] = comp.width; c["height"] = comp.height; c["fps"] = comp.fps;
    c["colorDepth"] = comp.colorDepth; c["master"] = comp.master; c["effects"] = fxJ(comp.effects);
    c["columns"] = columnsJ(comp.columns);     // stack ativa (também lida por versões antigas)
    c["layers"] = json::array();
    for (auto& l : comp.layers) {
        json lj;
        lj["id"] = l.id; lj["name"] = l.name; lj["opacity"] = l.opacity;
        lj["blend"] = (int)l.blend; lj["bypass"] = l.bypass; lj["solo"] = l.solo;
        lj["locked"] = l.locked; lj["fadeTime"] = l.fadeTime;
        lj["useRegion"] = l.useRegion; lj["region"] = rectJ(l.region);
        lj["color"] = l.color; lj["ignoreColumn"] = l.ignoreColumn;
        lj["volume"] = l.volume; lj["audioMute"] = l.audioMute;
        lj["transform"] = {l.posX, l.posY, l.scale, l.rotation}; lj["effects"] = fxJ(l.effects);
        lj["clips"] = json::array();
        for (auto& cl : l.clips) lj["clips"].push_back(clipJ(cl));
        c["layers"].push_back(lj);
    }
    c["activeStack"] = comp.activeStack;
    c["transition"] = comp.transition; c["transitionTime"] = comp.transitionTime;
    c["audioVolume"] = comp.audioVolume; c["audioMute"] = comp.audioMute; c["bpm"] = comp.bpm;
    c["cues"] = json::array();
    for (auto& q : comp.cues) c["cues"].push_back({{"number", q.number}, {"name", q.name}, {"stack", q.stack}, {"column", q.column}});
    c["stacks"] = json::array();
    for (int si = 0; si < (int)comp.stacks.size(); ++si) {
        const Stack& s = comp.stacks[si];
        json sj; sj["name"] = s.name;
        if (si == comp.activeStack) { sj["active"] = true; c["stacks"].push_back(sj); continue; } // dados = columns/clips acima
        sj["columns"] = columnsJ(s.columns);
        sj["layers"] = json::array();
        for (auto& l : comp.layers) {
            auto it = s.clips.find(l.id);
            if (it == s.clips.end()) continue;
            json a = json::array();
            for (auto& cl : it->second) a.push_back(clipJ(cl));
            sj["layers"].push_back({{"id", l.id}, {"clips", a}});
        }
        c["stacks"].push_back(sj);
    }
    j["screens"] = json::array();
    for (auto& s : screens) {
        json sj;
        sj["id"] = s.id; sj["name"] = s.name; sj["device"] = (int)s.device;
        sj["monitor"] = s.monitorKey; if (!s.ndiName.empty()) sj["ndiName"] = s.ndiName; sj["width"] = s.width; sj["height"] = s.height;
        sj["brightness"] = s.brightness; sj["testPattern"] = s.testPattern; sj["inToggle"] = s.inToggle;
        sj["opacity"] = s.opacity; sj["contrast"] = s.contrast; sj["rgb"] = {s.red, s.green, s.blue};
        sj["guide"] = s.guidePath; sj["guideOpacity"] = s.guideOpacity; sj["locked"] = s.locked;
        sj["slices"] = json::array();
        for (auto& sl : s.slices) {
            json k;
            k["id"] = sl.id; k["name"] = sl.name; k["enabled"] = sl.enabled; k["sourceLayer"] = sl.sourceLayer;
            k["input"] = rectJ(sl.input);
            k["out"] = {sl.outX, sl.outY, sl.outW, sl.outH};
            k["rotation"] = sl.rotation; k["flipH"] = sl.flipH; k["flipV"] = sl.flipV;
            k["opacity"] = sl.opacity; k["brightness"] = sl.brightness; k["color"] = sl.color;
            auto pts = [](const float p[4][2]) { json a = json::array(); for (int i = 0; i < 4; ++i) a.push_back({p[i][0], p[i][1]}); return a; };
            k["locked"] = sl.locked;
            k["inWarp"] = sl.inWarp; k["inPts"] = pts(sl.inPts);
            k["outWarp"] = sl.outWarp; k["outPts"] = pts(sl.outPts);
            sj["slices"].push_back(k);
        }
        j["screens"].push_back(sj);
    }
    return j.dump(2);
}

template <class T> static void get(const json& j, const char* k, T& v) {
    auto it = j.find(k);
    if (it != j.end() && !it->is_null()) v = it->get<T>();
}

static Clip clipFrom(const json& cj) {
    Clip cl;
    if (cj.is_object() && cj.contains("path")) {
        get(cj, "id", cl.id); get(cj, "path", cl.path); get(cj, "name", cl.name);
        int lm = 0; get(cj, "loop", lm); cl.loop = (LoopMode)lm;
        get(cj, "speed", cl.speed); get(cj, "opacity", cl.opacity);
        int f = 0; get(cj, "fit", f); cl.fit = (FitMode)f;
        if (cj.contains("offset")) { cl.offsetX = cj["offset"][0]; cl.offsetY = cj["offset"][1]; }
        get(cj, "scale", cl.scale);
        get(cj, "rotation", cl.rotation); get(cj, "flipH", cl.flipH); get(cj, "flipV", cl.flipV);
        if (cj.contains("stretch") && cj["stretch"].size() == 2) { cl.scaleX = cj["stretch"][0]; cl.scaleY = cj["stretch"][1]; }
        if (!cj.contains("fit")) cl.fit = FitMode::Stretch;   // projetos muito antigos
        if (cj.contains("effects")) cl.effects = fxFrom(cj["effects"]);
        int tm = 0; get(cj, "tcMode", tm); cl.tcMode = (TcMode)std::clamp(tm, 0, 3);
        get(cj, "tcStart", cl.tcStart);
        get(cj, "volume", cl.volume); get(cj, "pan", cl.pan); get(cj, "mute", cl.mute);
        if (cj.contains("gen") && cj["gen"].is_object()) {
            const json& g = cj["gen"];
            get(g, "type", cl.gen.type); get(g, "speed", cl.gen.speed); get(g, "size", cl.gen.size); get(g, "intensity", cl.gen.intensity);
            get(g, "complexity", cl.gen.complexity); get(g, "colorA", cl.gen.colorA); get(g, "colorB", cl.gen.colorB);
            get(g, "beatSync", cl.gen.beatSync); get(g, "beatDiv", cl.gen.beatDiv); get(g, "pulse", cl.gen.pulse); get(g, "transparent", cl.gen.transparent);
            get(g, "mode", cl.gen.mode); get(g, "traces", cl.gen.traces); get(g, "fill", cl.gen.fill);
        }
        if (cj.contains("text") && cj["text"].is_object()) {
            const json& t = cj["text"];
            get(t, "text", cl.txt.text); get(t, "font", cl.txt.font); get(t, "size", cl.txt.size); get(t, "bold", cl.txt.bold);
            get(t, "italic", cl.txt.italic); get(t, "color", cl.txt.color); get(t, "align", cl.txt.align);
        }
        cl.volume = std::clamp(cl.volume, 0.f, 4.f); cl.pan = std::clamp(cl.pan, -1.f, 1.f);
        if (cj.contains("trim") && cj["trim"].size() == 2) { cl.trimIn = std::max(0.0, (double)cj["trim"][0]); cl.trimOut = std::max(0.0, (double)cj["trim"][1]); }
    }
    return cl;
}
static Column columnFrom(const json& cj) {
    Column col;
    if (cj.is_string()) col.name = cj.get<std::string>();          // formato antigo
    else if (cj.is_object()) { get(cj, "name", col.name); get(cj, "color", col.color); get(cj, "tcTrigger", col.tcTrigger); get(cj, "tcStart", col.tcStart); }
    return col;
}

bool Project::fromJson(const std::string& text, std::string* err) {
    try {
        json j = json::parse(text);
        if (j.value("app", "") != "PLAYERSLICE") { if (err) *err = "Não é um projeto PLAYERSLICE"; return false; }
        Project p;
        get(j, "nextId", p.nextId);
        const json& c = j.at("composition");
        get(c, "name", p.comp.name); get(c, "description", p.comp.description);
        get(c, "width", p.comp.width); get(c, "height", p.comp.height); get(c, "fps", p.comp.fps);
        get(c, "colorDepth", p.comp.colorDepth); get(c, "master", p.comp.master);
        if (c.contains("effects")) p.comp.effects = fxFrom(c["effects"]);
        for (auto& cj : c.value("columns", json::array())) p.comp.columns.push_back(columnFrom(cj));
        for (auto& lj : c.value("layers", json::array())) {
            Layer l;
            get(lj, "id", l.id); get(lj, "name", l.name); get(lj, "opacity", l.opacity);
            int b = 0; get(lj, "blend", b); l.blend = (BlendMode)b;
            get(lj, "bypass", l.bypass); get(lj, "solo", l.solo); get(lj, "locked", l.locked);
            get(lj, "fadeTime", l.fadeTime); get(lj, "useRegion", l.useRegion);
            if (lj.contains("region")) l.region = rectFrom(lj["region"]);
            get(lj, "color", l.color); get(lj, "ignoreColumn", l.ignoreColumn);
            get(lj, "volume", l.volume); get(lj, "audioMute", l.audioMute);
            if (lj.contains("transform") && lj["transform"].size() == 4) {
                l.posX = lj["transform"][0]; l.posY = lj["transform"][1]; l.scale = lj["transform"][2]; l.rotation = lj["transform"][3];
            }
            if (lj.contains("effects")) l.effects = fxFrom(lj["effects"]);
            for (auto& cj : lj.value("clips", json::array())) l.clips.push_back(clipFrom(cj));
            p.comp.layers.push_back(l);
        }
        // stacks (as não ativas trazem os seus dados; a ativa usa columns/clips acima)
        p.comp.stacks.clear();
        int act = 0; get(c, "activeStack", act);
        for (auto& sj : c.value("stacks", json::array())) {
            Stack s; get(sj, "name", s.name);
            if (s.name.empty()) s.name = "Stack " + std::to_string(p.comp.stacks.size() + 1);
            for (auto& cj : sj.value("columns", json::array())) s.columns.push_back(columnFrom(cj));
            for (auto& lj : sj.value("layers", json::array())) {
                uint32_t id = 0; get(lj, "id", id);
                auto& v = s.clips[id];
                for (auto& cj : lj.value("clips", json::array())) v.push_back(clipFrom(cj));
            }
            p.comp.stacks.push_back(std::move(s));
        }
        if (p.comp.stacks.empty()) { p.comp.stacks.push_back(Stack{"Stack 1"}); act = 0; }
        get(c, "transition", p.comp.transition); get(c, "transitionTime", p.comp.transitionTime);
        get(c, "audioVolume", p.comp.audioVolume); get(c, "audioMute", p.comp.audioMute);
        get(c, "bpm", p.comp.bpm); p.comp.bpm = std::clamp(p.comp.bpm, 20.f, 400.f);
        p.comp.transition = std::clamp(p.comp.transition, 0, 1);
        p.comp.transitionTime = std::clamp(p.comp.transitionTime, 0.f, 30.f);
        for (auto& qj : c.value("cues", json::array())) {
            Cue q; get(qj, "number", q.number); get(qj, "name", q.name); get(qj, "stack", q.stack); get(qj, "column", q.column);
            p.comp.cues.push_back(q);
        }
        p.comp.activeStack = std::clamp(act, 0, (int)p.comp.stacks.size() - 1);
        for (auto& sj : j.value("screens", json::array())) {
            Screen s;
            get(sj, "id", s.id); get(sj, "name", s.name);
            int d = 0; get(sj, "device", d); s.device = (ScreenDevice)d;
            get(sj, "monitor", s.monitorKey); get(sj, "ndiName", s.ndiName);
            if (d < 0 || d > 4) s.device = ScreenDevice::Disabled; get(sj, "width", s.width); get(sj, "height", s.height);
            get(sj, "brightness", s.brightness); get(sj, "testPattern", s.testPattern); get(sj, "inToggle", s.inToggle);
            get(sj, "opacity", s.opacity); get(sj, "contrast", s.contrast);
            if (sj.contains("rgb") && sj["rgb"].size() == 3) { s.red = sj["rgb"][0]; s.green = sj["rgb"][1]; s.blue = sj["rgb"][2]; }
            get(sj, "guide", s.guidePath); get(sj, "guideOpacity", s.guideOpacity); get(sj, "locked", s.locked);
            for (auto& k : sj.value("slices", json::array())) {
                Slice sl;
                get(k, "id", sl.id); get(k, "name", sl.name); get(k, "enabled", sl.enabled);
                get(k, "sourceLayer", sl.sourceLayer);
                if (k.contains("input")) sl.input = rectFrom(k["input"]);
                if (k.contains("out")) { auto& o = k["out"]; sl.outX = o[0]; sl.outY = o[1]; sl.outW = o[2]; sl.outH = o[3]; }
                get(k, "rotation", sl.rotation); get(k, "flipH", sl.flipH); get(k, "flipV", sl.flipV);
                get(k, "opacity", sl.opacity); get(k, "brightness", sl.brightness); get(k, "color", sl.color);
                auto rdPts = [&](const char* key, float p[4][2]) {
                    if (!k.contains(key) || !k[key].is_array() || k[key].size() != 4) return false;
                    for (int i = 0; i < 4; ++i) { p[i][0] = k[key][i][0]; p[i][1] = k[key][i][1]; }
                    return true;
                };
                get(k, "inWarp", sl.inWarp); get(k, "outWarp", sl.outWarp); get(k, "locked", sl.locked);
                if (!rdPts("inPts", sl.inPts)) sl.inWarp = false;
                if (!rdPts("outPts", sl.outPts)) sl.outWarp = false;
                s.slices.push_back(sl);
            }
            p.screens.push_back(s);
        }
        // validação defensiva
        p.comp.width  = std::clamp(p.comp.width, 16, 16384);
        p.comp.height = std::clamp(p.comp.height, 16, 16384);
        if (p.comp.colorDepth != 16) p.comp.colorDepth = 8;
        p.ensureColumns(std::max<int>(1, (int)p.comp.columns.size()));
        uint32_t maxId = 0;
        for (auto& l : p.comp.layers) { maxId = std::max(maxId, l.id); for (auto& cl : l.clips) maxId = std::max(maxId, cl.id); }
        for (auto& s : p.comp.stacks) for (auto& [id, v] : s.clips) for (auto& cl : v) maxId = std::max(maxId, cl.id);
        for (auto& s : p.screens) { maxId = std::max(maxId, s.id); for (auto& sl : s.slices) maxId = std::max(maxId, sl.id); }
        p.nextId = std::max(p.nextId, maxId + 1);
        for (auto& s : p.screens) for (auto& sl : s.slices)
            if (sl.sourceLayer && p.layerIndex(sl.sourceLayer) < 0) sl.sourceLayer = 0;
        *this = std::move(p);
        return true;
    } catch (const std::exception& e) {
        if (err) *err = e.what();
        return false;
    }
}

} // namespace ps
