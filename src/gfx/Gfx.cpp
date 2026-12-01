#include <algorithm>
#include <cstring>
#include "gfx/Gfx.h"
#include "core/Log.h"
#include <d3dcompiler.h>
#include <cstring>
#include <cmath>

namespace ps {

static Gfx g_gfx;
Gfx& gfx() { return g_gfx; }

// ---------------------------------------------------------------------------
// HLSL — compilado em runtime (d3dcompiler_47.dll vem com o Windows 10/11)
// ---------------------------------------------------------------------------
static const char* kHlsl = R"HLSL(
cbuffer CB : register(b0) {
    float4 gPos[4];
    float4 gUv[4];
    float4 gColor;
    float4 gParams;   // x opacidade, y brilho, z aspect, w livre
    float4 gYuvR;
    float4 gYuvG;
    float4 gYuvB;
    float4 gHo0, gHo1, gHo2;   // inversa da homografia da saída (píxel → quadrado unitário)
    float4 gHi0, gHi1, gHi2;   // homografia da entrada (quadrado unitário → UV)
    float4 gAdjust;            // rgb = ganho (-1..1), w = contraste (-1..1)
    float4 gFxA[4];            // efeitos do clip (ver core/Effects.cpp)
    float4 gFxB[4];            // efeitos da layer / composição
    float4 gVid;               // xy = UV máximo, zw = tamanho da textura (px)
};
Texture2D    t0 : register(t0);
Texture2D    t1 : register(t1);
SamplerState s0 : register(s0);

struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float2 q : TEXCOORD1; };

VSOut VS(uint id : SV_VertexID) {
    VSOut o;
    o.pos = float4(gPos[id].xy, 0, 1);
    o.uv  = gUv[id].xy;
    o.q   = float2(id & 1, id >> 1); // coordenadas locais 0..1 do quad
    return o;
}

float4 finish(float3 rgb, float a) {
    rgb = saturate(rgb + gParams.y);
    return float4(rgb, a * gParams.x);
}

float4 PS_RGBA(VSOut i) : SV_Target {
    float4 c = t0.Sample(s0, i.uv);
    return finish(c.rgb, c.a);
}

float4 PS_YUV(VSOut i) : SV_Target {
    float  y  = t0.Sample(s0, i.uv).r;
    float2 uv = t1.Sample(s0, i.uv).rg;
    float3 yuv = float3(y, uv);
    float3 rgb = float3(dot(gYuvR.xyz, yuv) + gYuvR.w,
                        dot(gYuvG.xyz, yuv) + gYuvG.w,
                        dot(gYuvB.xyz, yuv) + gYuvB.w);
    return finish(rgb, 1);
}

float3 ycocg(float4 c) {
    float scale = (c.z * (255.0 / 8.0)) + 1.0;
    float Co = (c.x - (0.5 * 256.0 / 255.0)) / scale;
    float Cg = (c.y - (0.5 * 256.0 / 255.0)) / scale;
    float Y  = c.w;
    return float3(Y + Co - Cg, Y + Cg, Y - Co - Cg);
}

float4 PS_YCoCg(VSOut i) : SV_Target {
    return finish(ycocg(t0.Sample(s0, i.uv)), 1);
}

float4 PS_YCoCgAlpha(VSOut i) : SV_Target {
    return finish(ycocg(t0.Sample(s0, i.uv)), t1.Sample(s0, i.uv).r);
}

// Test pattern: xadrez na cor da slice, círculo inscrito, diagonais e moldura
float4 PS_Test(VSOut i) : SV_Target {
    float2 q = i.q;
    float aspect = max(gParams.z, 0.0001);
    float2 p = float2(q.x * aspect, q.y);           // espaço com proporção real
    float cells = 6.0;
    float cell = 1.0 / cells;
    // xadrez com supersampling 4x (bordas sem serrilhado mesmo em perspetiva)
    float2 dx = ddx(p), dy = ddy(p);
    float chkSum = 0;
    [unroll] for (int k = 0; k < 4; ++k) {
        float2 o = float2((k & 1) ? 0.25 : -0.25, (k & 2) ? 0.25 : -0.25);
        float2 ps = p + dx * o.x + dy * o.y;
        int sx = (int)floor(ps.x / cell), sy = (int)floor(ps.y / cell);
        chkSum += ((sx + sy) & 1) ? 0.78 : 1.0;
    }
    float3 col = gColor.rgb * (chkSum * 0.25);

    // linhas com largura constante em píxeis (distância / gradiente → píxeis)
    float2 c = float2(aspect * 0.5, 0.5);
    float r = min(aspect, 1.0) * 0.48;
    float lc = length(p - c) - r;
    float line_ = 1.0 - smoothstep(0.6, 1.6, abs(lc) / max(fwidth(lc), 1e-6));
    // diagonais
    float e1 = q.y - q.x, e2 = q.y - (1.0 - q.x);
    line_ = max(line_, 1.0 - smoothstep(0.6, 1.6, abs(e1) / max(fwidth(e1), 1e-6)));
    line_ = max(line_, 1.0 - smoothstep(0.6, 1.6, abs(e2) / max(fwidth(e2), 1e-6)));
    // moldura
    float2 fq = fwidth(q) * 1.5;
    float2 e = min(q, 1.0 - q) / max(fwidth(q), 1e-6);
    line_ = max(line_, 1.0 - smoothstep(1.0, 2.0, min(e.x, e.y)));
    col = lerp(col, float3(1, 1, 1), line_ * 0.85);

    // --- animação para ver se está fluido (gVid.x = tempo em s, gVid.y = n.º do frame) ---
    float tm = gVid.x, fr = gVid.y;
    // barra vertical que varre o ecrã a velocidade constante (2 s por passagem)
    float bx = frac(tm * 0.5);
    float bar = 1.0 - smoothstep(0.0, max(fq.x * 3.0, 0.004), abs(q.x - bx));
    col = lerp(col, float3(1, 1, 1), bar * 0.95);
    // ponteiro a rodar dentro do círculo (1 volta a cada 2 s)
    float2 dv = p - c;
    float ang = atan2(dv.y, dv.x);
    float target = frac(tm * 0.5) * 6.2831853 - 3.14159265;
    float da = abs(atan2(sin(ang - target), cos(ang - target)));
    float hand = (1.0 - smoothstep(0.0, 0.035, da)) * step(length(dv), r);
    col = lerp(col, float3(1, 1, 1), hand * 0.85);
    // fila de 10 quadrados em baixo: acende um por frame (um salto = frame perdido)
    if (q.y > 0.84 && q.y < 0.94 && q.x > 0.1 && q.x < 0.9) {
        float cellW = 0.08;
        float idx = floor((q.x - 0.1) / cellW);
        float lx = frac((q.x - 0.1) / cellW);
        float inside = step(0.12, lx) * step(lx, 0.88);
        float lit = (abs(idx - fmod(fr, 10.0)) < 0.5) ? 1.0 : 0.0;
        col = lerp(col, lit > 0.5 ? float3(1, 1, 1) : float3(0.08, 0.08, 0.08), inside);
    }
    return finish(col, 1);
}

// coordenadas (s,t) dentro do quadrilátero de saída, com perspetiva correta
float2 warpST(float2 px) {
    float3 p = float3(px, 1);
    float3 st = float3(dot(gHo0.xyz, p), dot(gHo1.xyz, p), dot(gHo2.xyz, p));
    return st.xy / st.z;
}

// cobertura do píxel junto às bordas do quadrilátero (anti-aliasing analítico, ~1 píxel)
float edgeAA(float2 st) {
    float2 fw = max(fwidth(st), 1e-6);
    float2 d = min(st, 1 - st) / fw;          // distância à borda mais próxima, em píxeis (negativa fora)
    return saturate(min(d.x, d.y) + 0.5);
}

float4 PS_Warp(VSOut i) : SV_Target {
    float2 st = warpST(i.pos.xy);
    float aa = edgeAA(st);
    float3 s3 = float3(st, 1);
    float3 uv = float3(dot(gHi0.xyz, s3), dot(gHi1.xyz, s3), dot(gHi2.xyz, s3));
    float4 c = t0.Sample(s0, uv.xy / uv.z);
    float3 rgb = (c.rgb - 0.5) * (1 + gAdjust.w) + 0.5;
    rgb *= (1 + gAdjust.rgb);
    return finish(rgb, c.a * aa);
}

float4 PS_WarpTest(VSOut i) : SV_Target {
    float2 st = warpST(i.pos.xy);
    float aa = edgeAA(st);
    i.q = saturate(st);
    float4 c = PS_Test(i);
    c.a *= aa;
    return c;
}

// ---------------------------------------------------------------------------
// Vídeo com efeitos: gParams.w = tipo (0 RGBA/BC, 1 NV12/P010, 2 HAP Q, 3 HAP Q Alpha)
// ---------------------------------------------------------------------------
float4 sampleKind(float2 uv) {
    int kind = (int)gParams.w;
    if (kind == 1) {
        float  y  = t0.Sample(s0, uv).r;
        float2 c  = t1.Sample(s0, uv).rg;
        float3 yuv = float3(y, c);
        return float4(dot(gYuvR.xyz, yuv) + gYuvR.w, dot(gYuvG.xyz, yuv) + gYuvG.w, dot(gYuvB.xyz, yuv) + gYuvB.w, 1);
    }
    if (kind == 2) return float4(ycocg(t0.Sample(s0, uv)), 1);
    if (kind == 3) return float4(ycocg(t0.Sample(s0, uv)), t1.Sample(s0, uv).r);
    return t0.Sample(s0, uv);
}

float2 fxUV(float2 uv, float4 f3) {
    float2 m = gVid.xy;                       // UV máximo (HAP com blocos de 4 px)
    float2 n = uv / m;                        // 0..1
    if (f3.x > 0.5) n.x = n.x > 0.5 ? 1 - n.x : n.x;
    if (f3.y > 0.5) n.y = n.y > 0.5 ? 1 - n.y : n.y;
    if (f3.z > 1.0) {
        float2 px = max(gVid.zw * m, 1) / f3.z;   // número de blocos
        n = (floor(n * px) + 0.5) / px;
    }
    return n * m;
}

float3 hueRotate(float3 c, float a) {
    const float3 k = float3(0.57735, 0.57735, 0.57735);
    float ca = cos(a);
    return c * ca + cross(k, c) * sin(a) + k * dot(k, c) * (1 - ca);
}

float3 applyFx(float3 c, float2 q, float4 f0, float4 f1, float4 f2) {
    const float3 lw = float3(0.2126, 0.7152, 0.0722);
    c = (c - 0.5) * (1 + f0.y) + 0.5 + f0.x;
    float l = dot(c, lw);
    c = lerp(float3(l, l, l), c, f0.z);
    if (abs(f0.w) > 0.0001) c = hueRotate(c, f0.w);
    c = lerp(c, 1 - c, f2.x);
    c = lerp(c, dot(c, lw) * f1.rgb * 1.6, f1.w);
    if (f2.y >= 0) { float t = step(f2.y, dot(saturate(c), lw)); c = float3(t, t, t); }
    if (f2.z > 0) { float d = length(q - 0.5) * 1.41421; c *= 1 - f2.z * smoothstep(0.35, 1.0, d); }
    return c;
}

float4 PS_Video(VSOut i) : SV_Target {
    float2 uv = fxUV(fxUV(i.uv, gFxA[3]), gFxB[3]);
    float4 c;
    float shift = (gFxA[2].w + gFxB[2].w) / max(gVid.z, 1);
    if (shift > 0) {
        float4 m = sampleKind(uv);
        c = float4(sampleKind(uv + float2(shift, 0)).r, m.g, sampleKind(uv - float2(shift, 0)).b, m.a);
    } else c = sampleKind(uv);
    float3 rgb = applyFx(c.rgb, i.q, gFxA[0], gFxA[1], gFxA[2]);
    rgb = applyFx(rgb, i.q, gFxB[0], gFxB[1], gFxB[2]);
    return finish(rgb, c.a);
}

// efeitos da composição: passo final sobre a composição inteira (RGBA)
float4 PS_Fx(VSOut i) : SV_Target {
    float2 uv = fxUV(i.uv, gFxB[3]);
    float4 c;
    float shift = gFxB[2].w / max(gVid.z, 1);
    if (shift > 0) {
        float4 m = t0.Sample(s0, uv);
        c = float4(t0.Sample(s0, uv + float2(shift, 0)).r, m.g, t0.Sample(s0, uv - float2(shift, 0)).b, m.a);
    } else c = t0.Sample(s0, uv);
    return finish(applyFx(c.rgb, i.q, gFxB[0], gFxB[1], gFxB[2]), c.a);
}

float4 PS_Solid(VSOut i) : SV_Target {
    return finish(gColor.rgb, gColor.a);
}
)HLSL"
R"HLSL(
// ---------------------------------------------------------------------------
// Geradores VJ (ordem = kGenerators em core/Generators.h)
// gFxA[0] = tipo, velocidade, tamanho, intensidade
// gFxA[1] = complexidade, batidas por ciclo, sincronizar com BPM, pulsar
// gFxA[2].x = fundo transparente
// gColor = cor A, gAdjust.rgb = cor B, gVid = tempo (s), batidas, largura, altura
// ---------------------------------------------------------------------------
float gh21(float2 p) { p = frac(p * float2(123.34, 456.21)); p += dot(p, p + 45.32); return frac(p.x * p.y); }
float gnoise(float2 p) {
    float2 i = floor(p), f = frac(p);
    f = f * f * (3 - 2 * f);
    return lerp(lerp(gh21(i), gh21(i + float2(1, 0)), f.x), lerp(gh21(i + float2(0, 1)), gh21(i + float2(1, 1)), f.x), f.y);
}
float gfbm(float2 p) { float v = 0, a = 0.5; [unroll] for (int k = 0; k < 5; ++k) { v += a * gnoise(p); p *= 2.03; a *= 0.5; } return v; }
float gmod(float x, float m) { return x - m * floor(x / m); }
cbuffer CBPoly : register(b1) {
    float4 gPolyInfo;          // x = nº de quadriláteros
    float4 gPoly[128];         // 2 float4 por quad: (TL, TR), (BR, BL) em 0..1
};
float gSegDist(float2 p, float2 a, float2 b, out float h) {
    float2 pa = p - a, ba = b - a;
    h = saturate(dot(pa, ba) / max(dot(ba, ba), 1e-6));
    return length(pa - ba * h);
}

float4 PS_Gen(VSOut i) : SV_Target {
    const float4 A = gFxA[0], B = gFxA[1];
    const int type = (int)(A.x + 0.5);
    const float speed = A.y, size = saturate(A.z), inten = saturate(A.w), cplx = saturate(B.x);
    const float div = max(B.y, 0.0625), pulseAmt = saturate(B.w);
    const bool sync = B.z > 0.5;
    const float t = gVid.x * speed;
    const float beats = sync ? gVid.y / div : gVid.x * speed * 2.0 / div;
    const float bp = frac(beats), bn = floor(beats);
    const float pulse = exp(-bp * 5.0);
    const float bright = lerp(1.0, 0.35 + 1.1 * pulse, pulseAmt);
    const float2 res = max(gVid.zw, 1);
    const float aspect = res.x / res.y;
    const float2 uv = i.q;
    const float2 p = (uv - 0.5) * float2(aspect, 1);
    const float3 ca = gColor.rgb, cb = gAdjust.rgb;
    const float r = length(p) + 1e-4, ang = atan2(p.y, p.x);
    float3 col = 0;

    if (type == 0) {            // túnel
        float z = (0.25 + size) / r + t * 0.6 + bn * 0.25 * (sync ? 1 : 0);
        float ring = frac(z * (1 + cplx * 3));
        float band = smoothstep(0.0, 0.06, ring) * smoothstep(0.55, 0.45, ring);
        float seg = step(0.5, frac(ang / 6.28318 * (2 + floor(cplx * 10)) + t * 0.05));
        col = lerp(ca, cb, seg) * band * saturate(r * 3) * bright;
    } else if (type == 1) {     // caleidoscópio
        float n = 3 + floor(cplx * 9), seg = 6.28318 / n;
        float a = abs(gmod(ang + t * 0.1, seg) - seg * 0.5);
        float2 q = float2(cos(a), sin(a)) * r * (3 + size * 6) + float2(t * 0.3, -t * 0.2);
        float v = sin(q.x * 2 + sin(q.y * 3 + t)) * sin(q.y * 2 + cos(q.x * 2 - t));
        col = lerp(ca, cb, 0.5 + 0.5 * v) * smoothstep(0.0, 0.5, abs(v) + 0.15) * bright;
    } else if (type == 2) {     // strobe
        bool on = bp < (0.04 + size * 0.5);
        float alt = cplx > 0.5 ? gmod(bn, 2) : 0;
        col = on ? lerp(ca, cb, alt) : 0;
    } else if (type == 3) {     // barras
        float nb = 2 + floor(cplx * 30), x = uv.x * nb, id = floor(x), f = frac(x);
        float d = gmod(bn - id, nb);
        float v = exp(-d * (2.5 - size * 2.2)) * (0.35 + 0.65 * pulse);
        float bar = smoothstep(0, 0.06, f) * smoothstep(1, 0.94, f);
        col = lerp(ca, cb, id / max(nb - 1, 1)) * v * bar;
    } else if (type == 4) {     // plasma
        float s = 3 + size * 8;
        float v = sin(p.x * s + t) + sin(p.y * s * 1.3 - t * 1.2) + sin((p.x + p.y) * (2 + cplx * 6) + t * 0.7) + sin(r * (4 + cplx * 10) - t * 1.5);
        col = lerp(ca, cb, 0.5 + 0.5 * sin(v * 0.785 * (1 + cplx))) * bright;
    } else if (type == 5) {     // estrelas
        [unroll] for (int L = 0; L < 4; ++L) {
            float depth = frac(L * 0.25 + t * 0.08);
            float sc = lerp(24, 1.5, depth) * (1 + size);
            float2 g = p * sc + L * 7.31;
            float2 id = floor(g);
            float2 f = frac(g) - 0.5 - (float2(gh21(id + 3.1), gh21(id + 7.7)) - 0.5) * 0.7;
            float h = gh21(id + L * 17.0);
            float s = smoothstep(0.05 + 0.08 * depth, 0, length(f)) * step(0.75 - cplx * 0.6, h) * smoothstep(0, 0.3, depth) * smoothstep(1, 0.8, depth);
            col += lerp(ca, cb, h) * s * 1.5;
        }
        col *= bright;
    } else if (type == 6) {     // grelha retro
        float hz = 0.55;
        if (uv.y > hz) {
            float dy = uv.y - hz + 0.01;
            float2 gp = float2(p.x / dy * (0.6 + cplx), 1.0 / dy + t * 2.0);
            float2 gl = abs(frac(gp) - 0.5);
            float line_ = smoothstep(0.06 + size * 0.06, 0.0, min(gl.x, gl.y) * (1 + (1 - dy) * 0.5));
            col = ca * line_ * saturate(dy * 3) * bright + cb * 0.08 * (1 - dy);
        } else {
            float2 sc2 = float2(p.x, uv.y - (hz - 0.2));
            float sr = 0.18 + size * 0.15;
            float sun = smoothstep(sr + 0.005, sr, length(sc2));
            float stripes = step(0.35, frac((uv.y - hz) * 40 + t * 0.5)) * (uv.y > hz - 0.15 ? 1 : 0);
            sun *= 1 - stripes * 0.9;
            col = cb * sun * (0.8 + 0.4 * pulse * pulseAmt) + lerp(cb * 0.15, ca * 0.05, uv.y / hz) * 0.6;
        }
    } else if (type == 7) {     // ondas da batida
        [unroll] for (int k = 0; k < 4; ++k) {
            float age = bp + k;
            float rad = age * (0.25 + size * 0.6);
            float w = 60 - cplx * 50;
            float ring = exp(-abs(r - rad) * w) * exp(-age * 0.9);
            col += lerp(ca, cb, gmod(bn - k, 2)) * ring * 1.6;
        }
    } else if (type == 8) {     // laser
        float2 q = uv - float2(0.5, 1.05);
        float a = atan2(q.x, -q.y);
        int n = 3 + (int)floor(cplx * 13);
        float spread = 0.4 + size * 0.8;
        float sweep = sin(t * 0.9) * 0.5;
        [unroll] for (int k = 0; k < 16; ++k) {
            if (k < n) {
                float ak = lerp(-spread, spread, k / max((float)(n - 1), 1.0)) * (0.6 + 0.4 * sin(t * 0.7)) + sweep;
                float beam = exp(-abs(a - ak) * 260) * (0.6 + 0.4 * pulse);
                col += lerp(ca, cb, gmod(k + bn, 2)) * beam * 2;
            }
        }
        col *= saturate(1.2 - length(q) * 0.6);
    } else if (type == 9) {     // xadrez
        float2 g = p * (2 + cplx * 14) * (1 + 0.08 * pulse * pulseAmt);
        float chk = gmod(floor(g.x) + floor(g.y) + bn, 2);
        col = lerp(ca, cb, chk) * bright;
    } else if (type == 10) {    // espiral
        float v = sin(ang * (2 + floor(cplx * 8)) + log(r) * (4 + size * 10) - t * 3);
        col = lerp(ca, cb, smoothstep(-0.25, 0.25, v)) * saturate(r * 3) * bright;
    } else if (type == 11) {    // raios de luz
        float2 q = uv - float2(0.5, -0.25);
        float a = atan2(q.x, q.y);
        float rays = pow(saturate(0.5 + 0.5 * sin(a * (6 + cplx * 20) + t * 0.4) * 0.7 + 0.3 * sin(a * 13 - t * 0.25)), 3 - size * 2);
        float fall = pow(saturate(1 - length(q) * 0.55), 1.5);
        col = lerp(cb * 0.2, ca, rays * fall) * lerp(1, 0.75 + 0.4 * pulse, pulseAmt);
    } else if (type == 12) {    // gradiente suave
        float v = 0.5 + 0.5 * sin(uv.x * 3.14159 * (1 + size * 2) + t * 0.3 + sin(uv.y * 2.5 + t * 0.2) * (1 + cplx * 2));
        col = lerp(ca, cb, v) * lerp(1, 0.75 + 0.35 * pulse, pulseAmt);
    } else if (type == 13) {    // bokeh
        col = lerp(cb * 0.25, ca * 0.08, uv.y);
        [unroll] for (int k = 0; k < 18; ++k) {
            float h1 = gh21(float2(k, 1.7)), h2 = gh21(float2(k, 9.3)), h3 = gh21(float2(k, 4.2));
            float2 pos = float2(frac(h1 + t * 0.015 * (0.5 + h2)) * (aspect + 0.6) - (aspect + 0.6) * 0.5, frac(h2 - t * 0.02 * (0.5 + h1)) * 1.4 - 0.7);
            float rad = 0.04 + 0.16 * size * (0.4 + h3);
            float c = smoothstep(rad, rad * (0.75 - cplx * 0.5), length(p - pos)) * (0.2 + 0.3 * h2);
            col += lerp(ca, cb, h1) * c;
        }
        col *= lerp(1, 0.75 + 0.4 * pulse, pulseAmt);
    } else if (type == 14) {    // nuvens
        float2 q = p * (1.5 + size * 3) + float2(t * 0.05, t * 0.02);
        float v = gfbm(q + gfbm(q * (1 + cplx) + t * 0.03));
        col = lerp(cb, ca, smoothstep(0.25, 0.85, v)) * lerp(1, 0.75 + 0.4 * pulse, pulseAmt);
    } else if (type == 15) {    // partículas
        col = cb * 0.12 * (1 - uv.y);
        [unroll] for (int L = 0; L < 3; ++L) {
            float sc = (12 + L * 10) * (1.5 - size);
            float2 g = float2(p.x * sc, (p.y + t * (0.05 + 0.04 * L)) * sc) + L * 3.7;
            float2 id = floor(g), f = frac(g) - 0.5;
            float h = gh21(id + L * 11.0);
            f += float2(sin(t + h * 6.28) * 0.25, 0);
            float s = smoothstep(0.12, 0, length(f)) * step(0.8 - cplx * 0.6, h);
            col += lerp(ca, cb, h) * s * (0.5 + 0.5 * sin(t * 2 + h * 30));
        }
        col *= lerp(1, 0.7 + 0.5 * pulse, pulseAmt);
    } else if (type == 16) {    // cor lisa
        col = ca * bright;
    } else if (type >= 18) {    // padrões para mapping (caixas, paredes): repetem-se bem em loop
        const float sc = 3.0 + size * 14.0;          // tamanho do padrão (repetições)
        const float2 q = uv * float2(aspect, 1) * sc;
        if (type == 18) {           // ondas op-art (zebra)
            float w = gfbm(q * 0.18 + float2(t * 0.05, -t * 0.04)) * (2 + cplx * 6);
            float v = sin((q.y + w + t * 0.4) * 3.14159);
            float l = smoothstep(-0.15, 0.15, v);
            col = lerp(ca * 0.06, cb, l) * bright;
        } else if (type == 19) {    // grelha néon (calibração / look de mapping)
            float2 f = abs(frac(q + float2(0, sync ? 0 : t * 0.1)) - 0.5);
            float line = min(f.x, f.y);
            float g = smoothstep(0.04 + cplx * 0.06, 0.0, line) + exp(-line * 18) * 0.35;
            float scan = exp(-abs(frac(uv.y - beats * 0.25) - 0.5) * 40) * pulse;
            col = lerp(ca, cb, scan) * g * bright + cb * scan * 0.2;
        } else if (type == 20) {    // riscas diagonais (tipo bengala de Natal)
            float d = (q.x + q.y) * 0.5 - t * 0.5;
            float k = frac(d);
            float st = smoothstep(0.0, 0.03, k) * smoothstep(0.5, 0.47, k);
            col = lerp(ca, cb, st) * bright;
        } else if (type == 21) {    // mosaico caleidoscópio (vitral)
            float2 cell = floor(q * 0.5), f = frac(q * 0.5) - 0.5;
            float n = 4 + floor(cplx * 8), segA = 6.28318 / n;
            float aa = atan2(f.y, f.x) + t * 0.15 * (gmod(cell.x + cell.y, 2) * 2 - 1);
            float rr = length(f);
            float a2 = abs(gmod(aa, segA) - segA * 0.5);
            float2 m = float2(cos(a2), sin(a2)) * rr * 6;
            float id = floor(m.x * 1.5 - beats * 0.5);
            float h = gh21(float2(id, floor(m.y * 3)));
            float3 c3 = h < 0.33 ? ca : h < 0.66 ? cb : lerp(ca, cb, 0.5).bgr;
            float tile = smoothstep(0.05, 0.12, frac(m.x * 1.5)) * smoothstep(0.05, 0.12, frac(m.y * 3));
            col = c3 * tile * step(rr, 0.5) * bright;
        } else if (type == 22) {    // manchas de luz (blobs) em pontos de LED
            float v = gfbm(q * 0.12 + float2(t * 0.06, t * 0.03));
            float m = smoothstep(0.5 - cplx * 0.15, 0.62, v);
            float2 dg = frac(q * 4) - 0.5;
            float ld = smoothstep(0.42, 0.3, length(dg));
            col = lerp(ca * 0.08, cb, m) * lerp(1, ld, 0.6) * bright;
        } else if (type == 23) {    // hexágonos a pulsar
            float2 r = float2(1, 1.7320508), hq = q * 0.8;
            float2 ha = gmod(hq, r) - r * 0.5, hb = gmod(hq - r * 0.5, r) - r * 0.5;
            float2 gv = dot(ha, ha) < dot(hb, hb) ? ha : hb;
            float2 hid = hq - gv;
            float e = max(abs(gv.x) * 0.866 + abs(gv.y) * 0.5, abs(gv.y));
            float edge = smoothstep(0.5, 0.44 - cplx * 0.1, e);
            float ph = gh21(floor(hid * 10)) ;
            float lit = exp(-gmod(bn + floor(ph * 8), 8) * 1.2) ;
            col = lerp(ca * 0.25, cb, lit) * edge * (0.4 + 0.6 * bright);
        } else if (type == 24) {    // labirinto (truchet)
            float2 cell = floor(q), f = frac(q) - 0.5;
            if (gh21(cell + floor(beats * 0.25) * 0.37 * (cplx > 0.5 ? 1 : 0)) > 0.5) f.x = -f.x;
            float d = abs(abs(f.x + f.y) - 0.5) / 1.4142;
            float a2 = min(length(f - 0.5), length(f + 0.5));
            d = min(d, abs(a2 - 0.5));
            float l = smoothstep(0.09, 0.03, d);
            float flow = 0.5 + 0.5 * sin((q.x + q.y) * 0.7 - t * 2);
            col = lerp(ca, cb, flow) * l * bright;
        } else {                    // pontos (meio-tom) em onda
            float2 cell = floor(q * 1.5), f = frac(q * 1.5) - 0.5;
            float w = 0.5 + 0.5 * sin(length(cell / sc - float2(aspect, 1) * 0.5) * (6 + cplx * 20) - t * 2);
            float d = smoothstep(0.45 * w + 0.03, 0.45 * w, length(f));
            col = lerp(ca, cb, w) * d * bright;
        }
)HLSL"
R"HLSL(
    } else if (type == 17) {    // contorno das slices (como o SliceTracer)
        const float2 P = uv * res;
        const int n = (int)gPolyInfo.x;
        const int mode = (int)(gFxA[2].y + 0.5);
        const float nt = clamp(floor(gFxA[2].z + 0.5), 1, 4);
        const float fillAmt = saturate(gFxA[2].w);
        const float thick = 1.0 + size * 14.0;
        const float glowW = 1.0 + inten * 24.0;
        const float trail = 0.03 + cplx * 0.6;
        [loop] for (int k = 0; k < 64; ++k) {
            if (k >= n) break;
            float4 q0 = gPoly[k * 2], q1 = gPoly[k * 2 + 1];
            float2 v0 = q0.xy * res, v1 = q0.zw * res, v2 = q1.xy * res, v3 = q1.zw * res;
            float l0 = length(v1 - v0), l1 = length(v2 - v1), l2 = length(v3 - v2), l3 = length(v0 - v3);
            float per = max(l0 + l1 + l2 + l3, 1);
            float h, d, best, bu;
            best = gSegDist(P, v0, v1, h); bu = h * l0;
            d = gSegDist(P, v1, v2, h); if (d < best) { best = d; bu = l0 + h * l1; }
            d = gSegDist(P, v2, v3, h); if (d < best) { best = d; bu = l0 + l1 + h * l2; }
            d = gSegDist(P, v3, v0, h); if (d < best) { best = d; bu = l0 + l1 + l2 + h * l3; }
            bu /= per;
            // dentro do quadrilátero (convexo)?
            float c0 = (v1.x - v0.x) * (P.y - v0.y) - (v1.y - v0.y) * (P.x - v0.x);
            float c1 = (v2.x - v1.x) * (P.y - v1.y) - (v2.y - v1.y) * (P.x - v1.x);
            float c2 = (v3.x - v2.x) * (P.y - v2.y) - (v3.y - v2.y) * (P.x - v2.x);
            float c3 = (v0.x - v3.x) * (P.y - v3.y) - (v0.y - v3.y) * (P.x - v3.x);
            bool inside = (c0 >= 0 && c1 >= 0 && c2 >= 0 && c3 >= 0) || (c0 <= 0 && c1 <= 0 && c2 <= 0 && c3 <= 0);
            float core = smoothstep(thick + 1.0, thick * 0.5, best);
            float glow = exp(-best / glowW) * 0.55 * inten;
            float edge = max(core, glow);
            float lit;
            float3 c;
            if (mode == 0) {            // contorno + luzes a correr pelo perímetro
                float tr = 0;
                [unroll] for (int j = 0; j < 4; ++j) {
                    if (j < nt) {
                        float head = frac(t * 0.25 + j / nt + k * 0.137);
                        tr = max(tr, exp(-frac(head - bu) / trail));
                    }
                }
                c = lerp(ca * 0.35, cb, tr) * bright;
                lit = 0.35 + 0.65 * tr;
            } else if (mode == 1) {     // radar a partir do centro
                float2 cc = res * 0.5;
                float a = atan2(P.y - cc.y, P.x - cc.x);
                float sw = frac(beats * 0.25) * 6.28318 - 3.14159;
                lit = exp(-gmod(sw - a, 6.28318) / (0.2 + trail * 3));
                c = lerp(ca * 0.15, cb, lit);
            } else if (mode == 2) {     // sequência: uma slice de cada vez, na batida
                lit = exp(-gmod(bn - k, max((float)n, 1)) * (2.6 - cplx * 2.2));
                c = lerp(ca * 0.08, cb, lit) * (0.5 + 0.5 * pulse);
            } else {                    // strobe por grupos (pares / ímpares alternam)
                lit = gmod(k + bn, 2) < 0.5 ? 1.0 : 0.04;
                c = lerp(ca, cb, gmod(k, 2)) * lit * (0.3 + 0.9 * pulse);
            }
            col += c * edge;
            if (inside && fillAmt > 0) col += lerp(ca, cb, 0.5) * fillAmt * lit * 0.6 * (mode == 0 ? bright : 1);
        }
    }

    col *= 0.4 + inten * 1.2;
    col = saturate(col);
    float a = gFxA[2].x > 0.5 ? saturate(max(col.r, max(col.g, col.b)) * 1.5) : 1.0;
    return float4(col, a);
}
)HLSL";

struct CBData {
    float pos[4][4];
    float uv[4][4];
    float color[4];
    float params[4];
    float yr[4], yg[4], yb[4];
    float ho[3][4];
    float hi[3][4];
    float adjust[4];
    float fxA[16];
    float fxB[16];
    float vid[4];
};

YuvMatrix makeYuvMatrix(bool bt709, bool fullRange, bool) {
    // coeficientes R = Y + a*Cr ; G = Y - b*Cb - c*Cr ; B = Y + d*Cb
    float a, b, c, d;
    if (bt709) { a = 1.5748f; b = 0.1873f; c = 0.4681f; d = 1.8556f; }
    else       { a = 1.4020f; b = 0.3441f; c = 0.7141f; d = 1.7720f; }
    float ys, yo, cs;
    if (fullRange) { ys = 1.f; yo = 0.f; cs = 1.f; }
    else           { ys = 255.f / 219.f; yo = -16.f / 255.f * ys; cs = 255.f / 224.f; }
    const float co = -128.f / 255.f; // offset do croma (antes da escala)
    YuvMatrix m;
    // R = ys*Y + yo + a*cs*(V+co)
    m.r[0] = ys; m.r[1] = 0;          m.r[2] = a * cs;  m.r[3] = yo + a * cs * co;
    m.g[0] = ys; m.g[1] = -b * cs;    m.g[2] = -c * cs; m.g[3] = yo - b * cs * co - c * cs * co;
    m.b[0] = ys; m.b[1] = d * cs;     m.b[2] = 0;       m.b[3] = yo + d * cs * co;
    return m;
}

static ComPtr<ID3DBlob> compile(const char* entry, const char* target, std::string* err) {
    ComPtr<ID3DBlob> blob, errors;
    HRESULT hr = D3DCompile(kHlsl, strlen(kHlsl), "playerslice.hlsl", nullptr, nullptr, entry, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &errors);
    if (FAILED(hr)) {
        if (err) *err = std::string("Shader ") + entry + ": " + (errors ? (const char*)errors->GetBufferPointer() : "erro");
        return nullptr;
    }
    return blob;
}

bool Gfx::compileShaders(std::string* err) {
    auto vs = compile("VS", "vs_5_0", err);
    if (!vs) return false;
    if (FAILED(m_dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &m_vs))) return false;
    const char* names[] = {"PS_RGBA", "PS_YUV", "PS_YCoCg", "PS_YCoCgAlpha", "PS_Test", "PS_Solid", "PS_Warp", "PS_WarpTest", "PS_Video", "PS_Fx", "PS_Gen"};
    for (int i = 0; i < (int)PSKind::Count; ++i) {
        auto ps = compile(names[i], "ps_5_0", err);
        if (!ps) return false;
        if (FAILED(m_dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &m_ps[i]))) return false;
    }
    return true;
}

bool Gfx::init(const std::string& preferredGpu, std::string* err) {
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&m_factory));
    if (FAILED(hr)) { if (err) *err = "CreateDXGIFactory2 falhou"; return false; }

    // 1) placa escolhida nas Definições
    if (!preferredGpu.empty()) {
        ComPtr<IDXGIFactory1> f1; m_factory.As(&f1);
        ComPtr<IDXGIAdapter1> a;
        for (UINT i = 0; f1 && f1->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 d; a->GetDesc1(&d);
            if (toUtf8(d.Description) == preferredGpu) { m_adapter = a; break; }
        }
        if (!m_adapter) PS_WARN("Placa '%s' não encontrada — a usar a mais potente", preferredGpu.c_str());
    }
    // 2) senão, a gráfica de alto desempenho (a NVIDIA em vez da integrada)
    ComPtr<IDXGIFactory6> f6;
    if (!m_adapter && SUCCEEDED(m_factory.As(&f6))) {
        f6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&m_adapter));
    }
    if (!m_adapter) {
        ComPtr<IDXGIFactory1> f1; m_factory.As(&f1);
        ComPtr<IDXGIAdapter1> a; size_t best = 0;
        for (UINT i = 0; f1->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 d; a->GetDesc1(&d);
            if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            if (d.DedicatedVideoMemory >= best) { best = d.DedicatedVideoMemory; m_adapter = a; }
        }
    }
    if (m_adapter) {
        DXGI_ADAPTER_DESC1 d; m_adapter->GetDesc1(&d);
        m_adapterName = d.Description;
        m_vramMB = d.DedicatedVideoMemory / (1024 * 1024);
    }

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
#ifdef PS_D3D_DEBUG
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL got;
    hr = D3D11CreateDevice(m_adapter.Get(), m_adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                           flags, levels, 2, D3D11_SDK_VERSION, &m_dev, &got, &m_ctx);
    if (FAILED(hr)) {
        // sem suporte de vídeo (ex. drivers antigos): tentar sem a flag
        flags &= ~D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        hr = D3D11CreateDevice(m_adapter.Get(), m_adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr,
                               flags, levels, 2, D3D11_SDK_VERSION, &m_dev, &got, &m_ctx);
    }
    if (FAILED(hr)) { if (err) *err = "Não foi possível criar o dispositivo Direct3D 11"; return false; }

    // O descodificador por hardware usa o mesmo dispositivo noutra thread
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(m_ctx.As(&mt))) mt->SetMultithreadProtected(TRUE);

    ComPtr<IDXGIFactory5> f5;
    if (SUCCEEDED(m_factory.As(&f5))) {
        BOOL allow = FALSE;
        if (SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow)))) m_tearing = allow;
    }

    if (!compileShaders(err)) return false;

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(CBData);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    m_dev->CreateBuffer(&bd, nullptr, &m_cb);
    {
        D3D11_BUFFER_DESC pd = bd;
        pd.ByteWidth = 16 * (1 + 128);   // gPolyInfo + 64 quads × 2 float4
        m_dev->CreateBuffer(&pd, nullptr, &m_cbPoly);
    }

    D3D11_SAMPLER_DESC sd{};
    // anisotrópico: superfícies muito inclinadas (perspetiva) ficam nítidas sem serrilhado
    sd.Filter = D3D11_FILTER_ANISOTROPIC;
    sd.MaxAnisotropy = 8;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    m_dev->CreateSamplerState(&sd, &m_sampLinear);
    sd.MaxAnisotropy = 1;
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    m_dev->CreateSamplerState(&sd, &m_sampPoint);

    auto mkBlend = [&](Blend b, D3D11_BLEND src, D3D11_BLEND dst, bool enable) {
        D3D11_BLEND_DESC d{};
        auto& rt = d.RenderTarget[0];
        rt.BlendEnable = enable;
        rt.SrcBlend = src; rt.DestBlend = dst; rt.BlendOp = D3D11_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D11_BLEND_ONE; rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA; rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        m_dev->CreateBlendState(&d, &m_blend[(int)b]);
    };
    mkBlend(Blend::Alpha,    D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, true);
    mkBlend(Blend::Add,      D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_ONE, true);
    mkBlend(Blend::Multiply, D3D11_BLEND_DEST_COLOR, D3D11_BLEND_INV_SRC_ALPHA, true);
    mkBlend(Blend::Screen,   D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_ONE, true);
    mkBlend(Blend::Opaque,   D3D11_BLEND_ONE, D3D11_BLEND_ZERO, false);

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    m_dev->CreateRasterizerState(&rd, &m_rsNormal);
    rd.ScissorEnable = TRUE;
    m_dev->CreateRasterizerState(&rd, &m_rsScissor);

    PS_INFO("GPU: %s (%zu MB VRAM), feature level %x, tearing=%d", toUtf8(m_adapterName).c_str(), m_vramMB, (unsigned)got, (int)m_tearing);
    return true;
}

void Gfx::shutdown() {
    if (m_ctx) { m_ctx->ClearState(); m_ctx->Flush(); }
    for (auto& p : m_ps) p.Reset();
    for (auto& b : m_blend) b.Reset();
    m_vs.Reset(); m_cb.Reset(); m_cbPoly.Reset(); m_sampLinear.Reset(); m_sampPoint.Reset();
    m_rsNormal.Reset(); m_rsScissor.Reset();
    m_ctx.Reset(); m_dev.Reset(); m_adapter.Reset(); m_factory.Reset();
}

bool Gfx::createRT(RenderTarget& rt, int w, int h, DXGI_FORMAT fmt, bool mips) {
    rt = {};
    if (w <= 0 || h <= 0) return false;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w; td.Height = h; td.MipLevels = mips ? 0 : 1; td.ArraySize = 1;
    td.Format = fmt; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (mips) td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (FAILED(m_dev->CreateTexture2D(&td, nullptr, &rt.tex))) { PS_ERROR("Falha a criar render target %dx%d", w, h); return false; }
    m_dev->CreateRenderTargetView(rt.tex.Get(), nullptr, &rt.rtv);
    m_dev->CreateShaderResourceView(rt.tex.Get(), nullptr, &rt.srv);
    rt.w = w; rt.h = h;
    return true;
}

void Gfx::genMips(const RenderTarget& rt) {
    if (!rt.srv) return;
    D3D11_TEXTURE2D_DESC td{};
    rt.tex->GetDesc(&td);
    if (td.MipLevels <= 1) return;
    std::lock_guard<std::recursive_mutex> lk(m_ctxMutex);
    m_ctx->OMSetRenderTargets(0, nullptr, nullptr);   // o mip 0 não pode estar ligado como alvo
    m_ctx->GenerateMips(rt.srv.Get());
}

static DXGI_FORMAT planeFormat(DXGI_FORMAT fmt, int plane) {
    if (fmt == DXGI_FORMAT_NV12) return plane == 0 ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8G8_UNORM;
    if (fmt == DXGI_FORMAT_P010 || fmt == DXGI_FORMAT_P016) return plane == 0 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R16G16_UNORM;
    return fmt;
}

bool Gfx::ensureVideoTexture(VideoTexture& vt, int w, int h, DXGI_FORMAT fmt, DXGI_FORMAT fmt2, bool dynamic) {
    if (vt.valid() && vt.w == w && vt.h == h && vt.fmt == fmt && vt.fmt2 == fmt2) return true;
    vt = {};
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = fmt; td.SampleDesc.Count = 1;
    td.Usage = dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT;
    td.CPUAccessFlags = dynamic ? D3D11_CPU_ACCESS_WRITE : 0;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(m_dev->CreateTexture2D(&td, nullptr, &vt.tex[0]))) {
        PS_ERROR("Falha a criar textura de vídeo %dx%d fmt=%d", w, h, (int)fmt);
        return false;
    }
    bool biplanar = fmt == DXGI_FORMAT_NV12 || fmt == DXGI_FORMAT_P010 || fmt == DXGI_FORMAT_P016;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    sd.Format = planeFormat(fmt, 0);
    if (FAILED(m_dev->CreateShaderResourceView(vt.tex[0].Get(), &sd, &vt.srv[0]))) { vt = {}; return false; }
    if (biplanar) {
        sd.Format = planeFormat(fmt, 1);
        if (FAILED(m_dev->CreateShaderResourceView(vt.tex[0].Get(), &sd, &vt.srv[1]))) { vt = {}; return false; }
    } else if (fmt2 != DXGI_FORMAT_UNKNOWN) {
        td.Format = fmt2;
        if (FAILED(m_dev->CreateTexture2D(&td, nullptr, &vt.tex[1]))) { vt = {}; return false; }
        m_dev->CreateShaderResourceView(vt.tex[1].Get(), nullptr, &vt.srv[1]);
    }
    vt.fmt = fmt; vt.fmt2 = fmt2; vt.w = w; vt.h = h;
    return true;
}

void Gfx::setTarget(ID3D11RenderTargetView* rtv, int w, int h) {
    m_ctx->OMSetRenderTargets(1, &rtv, nullptr);
    D3D11_VIEWPORT vp{0, 0, (float)w, (float)h, 0, 1};
    m_ctx->RSSetViewports(1, &vp);
    clearScissor();
}

void Gfx::clear(ID3D11RenderTargetView* rtv, float r, float g, float b, float a) {
    float c[4] = {r, g, b, a};
    m_ctx->ClearRenderTargetView(rtv, c);
}

void Gfx::setScissor(int x, int y, int w, int h) {
    D3D11_RECT r{x, y, x + w, y + h};
    m_ctx->RSSetScissorRects(1, &r);
    m_scissor = true;
}

void Gfx::clearScissor() { m_scissor = false; }

void Gfx::rectToNdc(float x, float y, float w, float h, int tw, int th, float out[4][2]) {
    float x0 = x / tw * 2.f - 1.f, x1 = (x + w) / tw * 2.f - 1.f;
    float y0 = 1.f - y / th * 2.f, y1 = 1.f - (y + h) / th * 2.f;
    out[0][0] = x0; out[0][1] = y0;
    out[1][0] = x1; out[1][1] = y0;
    out[2][0] = x0; out[2][1] = y1;
    out[3][0] = x1; out[3][1] = y1;
}

void Gfx::drawQuad(const QuadParams& q) {
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(m_ctx->Map(m_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    CBData* cb = (CBData*)m.pData;
    memset(cb, 0, sizeof(CBData));
    for (int i = 0; i < 4; ++i) {
        cb->pos[i][0] = q.pos[i][0]; cb->pos[i][1] = q.pos[i][1];
        cb->uv[i][0] = q.uv[i][0];   cb->uv[i][1] = q.uv[i][1];
    }
    memcpy(cb->color, q.color, sizeof(cb->color));
    cb->params[0] = q.opacity; cb->params[1] = q.brightness; cb->params[2] = q.aspect;
    if (q.yuv) { memcpy(cb->yr, q.yuv->r, 16); memcpy(cb->yg, q.yuv->g, 16); memcpy(cb->yb, q.yuv->b, 16); }
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) { cb->ho[r][c] = q.hOutInv[r * 3 + c]; cb->hi[r][c] = q.hIn[r * 3 + c]; }
    memcpy(cb->adjust, q.adjust, sizeof(cb->adjust));
    memcpy(cb->fxA, q.fxA, sizeof(cb->fxA));
    memcpy(cb->fxB, q.fxB, sizeof(cb->fxB));
    memcpy(cb->vid, q.vid, sizeof(cb->vid));
    cb->params[3] = q.kind;
    m_ctx->Unmap(m_cb.Get(), 0);

    m_ctx->IASetInputLayout(nullptr);
    m_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    m_ctx->VSSetShader(m_vs.Get(), nullptr, 0);
    m_ctx->VSSetConstantBuffers(0, 1, m_cb.GetAddressOf());
    m_ctx->PSSetShader(m_ps[(int)q.ps].Get(), nullptr, 0);
    m_ctx->PSSetConstantBuffers(0, 1, m_cb.GetAddressOf());
    if (q.ps == PSKind::Gen && m_cbPoly) {
        D3D11_MAPPED_SUBRESOURCE pm;
        if (SUCCEEDED(m_ctx->Map(m_cbPoly.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &pm))) {
            float* d = (float*)pm.pData;
            memset(d, 0, 16 * (1 + 128));
            int n = std::clamp(q.polyCount, 0, 64);
            d[0] = (float)(q.polys ? n : 0);
            if (q.polys && n > 0) memcpy(d + 4, q.polys, sizeof(float) * 8 * n);
            m_ctx->Unmap(m_cbPoly.Get(), 0);
        }
        m_ctx->PSSetConstantBuffers(1, 1, m_cbPoly.GetAddressOf());
    }
    ID3D11ShaderResourceView* srvs[2] = {q.srv0, q.srv1};
    m_ctx->PSSetShaderResources(0, 2, srvs);
    ID3D11SamplerState* s = q.pointSample ? m_sampPoint.Get() : m_sampLinear.Get();
    m_ctx->PSSetSamplers(0, 1, &s);
    float bf[4] = {0, 0, 0, 0};
    m_ctx->OMSetBlendState(m_blend[(int)q.blend].Get(), bf, 0xFFFFFFFF);
    m_ctx->RSSetState(m_scissor ? m_rsScissor.Get() : m_rsNormal.Get());
    m_ctx->Draw(4, 0);
    ID3D11ShaderResourceView* nulls[2] = {nullptr, nullptr};
    m_ctx->PSSetShaderResources(0, 2, nulls);
}

} // namespace ps
