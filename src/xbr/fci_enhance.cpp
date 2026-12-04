// Rendering enhancements on the D3D12 layer (gpu/ext.h) and the graphics options (fci_gfx.h): ambient
// occlusion, edge anti-aliasing, shadow filtering and scaling.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>

#include "../fci_ocean.h"
#include "app/app.h"
#include "core/log.h"
#include "fci_gfx.h"
#include "fci_glyphs.h"
#include "fci_quicksave.h"
#include "fci_texmods.h"
#include "gpu/ext.h"
#include "gpu/texture.h"

// ---- options ---------------------------------------------------------------------------------
namespace {
std::mutex g_opt_mu;
std::atomic<uint32_t> g_opt_gen{1};
}   // namespace

namespace fci_gfx {
uint32_t Generation() { return g_opt_gen.load(std::memory_order_acquire); }

std::string Value(const char* name)
{
    std::lock_guard lock(g_opt_mu);
    const char* e = std::getenv(name);
    return e ? e : "";
}

float Number(const char* name, float fallback)
{
    std::string v = Value(name);
    char* end = nullptr;
    float f = v.empty() ? fallback : std::strtof(v.c_str(), &end);
    return end && end != v.c_str() ? f : fallback;
}
}   // namespace fci_gfx

extern "C" int fci_gfx_set(const char* key_value)
{
    const char* eq = std::strchr(key_value, '=');
    if (std::strncmp(key_value, "RECOMP_FCI_XBR_", 15) != 0 || !eq)
        return 0;
    {
        std::lock_guard lock(g_opt_mu);
        if (_putenv(key_value) != 0)
            return 0;
    }
    g_opt_gen.fetch_add(1, std::memory_order_acq_rel);
    std::fprintf(stderr, "[FCI] graphics option %s\n", key_value);
    return 1;
}

// ---- the extension -----------------------------------------------------------------------------
namespace {
using gpu::Context;
using gpu::State;
using gpu::Target;
using Microsoft::WRL::ComPtr;

extern "C" double fci_game_clock(void);   // fci_trace.c: the engine timer's clock, seconds
// fci_predator_disc.c: an entry of the Predator disc's common archive (unpacked, malloc'd), or NULL
extern "C" uint8_t* fci_predator_disc_read(const char* dir, const char* path, size_t* len);

constexpr DXGI_FORMAT kBgra = DXGI_FORMAT_B8G8R8A8_UNORM;
constexpr DXGI_FORMAT kDepthRead = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;   // d3d12.cpp's host depth, as read
constexpr DXGI_FORMAT kAoFormat = DXGI_FORMAT_R16G16_FLOAT;                // occlusion, depth
// NV2A methods the trigger reads (gpu/state.h names them; SimpleState is d3d12.cpp's)
constexpr uint32_t kMBlendEnable = 0x304, kMSrcBlend = 0x344, kMZWriteEnable = 0x35C;
constexpr uint32_t kBlendSrcAlpha = 0x302;
constexpr uint32_t kBlendZero = 0, kBlendOne = 1;   // D3DBLEND_*, as the guest sets them
constexpr uint32_t kBlendSrcColor = 0x300, kBlendInvSrcAlpha = 0x303, kBlendDestColor = 0x306;
constexpr uint32_t kRsZEnable = 143;
constexpr uint32_t kRsFogEnable = 92;   // D3DRS_FOGENABLE
constexpr uint32_t kRsFogColor = 138;   // D3DRS_FOGCOLOR
constexpr uint32_t kOpaqueDraws = 4;    // world draws before the scene counts as a 3D frame
// the D3D transform slots, by D3DTRANSFORMSTATETYPE (the State's transforms are indexed by these)
constexpr uint32_t kTsView = 2;         // D3DTS_VIEW
constexpr uint32_t kTsProjection = 3;   // D3DTS_PROJECTION

const char* kAoHlsl = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; float4 p2; };
Texture2D src0 : register(t0);
Texture2D src1 : register(t1);
Texture2D src2 : register(t2);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
// ao: p0 = texel size, tan of the half field of view (x, y); p1 = radius (depth units), strength, fade from, to;
// p2.x = 1: the late pass, src1 the depth when the first ran (a pixel it already occluded is left alone)
float Dep(float2 uv) { return src0.SampleLevel(ps, uv, 0).r; }
float3 Pos(float2 uv, float d) { return float3((uv * float2(2, -2) + float2(-1, 1)) * p0.zw * d, d); }
float2 ao(O i) : SV_Target {
    float2 uv = i.uv;
    float d = Dep(uv);
    if (d <= 0 || d >= 0.9999) return float2(1, d);
    if (p2.x > 0.5 && src1.SampleLevel(ps, uv, 0).r == d) return float2(1, d);
    float3 P = Pos(uv, d);
    float2 px = p0.xy;
    float dl = Dep(uv - float2(px.x, 0)), dr = Dep(uv + float2(px.x, 0));
    float du = Dep(uv - float2(0, px.y)), dd = Dep(uv + float2(0, px.y));
    // the neighbours on the same surface: the nearer one in depth on each axis
    float3 tx = abs(dr - d) < abs(d - dl) ? Pos(uv + float2(px.x, 0), dr) - P : P - Pos(uv - float2(px.x, 0), dl);
    float3 ty = abs(dd - d) < abs(d - du) ? Pos(uv + float2(0, px.y), dd) - P : P - Pos(uv - float2(0, px.y), du);
    float3 n = normalize(cross(tx, ty));
    if (dot(n, P) > 0) n = -n;
    float2 ruv = 0.5 * p1.x / (d * p0.zw);
    float shrink = min(1.0, 0.12 / max(ruv.y, 1e-6));  // near the camera: at most an eighth of the screen,
    ruv *= shrink;                                     // and the radius in the world with it
    float r = p1.x * shrink;
    float noise = frac(52.9829189 * frac(dot(i.p.xy, float2(0.06711056, 0.00583715))));
    float occ = 0;
    const int N = 16;
    [unroll] for (int k = 0; k < N; k++) {
        float t = (k + noise) / N;
        float a = 2.39996323 * k + noise * 6.2831853;
        float2 suv = uv + float2(cos(a), sin(a)) * ruv * t;
        float3 v = (Pos(suv, Dep(suv)) - P) / r;
        float vv = dot(v, v);
        occ += saturate(dot(n, v) * rsqrt(vv + 1e-6) - 0.1) * saturate(1 - vv);
    }
    float A = saturate(1 - p1.y * occ * (2.0 / N));
    return float2(lerp(A, 1, saturate((d - p1.z) / max(p1.w - p1.z, 1e-6))), d);
}
// blur: p0.xy = one texel along the axis
float2 blur(O i) : SV_Target {
    float2 c = src0.SampleLevel(ps, i.uv, 0).rg;
    float sum = c.r, sw = 1;
    [unroll] for (int k = -4; k <= 4; k++) {
        if (k == 0) continue;
        float2 s = src0.SampleLevel(ps, i.uv + p0.xy * k, 0).rg;
        float w = exp(-k * k / 12.0) * saturate(1 - abs(s.g - c.g) / (0.03 * c.g + 1e-6));
        sum += s.r * w;
        sw += w;
    }
    return float2(sum / sw, c.g);
}
// apply: p0.x = 2 shows the occlusion alone, 3 only on the right half (a same frame comparison);
// p1 = the game's fog: end (depth units), thickness; p2.rgb its colour. The surface's colour already holds
// the game's per-vertex fog, (1 - f) * C + f * fog: occlude only the surface's share, so fog stays over it
float4 apply(O i) : SV_Target {
    float4 c = src0.SampleLevel(ps, i.uv, 0);
    float a = src1.SampleLevel(ps, i.uv, 0).r;
    if (p0.x > 1.5 && p0.x < 2.5) return float4(a, a, a, c.a);
    if (p0.x > 2.5 && i.uv.x < 0.5) return c;
    if (p0.x > 2.5 && abs(i.uv.x - 0.5) < 0.001) return float4(1, 0, 0, c.a);
    float d = src2.SampleLevel(ps, i.uv, 0).r;
    float3 S = p2.rgb * (p1.y * saturate(d / max(p1.x, 1e-6)));
    return float4(S + (c.rgb - S) * a, c.a);
}
)";

// Edge anti-aliasing (RECOMP_FCI_XBR_AA), after FXAA: blend across luma edges by the distance to the
// edge's nearer end. p0 = texel size; p1.x = 2 leaves the left half alone (a side-by-side comparison).
// The host notice (quick save, the fog toggle): 5x7 glyphs from fci_quicksave over a dimmed box, drawn on the
// presented picture so it shows at any render scale. p[0]: the text's top left in pixels, pixels per font
// pixel, characters; p[1].xy the size; glyph i in p[2 + i / 2] (.xy or .zw: rows 0-3, rows 4-6, 5 bits a row).
const char* kNoticeHlsl = R"(
cbuffer P : register(b1) { float4 p[17]; };
Texture2D src0 : register(t0);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float4 notice(O i) : SV_Target {
    float4 c = src0.SampleLevel(ps, i.uv, 0);
    float2 q = (i.uv * p[1].xy - p[0].xy) / p[0].z;
    float n = p[0].w;
    if (q.x < -2 || q.y < -2 || q.x >= n * 6 + 1 || q.y >= 9) return c;
    float3 col = lerp(c.rgb, float3(0.05, 0.05, 0.05), 0.75);
    int ci = (int)floor(q.x / 6), gx = (int)floor(q.x) - ci * 6, gy = (int)floor(q.y);
    if (q.x >= 0 && q.y >= 0 && gy < 7 && ci < (int)n && gx < 5) {
        float4 v = p[2 + ci / 2];
        float2 g = (ci & 1) ? v.zw : v.xy;
        uint bits = (uint)(gy < 4 ? g.x : g.y), row = (uint)(gy < 4 ? gy : gy - 4);
        if ((bits >> (row * 5 + 4 - gx)) & 1) col = float3(1, 1, 1);
    }
    return float4(col, c.a);
}
)";

// The debug shadow volume's lines over the picture. p[0]: size in pixels, edge count, line half-width;
// p[1 + i]: edge i's ends in pixels; p[13 + i].rgb its colour.
const char* kBoxHlsl = R"(
cbuffer P : register(b1) { float4 p[25]; };
Texture2D src0 : register(t0);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float4 box(O i) : SV_Target {
    float4 c = src0.SampleLevel(ps, i.uv, 0);
    float2 q = i.uv * p[0].xy;
    float3 col = c.rgb;
    for (int k = 0; k < (int)p[0].z; k++) {
        float2 a = p[1 + k].xy, ab = p[1 + k].zw - a;
        float t = saturate(dot(q - a, ab) / max(dot(ab, ab), 1e-6));
        col = lerp(col, p[13 + k].rgb, saturate(p[0].w - length(q - a - ab * t)));
    }
    return float4(col, c.a);
}
)";

const char* kAaHlsl = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; };
Texture2D src0 : register(t0);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float3 C(float2 uv) { return src0.SampleLevel(ls, uv, 0).rgb; }
float L(float2 uv) { return dot(C(uv), float3(0.299, 0.587, 0.114)); }
float4 aa(O i) : SV_Target {
    float2 uv = i.uv, px = p0.xy;
    float4 cm = src0.SampleLevel(ps, uv, 0);
    if (p1.x > 1.5 && uv.x < 0.5) return cm;
    float lm = dot(cm.rgb, float3(0.299, 0.587, 0.114));
    float ln = L(uv + float2(0, -px.y)), lsth = L(uv + float2(0, px.y));
    float le = L(uv + float2(px.x, 0)), lw = L(uv + float2(-px.x, 0));
    float hi = max(lm, max(max(ln, lsth), max(le, lw))), lo = min(lm, min(min(ln, lsth), min(le, lw)));
    float range = hi - lo;
    if (range < max(0.0312, hi * 0.125)) return cm;
    float lnw = L(uv - px), lse = L(uv + px);
    float lne = L(uv + float2(px.x, -px.y)), lsw = L(uv + float2(-px.x, px.y));
    float eh = abs(lnw + lne - 2 * ln) + 2 * abs(lw + le - 2 * lm) + abs(lsw + lse - 2 * lsth);
    float ev = abs(lnw + lsw - 2 * lw) + 2 * abs(ln + lsth - 2 * lm) + abs(lne + lse - 2 * le);
    bool horz = eh >= ev;
    float l1 = horz ? ln : lw, l2 = horz ? lsth : le;
    float g1 = abs(l1 - lm), g2 = abs(l2 - lm);
    float stepv = horz ? px.y : px.x;
    float ledge, grad;
    if (g1 >= g2) { stepv = -stepv; ledge = 0.5 * (l1 + lm); grad = g1; }
    else { ledge = 0.5 * (l2 + lm); grad = g2; }
    float2 e = uv + (horz ? float2(0, stepv * 0.5) : float2(stepv * 0.5, 0));
    float2 dir = horz ? float2(px.x, 0) : float2(0, px.y);
    float2 a = e - dir, b = e + dir;
    float da = L(a) - ledge, db = L(b) - ledge;
    bool ea = abs(da) >= grad * 0.25, eb = abs(db) >= grad * 0.25;
    const float steps[10] = {1, 1, 1, 1.5, 2, 2, 2, 4, 8, 8};
    [unroll] for (int k = 0; k < 10; k++) {
        if (ea && eb) break;
        if (!ea) { a -= dir * steps[k]; da = L(a) - ledge; ea = abs(da) >= grad * 0.25; }
        if (!eb) { b += dir * steps[k]; db = L(b) - ledge; eb = abs(db) >= grad * 0.25; }
    }
    float dist_a = horz ? uv.x - a.x : uv.y - a.y, dist_b = horz ? b.x - uv.x : b.y - uv.y;
    bool near_a = dist_a < dist_b;
    float off = 0.5 - min(dist_a, dist_b) / (dist_a + dist_b);
    if (((near_a ? da : db) < 0) == (lm < ledge)) off = 0;  // the nearer end is not where this edge ends
    float avg = (2 * (ln + lsth + le + lw) + lnw + lne + lsw + lse) / 12;
    float sub = saturate(abs(avg - lm) / range);
    sub = (-2 * sub + 3) * sub * sub;
    off = max(off, sub * sub * 0.75);
    float2 f = uv + (horz ? float2(0, off * stepv) : float2(off * stepv, 0));
    return float4(C(f), cm.a);
}
)";

// Post-pass fog (RECOMP_FCI_XBR_FOG): height fog and a ground layer in place of the console's per-vertex
// fog; formulas in docs/rendering.md. "ring" gathers the sky's horizon colour per azimuth into a 64 x 1
// target kept across frames; "fog" composites in place with c.Feedback. p7.z: 1 the fog, 2 the debug.
// p0 = (texel_x, texel_y, tan_x, tan_y); p1 = (s0, a, H, h0); p2 = (sun_dir, sun_strength);
// p3 = (fog_col, w-units/metre); p4..p6 the view rows (world to view, translation in .w);
// p7 = (thickness, sky knee, mode, water_h); p8 = (view z sign, -, -, -); p9 = (layer density, layer top,
// soft, seconds); p10 = (noise, noise size m, sky ray m, -); p11 = (sun colour, sky tint);
// p12 = (march steps, march metres, cap, glow blur axis); p13 = (glow, wisp strength, wisp size m, desaturate)
const char* kFogHlsl = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; float4 p2; float4 p3; float4 p4; float4 p5; float4 p6; float4 p7; float4 p8; float4 p9; float4 p10; float4 p11; float4 p12; float4 p13; };
Texture2D dep  : register(t0);   // the W-buffer depth (0..1 in .r)
Texture2D colr : register(t1);   // the scene colour (the glow's blurred texture in the glow passes)
Texture2D ring : register(t2);   // the horizon colour per azimuth, 64 x 1
Texture2D glow : register(t3);   // the blurred bright parts, an eighth of the scene
SamplerState sr : register(s0);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
// the world position (metres) of a view-space point: R^T * (Pvm - t), the view rows are R
float3 World(float3 Pvm) {
    float3 dv = Pvm - float3(p4.w, p5.w, p6.w);
    return float3(dot(dv, p4.xyz), dot(dv, p5.xyz), dot(dv, p6.xyz));
}
bool Sky(float d) { return d <= 0.0 || d >= 0.9999; }
// the fog amount for an optical depth: the editor's thickness scales the density, so far enough is always
// fully fogged; p12.z 1: the game's meaning, thickness caps the opacity
float Amount(float tau) {
    tau = clamp(tau, 0.0, 50.0);
    return p12.z > 0.5 ? p7.x * (1.0 - exp(-tau)) : 1.0 - exp(-tau * p7.x);
}
// each bin: the visible sky a little above the horizon at its azimuth; none visible: keep the old value
float4 ringp(O i) : SV_Target {
    float phi = (i.uv.x - 0.5) * 6.2831853;
    float3 acc = 0;
    float n = 0;
    [unroll] for (int j = 0; j < 4; j++) {
        float e = 0.02 + 0.05 * j;
        float3 dw = float3(cos(phi) * sqrt(1.0 - e * e), sin(phi) * sqrt(1.0 - e * e), e);
        float3 v = float3(dot(p4.xyz, dw), dot(p5.xyz, dw), dot(p6.xyz, dw));
        if (v.z * p8.x <= 1e-4) continue;   // behind the camera
        float2 nd = v.xy * (p8.x / v.z) / p0.zw;
        if (abs(nd.x) > 0.98 || abs(nd.y) > 0.98) continue;
        float2 uv = float2(nd.x * 0.5 + 0.5, 0.5 - nd.y * 0.5);
        if (!Sky(dep.SampleLevel(sr, uv, 0).r)) continue;
        acc += colr.SampleLevel(sr, uv, 0).rgb;
        n += 1.0;
    }
    if (n < 0.5) discard;
    return float4(acc / n, 1);
}
float4 ringinit(O i) : SV_Target { return float4(p3.xyz, 0); }   // alpha: how much sky a bin has seen
// the fog's colour along a world ray: the game's fog colour tinted by how the sky's horizon at this azimuth
// (bins blurred, weighted by what they saw) differs from the horizon's mean; plus the sun's glow
float3 FogCol(float3 rd) {
    float x = (atan2(rd.y, rd.x) / 6.2831853 + 0.5) * 64.0 - 0.5;   // bin centres at integers
    int i0 = (int)floor(x);
    float fx = x - i0;
    float4 dc = 0, mc = 0;
    [unroll] for (int k = -7; k <= 8; k++) {   // a tent 8 bins wide, sliding with the ray: no steps
        float4 r = ring.Load(int3((i0 + k + 128) % 64, 0, 0));
        dc += float4(r.rgb * r.a, r.a) * max(0.0, 8.0 - abs(k - fx)) * 0.25;
    }
    [unroll] for (int j = 0; j < 16; j++) {
        float4 r = ring.Load(int3(j * 4, 0, 0));
        mc += float4(r.rgb * r.a, r.a);
    }
    // fades in with how much sky this direction and the ring have seen: a hard threshold made seams
    float3 ratio = clamp((dc.rgb / max(dc.a, 1e-3)) / max(mc.rgb / max(mc.a, 1e-3), 0.02), 0.7, 1.4);
    float3 tint = lerp(1.0, ratio, saturate(dc.a / 4.0) * saturate(mc.a / 2.0));
    // steeply down or up the azimuth means little and its bins fan out on screen: no tint there
    float3 col = p3.xyz * lerp(1.0, tint, p11.w * (1.0 - smoothstep(0.25, 0.7, abs(rd.z))));
    float mu = saturate(dot(rd, p2.xyz));
    return col + p11.xyz * p2.w * (0.6 * pow(mu, 8.0) + 0.4 * pow(mu, 64.0));
}
float H3(float3 q) { return frac(sin(dot(q, float3(127.1, 311.7, 74.7))) * 43758.5453); }
float VN3(float3 x) {
    float3 i = floor(x), f = frac(x);
    f = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(lerp(H3(i), H3(i + float3(1, 0, 0)), f.x), lerp(H3(i + float3(0, 1, 0)), H3(i + float3(1, 1, 0)), f.x), f.y),
                lerp(lerp(H3(i + float3(0, 0, 1)), H3(i + float3(1, 0, 1)), f.x), lerp(H3(i + float3(0, 1, 1)), H3(i + 1.0), f.x), f.y), f.z);
}
// the layer's density factor at p: drifting 3D noise, flattened vertically, mean about 1
float Mist(float3 p) {
    float3 q = p / float3(p10.y, p10.y, p10.y * 0.4) + p9.w * float3(0.031, 0.017, 0.004);
    float n = 0.65 * VN3(q) + 0.35 * VN3(q * 2.13 + 5.2);
    return lerp(1.0, 2.0 * saturate(0.5 + (n - 0.5) * 2.5), p10.x);
}
// the layer's density profile integrated over height: 1 below top - soft, a linear fade to 0 at top
float G(float h) {
    float b = p9.y - p9.z, a = clamp(h - b, 0.0, p9.z);
    return min(h, b) + a - a * a / (2.0 * p9.z);
}
// wisps: fine drifting mist near the camera, world-anchored so it moves past as the player walks;
// 4 slices along the ray, skipped past the pixel's distance (sky: none skipped)
float Wisps(float3 cam, float3 rd, float dist) {
    const float ds[4] = {2.5, 5.0, 8.5, 13.0};
    const float ls[4] = {2.5, 3.0, 3.5, 4.5};
    float tau = 0;
    [unroll] for (int s = 0; s < 4; s++) {
        if (ds[s] > dist) continue;
        float3 q = cam + rd * ds[s];
        float dens = p1.x * (p1.y + (1.0 - p1.y) * exp(-(q.z - p1.w) / p1.z))
                     + p9.x * saturate((p9.y - q.z) / p9.z);
        float3 nq = q / p13.z + p9.w * float3(0.12, 0.07, 0.03);
        float n = 0.65 * VN3(nq) + 0.35 * VN3(nq * 2.13 + 5.2);
        tau += p13.y * dens * saturate((n - 0.45) * 3.0) * ls[s] * 3.0;
    }
    return tau;
}
float LayerMean(float3 a, float3 b) {   // the closed form with the mean density
    float dh = b.z - a.z;
    float avg = abs(dh) < 1e-3 ? saturate((p9.y - a.z) / p9.z) : (G(b.z) - G(a.z)) / dh;
    return p9.x * length(b - a) * avg;
}
// glowdown: the scene's bright parts into an eighth: 4 bilinear taps at the 8 x 8 block's quadrant
// centres, each weighted by how bright it is, so only the bright sky and the sun get through
float4 glowdown(O i) : SV_Target {
    float2 c = i.uv;   // the block centre: the same normalised position in the scene
    float2 o = 2.0 * p0.xy;
    float3 acc = 0;
    [unroll] for (int j = 0; j < 4; j++) {
        float2 uv = c + float2((j & 1) * 2.0 - 1.0, (j >> 1) * 2.0 - 1.0) * o;
        float3 col = colr.SampleLevel(sr, uv, 0).rgb;
        acc += col * smoothstep(0.55, 1.0, dot(col, float3(0.299, 0.587, 0.114)));
    }
    return float4(acc * 0.25, 1.0);   // the mean over the block: a dim tap adds little
}
// glowblur: a 9-tap Gaussian, sigma 2.5 texels, across the glow; p12.w 0: across, 1: down
float4 glowblur(O i) : SV_Target {
    float2 st = (p12.w > 0.5 ? float2(1.0, 0.0) : float2(0.0, 1.0)) * 8.0 * p0.xy;   // one glow texel
    float3 acc = 0;
    float wsum = 0;
    [unroll] for (int k = -4; k <= 4; k++) {
        float wgt = exp(-k * k * 0.08);
        acc += colr.SampleLevel(sr, i.uv + k * st, 0).rgb * wgt;
        wsum += wgt;
    }
    return float4(acc / wsum, 1.0);
}
// the ground layer's optical depth from a to b: marched through the noise for the near in-layer part
// (p12.y metres, p12.x steps, jittered per pixel), the closed form beyond
float Layer(float3 a, float3 b, float jit) {
    if (p9.x <= 0.0) return 0.0;
    if (p12.x < 0.5 || p10.x <= 0.0) return LayerMean(a, b);
    float3 ab = b - a;
    float L = max(length(ab), 1e-3);
    float t0 = 0.0, t1 = 1.0;
    if (abs(ab.z) > 1e-3) {
        float tt = (p9.y - a.z) / ab.z;
        if (ab.z > 0.0) t1 = min(1.0, tt); else t0 = max(0.0, tt);
    } else if (a.z >= p9.y) return 0.0;
    if (t1 <= t0) return 0.0;
    float tm = min(t1, t0 + p12.y / L);
    float3 rd = ab / L, pa = a + ab * t0;
    float tau = LayerMean(a + ab * tm, a + ab * t1);
    int n = (int)p12.x;
    float ds = (tm - t0) * L / n;
    [loop] for (int k = 0; k < n; k++) {
        float3 q = pa + rd * ((k + jit) * ds);
        tau += p9.x * saturate((p9.y - q.z) / p9.z) * Mist(q) * ds;
    }
    return tau;
}
float4 fog(O i) : SV_Target {
    float2 uv = i.uv;
    float d = dep.SampleLevel(sr, uv, 0).r;
    float4 c = colr.SampleLevel(sr, uv, 0);
    float2 ndc = uv * float2(2, -2) + float2(-1, 1);
    float3 dir = float3(ndc * p0.zw, p8.x);   // the view-space ray, unnormalized; p8.x: forward is +z or -z
    float3 cam = World(float3(0, 0, 0));      // the camera, at the origin in view space
    float3 rd = normalize(World(dir) - cam);  // the world-space view ray
    float jit = frac(52.9829189 * frac(dot(i.p.xy, float2(0.06711056, 0.00583715))));
    if (p7.z > 1.5 && p7.z < 2.5) {   // the debug (mode 2; mode 3 is the volume)
        if (Sky(d)) return float4(0, 0, 0, c.a);
        float3 Pw = World(dir * (d * 16777215.0 / p3.w));
        float band = frac(Pw.z * 0.5);
        float3 col = float3(band, 1.0 - band, 0.4);
        col = lerp(col, float3(1, 1, 1), saturate(1.0 - abs(Pw.z - p7.w) * 8.0));
        col = lerp(col, float3(0, 1, 1), p9.x > 0.0 ? saturate(1.0 - abs(Pw.z - p9.y) * 8.0) : 0.0);
        return float4(col, c.a);   // alpha untouched: later draws blend with it
    }
    float3 fc = FogCol(rd);
    float eu = exp(-(cam.z - p1.w) / p1.z);
    if (Sky(d)) {   // the sky: what a level ray gets at the sky ray's length, faded upward; then the layer
        float f = Amount(p1.x * p10.z * (p1.y + (1.0 - p1.y) * eu)) * (1.0 - smoothstep(0.0, p7.y, rd.z));
        float fl = Amount(Layer(cam, cam + rd * p10.z, jit) + Wisps(cam, rd, p10.z));
        float amount = 1.0 - (1.0 - f) * (1.0 - fl);
        fc += glow.SampleLevel(sr, uv, 0).rgb * p13.x * amount;   // bright sky and the sun, scattered in the fog
        return float4(lerp(c.rgb, fc, amount), c.a);
    }
    float3 Pvm = dir * (d * 16777215.0 / p3.w);   // metres
    float3 Pw = World(Pvm);
    // the height fog's optical depth, integrated along the ray in closed form
    float k = (Pw.z - cam.z) / p1.z;
    float g = abs(k) < 1e-4 ? eu : eu * (1.0 - exp(-k)) / k;
    float tau = p1.x * length(Pvm) * (p1.y + (1.0 - p1.y) * g) + Layer(cam, Pw, jit) + Wisps(cam, rd, length(Pvm));
    float amount = Amount(tau);
    c.rgb = lerp(c.rgb, dot(c.rgb, float3(0.299, 0.587, 0.114)).xxx, p13.w * amount);   // far: no colour left
    fc += glow.SampleLevel(sr, uv, 0).rgb * p13.x * amount;
    return float4(lerp(c.rgb, fc, amount), c.a);
}
)";

// Volume fog (RECOMP_FCI_XBR_FOG=3): a 128x72x64 froxel volume. "inject" writes one slice's (L, sigma)
// with temporal accumulation; "integ" integrates the accumulated volume; "volfog" composites it.
// Cbuffer layout (register b1, float4 p[25]):
//   inject:  p[0]=(tx,ty,tanx,tany) p[1..3]=view rows p[4]=(end_m,thick,wpm,zsign) p[5]=(sdir,sstr)
//            p[6]=(scol,tint) p[7]=(dk,dxk,volw,volh) p[8]=(vold,time,near,far)
//            p[9]=(sh_gw,sh_gh,sh_hw,sh_hh) p[10..13]=shadow mtx p[14..17]=last view rows
//            p[18]=(last_tanx,last_tany,last_zsign,have_hist) p[19]=(h0,H,floor,ceiling)
//            p[20]=(layer_s,top,soft,layer_budget) p[21]=(nscale,noise,height_mix,missing_shadow) p[22]=(fcol,vista_tau)
//            p[23]=(frame, jitter xyz) p[24]=(debug view 5 or 6, 0, 0, 0)
//   integ:   p[0]=(k,near,step,0)
//   volfog:  p[0]=(debug,0,0,0) p[4]=(wpm,end,0,0) p[7]=(near,far,vold,0) p[8]=(0,0,0,desat)
//   aoapply: p[0]=(ao mode,0,0,0) p[4]=(wpm,0,0,0) p[7]=(near,far,vold,0)
const char* kVolHlsl = R"(
cbuffer P : register(b1) { float4 p[25]; };
Texture2D<float> t0 : register(t0);    // shadow map (inject) / depth (volfog)
Texture3D<float4> vol3 : register(t1);  // volume (inject: history; integ: current; volfog: integrated)
Texture2D<float4> t2 : register(t2);    // ring (inject) / scene colour (volfog)
Texture2D<float4> t3 : register(t3);    // occlusion (aoapply)
SamplerState smp : register(s0);
struct O { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
// World from view: R rows p[1..3].xyz, translation p[1..3].w
float3 World(float3 Pvm) {
    float3 dv = Pvm - float3(p[1].w, p[2].w, p[3].w);
    return float3(dot(dv, p[1].xyz), dot(dv, p[2].xyz), dot(dv, p[3].xyz));
}
// World to last frame's view, the inverse of World(): Pv' = R'^T * Pw + t'
float3 ToViewLast(float3 Pw) {
    return float3(Pw.x * p[14].x + Pw.y * p[15].x + Pw.z * p[16].x + p[14].w,
                  Pw.x * p[14].y + Pw.y * p[15].y + Pw.z * p[16].y + p[15].w,
                  Pw.x * p[14].z + Pw.y * p[15].z + Pw.z * p[16].z + p[16].w);
}
float H3(float3 q) { return frac(sin(dot(q, float3(127.1, 311.7, 74.7))) * 43758.5453); }
float VN3(float3 x) {
    float3 i = floor(x), f = frac(x);
    f = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(lerp(H3(i), H3(i + float3(1,0,0)), f.x), lerp(H3(i + float3(0,1,0)), H3(i + float3(1,1,0)), f.x), f.y),
                lerp(lerp(H3(i + float3(0,0,1)), H3(i + float3(1,0,1)), f.x), lerp(H3(i + float3(0,1,1)), H3(i + 1.0), f.x), f.y), f.z);
}
float Mist(float3 q) {
    // a slow drift (a quarter of mode 1's): faster mist read as a river against the 90% history
    float3 n = q / float3(p[21].x, p[21].x, p[21].x * 0.4) + p[8].y * float3(0.008, 0.004, 0.001);
    float v = 0.65 * VN3(n) + 0.35 * VN3(n * 2.13 + 5.2);
    return lerp(1.0, 2.0 * saturate(0.5 + (v - 0.5) * 2.5), p[21].y);
}
// the layer's profile integrated over height (as mode 1's G): 1 below top - soft, a linear fade to 0 at top
float GL(float z) {
    float b = p[20].y - p[20].z, a = clamp(z - b, 0.0, p[20].z);
    return min(z, b) + a - a * a / (2.0 * p[20].z);
}
// The game's fog along the view depth d: opacity thick * min(d, end) / end, so optical depth
// -ln(1 - thick * min(d, end) / end); the mean density of the slice d0..d1 (none beyond the end)
float GameSigma(float d0, float d1) {
    float E = max(p[4].x, 1e-3), t = p[4].y;
    float T0 = max(1.0 - t * min(d0, E) / E, 1e-3), T1 = max(1.0 - t * min(d1, E) / E, 1e-3);
    return (log(T0) - log(T1)) / max(d1 - d0, 1e-4);
}
// Integral of the floor's linear fade up to a height, with a continuous result at both ends.
float FloorIntegral(float z, float width) {
    float u = saturate(z / width);
    return min(z, 0) + width * u * (1.0 - 0.5 * u);
}
// The slice's mean density between a and b in closed form, so a thick far slice is not one noisy point
// sample; the layer's noise at q (a jittered point) only modulates it, less where the slice is thick
float Sigma(float3 a, float3 b, float3 q, float len) {
    float h = p[19].x, H = p[19].y, fl = p[19].z;
    // At and below the reference height, the level curve sets the background visibility.
    float za = max(a.z, h), zb = max(b.z, h), dz = zb - za;
    float e = abs(dz) < 1e-3 ? exp(-(za - h) / H) : H * (exp(-(za - h) / H) - exp(-(zb - h) / H)) / dz;
    // The floor tapers below its ceiling, so nearly level rays do not cross a step in the medium.
    float fade = min(20.0, 0.25 * (p[19].w - h));
    float start = p[19].w - fade;
    float z0 = a.z - start, z1 = b.z - start;
    float below = abs(z1 - z0) < 1e-3 ? saturate(1.0 - 0.5 * (z0 + z1) / fade)
                                     : (FloorIntegral(z1, fade) - FloorIntegral(z0, fade)) / (z1 - z0);
    // the game's distance curve at the height h0, thinning above it as before
    float s = GameSigma(p[7].x, p[7].x + p[7].y) * lerp(1.0, fl * below + (1.0 - fl) * e, p[21].z);
    float ls = 0.0;
    if (p[20].x > 0.0 && p[20].w > 0.0) {
        float lz = b.z - a.z;
        float lay = abs(lz) < 1e-3 ? saturate((p[20].y - a.z) / p[20].z) : (GL(b.z) - GL(a.z)) / lz;
        // Shape the available density after applying the budget so noise survives the cap.
        ls = min(p[4].y * p[20].x * lay, max(s, 0) * p[20].w);
        float detail = saturate(p[21].x / (2.0 * len)) * saturate(p[21].y);
        ls *= lerp(1, saturate(0.5 * Mist(q)), detail);
    }
    return s + ls;
}
// Shape suspended mist in world space, fading detail smaller than a froxel.
float SuspendedDensity(float3 q, float depth, float footprint) {
    float height = q.z - p[19].x;
    float envelope = smoothstep(-3.0, 7.0, height) * (1.0 - smoothstep(26.0, 65.0, height));
    float3 drift = p[8].y * float3(0.15, 0.07, 0.02);
    float3 sample_pos = q - drift;
    float broad = VN3(sample_pos / float3(33.0, 33.0, 13.0)) - 0.5;
    float detail = VN3(sample_pos / float3(14.0, 14.0, 6.0) + 7.1) - 0.5;
    float shape = 1.5 * broad * (1.0 - smoothstep(6.0, 16.0, footprint))
                + 0.45 * detail * (1.0 - smoothstep(2.5, 7.0, footprint));
    return 1.0 + shape * envelope * smoothstep(9.0, 32.0, depth);
}
// Difference of the accumulated optical depths gives a continuous, bounded distance layer.
float VistaSigma(float d0, float d1, float rise, float max_tau) {
    float fade = 1.0 - smoothstep(0.10, 0.65, rise);
    float near_tau = smoothstep(45.0, 350.0, d0);
    float far_tau = smoothstep(45.0, 350.0, d1);
    return max_tau * fade * (far_tau - near_tau) / max(d1 - d0, 1e-4);
}
// Broad scattering keeps oblique shafts visible, with a tighter forward lobe around the sun.
float Lobe(float mu) { return 0.40 * pow(saturate(0.5 + 0.5 * mu), 3.0) + 0.60 * pow(saturate(mu), 16.0); }
// the fog's colour along a world ray: the game's fog colour tinted by the sky's horizon per azimuth
float3 FogCol(float3 rd) {
    if (p[6].w <= 0) return p[22].xyz;
    float x = (atan2(rd.y, rd.x) / 6.2831853 + 0.5) * 64.0 - 0.5;
    int i0 = (int)floor(x);
    float fx = x - i0;
    float4 dc = 0, mc = 0;
    [unroll] for (int k = -7; k <= 8; k++) {
        float4 r = t2.Load(int3((i0 + k + 128) % 64, 0, 0));
        dc += float4(r.rgb * r.a, r.a) * max(0.0, 8.0 - abs(k - fx)) * 0.25;
    }
    [unroll] for (int j = 0; j < 16; j++) {
        float4 r = t2.Load(int3(j * 4, 0, 0));
        mc += float4(r.rgb * r.a, r.a);
    }
    float3 ratio = clamp((dc.rgb / max(dc.a, 1e-3)) / max(mc.rgb / max(mc.a, 1e-3), 0.02), 0.7, 1.4);
    float3 tint = lerp(1.0, ratio, saturate(dc.a / 4.0) * saturate(mc.a / 2.0));
    float3 col = p[22].xyz * lerp(1.0, tint, p[6].w * (1.0 - smoothstep(0.25, 0.7, abs(rd.z))));
    return col;   // the sun's lobe is added per froxel, shadowed
}
// Compare before filtering so a moving froxel changes the weight continuously across texel edges.
float Shad(float2 tc_xy, float tc_z, bool shaft_map = false) {
    float2 suv = tc_xy / p[9].xy - 0.5 / p[9].zw;
    if (any(suv < 0) || any(suv > 1)) return 1.0;
    float sz = clamp(tc_z, 0.0, 65535.0) / 65535.0;
    float2 tap = suv * p[9].zw - 0.5;
    int2 base = (int2)floor(tap);
    int2 last = (int2)p[9].zw - 1;
    float2 f = frac(tap);
    float sum = 0;
    [unroll] for (int y = 0; y < 2; y++) {
        [unroll] for (int x = 0; x < 2; x++) {
            int2 texel = clamp(base + int2(x, y), 0, last);
            float2 weight = lerp(1.0 - f, f, float2(x, y));
            float depth = shaft_map ? t3.Load(int3(texel, 0)).r : t0.Load(int3(texel, 0)).r;
            sum += weight.x * weight.y * (depth <= sz ? 1.0 : 0.0);
        }
    }
    return sum;
}
float4 inject(O i) : SV_Target {
    // one sub-froxel offset for all froxels per frame (Halton 2, 3, 5 over 16 frames), so the history
    // averages the froxel's whole cell; the centre while there is no history to average into
    float3 jit = p[23].yzw;
    float2 uv = (floor(i.uv * p[7].zw) + jit.xy) / p[7].zw;
    float d = p[7].x + jit.z * p[7].y;
    float2 ndc = uv * float2(2, -2) + float2(-1, 1);
    float3 dir = float3(ndc * p[0].zw, p[4].w);   // dir.z = zsign: view forward
    float3 Pw = World(dir * d);
    float3 cam = World(float3(0,0,0));
    float3 rd = normalize(Pw - cam);
    float footprint = p[7].y * length(dir);
    float sig = Sigma(World(dir * p[7].x), World(dir * (p[7].x + p[7].y)), Pw, footprint);
    bool suspended = p[23].x == 1.0;
    bool aerial = p[23].x == 2.0;
    if (suspended)
        sig *= SuspendedDensity(Pw, d, footprint);
    if (p[22].w > 0.0) {
        float vista = VistaSigma(p[7].x, p[7].x + p[7].y, aerial ? rd.z * 0.55 : rd.z, p[22].w);
        if (aerial) {
            float height = Pw.z - p[19].x;
            vista *= smoothstep(-2.0, 6.0, height) * (1.0 - smoothstep(90.0, 210.0, height));
        }
        sig += vista;
    }
    float3 ambient = FogCol(rd);
    float mu = dot(rd, p[5].xyz);
    float4 s4 = float4(dot(p[10].xyz, Pw) + p[10].w, dot(p[11].xyz, Pw) + p[11].w,
                       dot(p[12].xyz, Pw) + p[12].w, dot(p[13].xyz, Pw) + p[13].w);
    // the map covers only the player's surroundings: fade its shadow out over the outer tenth
    float2 sx = s4.xy / max(p[9].xy, 1.0);
    float edge = saturate(min(min(sx.x, 1.0 - sx.x), min(sx.y, 1.0 - sx.y)) * 10.0);
    float coverage = s4.w > 0 ? edge : 0.0;
    if (p[24].x == 5.0)
        return float4(0, 0, 0, coverage);
    float outside = suspended || aerial ? 0.0 : 0.40;
    float sun = coverage > 0 ? lerp(outside, Shad(s4.xy, s4.z), coverage) : outside;
    float phase = Lobe(mu);
    if (suspended || aerial)
        phase = 0.25 * (0.5 + 0.5 * mu) + 0.75 * phase;
    float3 direct = p[6].xyz * p[5].w * sun * phase;
    float3 light = (p[24].x == 6.0 ? 0.0.xxx : ambient) + direct;
    float4 cur = float4(sig * light, sig);
    // temporal: reproject through last frame's view (world -> last view space -> NDC -> uv, depth)
    float3 lPv = ToViewLast(Pw);
    float2 lndc = lPv.xy / (lPv.z * p[18].z * float2(p[18].x, p[18].y));
    float2 luv = lndc * float2(0.5, -0.5) + 0.5;
    float ld = lPv.z * p[18].z;   // view depth in metres
    float lkf = p[8].x * log(max(ld, p[8].z) / p[8].z) / log(p[8].w / p[8].z);
    bool ok = p[18].w > 0.5 && ld >= p[8].z && ld <= p[8].w
              && luv.x >= 0 && luv.x <= 1 && luv.y >= 0 && luv.y <= 1;
    if (!ok) return cur;
    float4 hist = vol3.SampleLevel(smp, float3(luv, lkf / p[8].x), 0);
    if (hist.a <= 1e-6 || sig <= 1e-6 || any(!isfinite(hist))) return cur;
    // Filter the medium and its lighting separately so moving shadows leave less history.
    float density_delta = abs(hist.a - sig) / max(hist.a, sig);
    float density_weight = 0.90 * (1 - smoothstep(0.15, 0.60, density_delta));
    float filtered_sigma = lerp(sig, hist.a, density_weight);
    float3 past_light = hist.rgb / hist.a;
    float3 delta = abs(light - past_light);
    float light_delta = max(delta.x, max(delta.y, delta.z));
    float light_weight = 0.80 * (1 - smoothstep(0.025, 0.15, light_delta));
    // Let the previous shafts decay if a shadow source disappears between adjacent views.
    if (p[21].w > 0.5) light_weight = max(light_weight, 0.65);
    return float4(filtered_sigma * lerp(light, past_light, light_weight), filtered_sigma);
}
// Both integration paths use the same filter and carry full-precision S and T between slices.
void FogStep(float2 uv, float2 o, float w, float dx, inout float3 S, inout float T) {
    float4 v = 0.25 * (vol3.SampleLevel(smp, float3(uv + o, w), 0) + vol3.SampleLevel(smp, float3(uv - o, w), 0)
                       + vol3.SampleLevel(smp, float3(uv + float2(o.x, -o.y), w), 0)
                       + vol3.SampleLevel(smp, float3(uv + float2(-o.x, o.y), w), 0));
    if (any(!isfinite(v))) v = 0;
    float sig = v.a;
    float t = exp(-sig * dx);
    S += (sig > 1e-8 ? v.rgb / sig * (1.0 - t) : v.rgb * dx) * T;
    T *= t;
}
float4 FogResult(float3 S, float T, float cap) {
    // Cap only what is written, so the integration retains the original optical depth.
    if (cap > 0.0 && 1.0 - T > cap) {
        S *= cap / (1.0 - T);
        T = 1.0 - cap;
    }
    return float4(S, T);
}
float4 integ(O i) : SV_Target {
    float3 S = 0;
    float T = 1.0;
    [loop] for (int j = 0; j <= (int)p[0].x; j++) {
        float dx = p[0].y * pow(p[0].z, (float)j) * (p[0].z - 1.0);
        FogStep(i.uv, 0.5 / float2(128, 72), (j + 0.5) / 64.0, dx, S, T);
    }
    return FogResult(S, T, p[0].w);
}
cbuffer I : register(b2) { float4 iparams; };
RWTexture3D<float4> integrated : register(u0);
[numthreads(8, 8, 1)]
void integrate_columns(uint3 id : SV_DispatchThreadID) {
    uint width, height, slices;
    integrated.GetDimensions(width, height, slices);
    if (id.x >= width || id.y >= height) return;
    float2 uv = (float2(id.xy) + 0.5) / float2(width, height);
    float2 o = 0.5 / float2(width, height);
    float3 S = 0;
    float T = 1.0;
    [loop] for (uint j = 0; j < slices; j++) {
        float dx = iparams.y * pow(iparams.z, (float)j) * (iparams.z - 1.0);
        FogStep(uv, o, (j + 0.5) / slices, dx, S, T);
        integrated[uint3(id.xy, j)] = FogResult(S, T, iparams.w);
    }
}
// the slice position of a view depth in metres
float VolK(float dm) { return p[7].z * log(max(dm, p[7].x) / p[7].x) / log(p[7].y / p[7].x); }
// the AO after in-shader fog: occlude the surface's share only, out = S + (c - S) * ao, so the fog's own
// light is not darkened and fogged creases do not show as dark seams
float4 aoapply(O i) : SV_Target {
    float2 uv = i.uv;
    float4 c = t2.SampleLevel(smp, uv, 0);
    float a = t3.SampleLevel(smp, uv, 0).r;
    if (p[0].x > 1.5 && p[0].x < 2.5) return float4(a, a, a, c.a);
    if (p[0].x > 2.5 && uv.x < 0.5) return c;
    float d = t0.SampleLevel(smp, uv, 0).r;
    if (d <= 0.0 || d >= 0.9999) return c;
    float w = (VolK(d * 16777215.0 / p[4].x) - 0.5) / p[7].z;
    float3 S = vol3.SampleLevel(smp, float3(uv, saturate(w)), 0).rgb;
    return float4(S + max(c.rgb - S, 0.0) * a, c.a);
}
float4 volfog(O i) : SV_Target {
    float2 uv = i.uv;
    float d = t0.SampleLevel(smp, uv, 0).r;
    float4 c = t2.SampleLevel(smp, uv, 0);
    bool sky = d <= 0.0 || d >= 0.9999;
    int debug = (int)p[0].x;
    if (!debug && sky) return c;
    float metres = d * 16777215.0 / p[4].x;
    float slice = VolK(metres);
    if (debug == 1)
        return float4((sky ? 1.0 : saturate(metres / max(p[4].y, 1e-3))).xxx, c.a);
    if (debug == 4 || debug == 5) {
        float sample_alpha = vol3.SampleLevel(smp, float3(uv, sky ? 1.0 : saturate(slice / p[7].z)), 0).a;
        float value = debug == 5 ? saturate(sample_alpha) : 1 - exp(-max(0, sample_alpha) * 20);
        return float4(value.xxx, c.a);
    }
    // Diagnostics sample the far end for clear-depth pixels.
    float w = sky ? 1.0 : saturate((slice - 0.5) / p[7].z);
    float4 v = vol3.SampleLevel(smp, float3(uv, w), 0);
    if (debug == 2) return float4(v.aaa, c.a);
    if (debug == 3 || debug == 6) return float4(saturate(v.rgb), c.a);
    float3 cs = lerp(c.rgb, dot(c.rgb, float3(0.299, 0.587, 0.114)).xxx, p[8].w * (1.0 - v.a));
    return float4(cs * v.a + v.rgb, c.a);
}
Texture2D<uint> shaft_wide_map : register(t2);
RWTexture2D<uint> shaft_map_out : register(u1);

bool ShaftSky(float depth) { return depth <= 0 || depth >= 0.9999; }
int2 ShaftPixel(int2 sample_index) {
    return min(int2((float2(sample_index) + 0.5) * p[0].xy / p[8].xy), int2(p[0].xy) - 1);
}

float3 ShaftRay(int2 pixel) {
    float2 ndc = ((float2(pixel) + 0.5) / p[0].xy) * float2(2, -2) + float2(-1, 1);
    return float3(ndc * p[0].zw, p[4].w);
}

float3 ShaftShadowPoint(float3 world) {
    float4 q = float4(world, 1);
    return float3(dot(q, p[10]), dot(q, p[11]), dot(q, p[12]));
}
float2 ShaftWideUV(float2 native) { return (native - p[14].xy) / p[14].zw + 0.5; }

[numthreads(8, 8, 1)]
void shaft_map_clear(uint3 id : SV_DispatchThreadID) {
    if (all(id.xy < (uint)p[15].x))
        shaft_map_out[id.xy] = 0;
}

[numthreads(8, 8, 1)]
void shaft_map_scatter(uint3 id : SV_DispatchThreadID) {
    int2 pixel = int2(id.xy * 2 + 1);
    if (any(id.xy * 2 >= (uint2)p[0].xy))
        return;
    pixel = min(pixel, int2(p[0].xy) - 1);
    float depth = t0.Load(int3(pixel, 0));
    if (ShaftSky(depth))
        return;
    float view_m = depth * (16777215.0 / p[4].z);
    if (view_m < 4.0 || view_m > 180.0)
        return;
    float3 shadow = ShaftShadowPoint(World(ShaftRay(pixel) * view_m));
    float2 uv = ShaftWideUV(shadow.xy);
    if (any(uv < 0) || any(uv >= 1) || shadow.z < 0 || shadow.z > 65535)
        return;
    uint2 texel = (uint2)(uv * p[15].x);
    InterlockedMax(shaft_map_out[texel], 1 + (uint)round(shadow.z));
}

float2 ShaftWideVisibility(float2 uv, float z) {
    float2 tap = uv * p[15].x - 0.5;
    int2 origin = (int2)floor(tap);
    int last = (int)p[15].x - 1;
    float2 f = frac(tap);
    float lit = 0.0, support = 0.0;
    [unroll] for (int y = 0; y < 2; ++y) {
        [unroll] for (int x = 0; x < 2; ++x) {
            int2 texel = clamp(origin + int2(x, y), 0, last);
            float2 weight = lerp(1.0 - f, f, float2(x, y));
            uint blocker = shaft_wide_map.Load(int3(texel, 0));
            float w = weight.x * weight.y;
            support += blocker > 0 ? w : 0.0;
            lit += blocker > 0 && float(blocker) <= z + 1 + p[15].y ? w : 0.0;
        }
    }
    // An empty texel may have missed a caster. Keep its light weaker than a supported sample.
    return float2(lerp(0.27, lit / max(support, 1e-4), smoothstep(0.0, 0.68, support)), support);
}

float ShaftPhase(float mu) {
    const float anisotropy = 0.68;
    float angular = 1 + anisotropy * anisotropy - 2 * anisotropy * mu;
    return 0.10 + 0.32 * (1 - anisotropy * anisotropy) * pow(angular, -1.5);
}

float4 shaft_march(O i) : SV_Target {
    int2 pixel = ShaftPixel(int2(i.pos.xy));
    float depth = t0.Load(int3(pixel, 0));
    float3 dir = ShaftRay(pixel);
    float view_scale = length(dir);
    dir /= view_scale;
    const float reach = 180.0;
    float end_m = ShaftSky(depth) ? reach : min(reach, depth * (16777215.0 / p[4].z) * view_scale);
    const float start_m = 3.0;
    if (end_m <= start_m || p[9].x <= 0)
        return 0;

    float3 camera = World(0.0.xxx);
    float3 ray = World(dir) - camera;
    float phase = ShaftPhase(clamp(dot(ray, p[5].xyz), -1.0, 1.0));
    float trans = 1.0, covered = 0.0;
    float2 scattered = 0.0;
    float supported = 0.0, near_covered = 0.0;
    bool capture_maps = p[7].y > 0.5;
    const int steps = 24;
    [loop] for (int j = 0; j < steps; ++j) {
        float a = float(j) / steps, b = float(j + 1) / steps;
        float ds = (b * b - a * a) * (end_m - start_m);
        float3 sample_pos = camera + ray * (start_m + (0.5 * (a * a + b * b)) * (end_m - start_m));
        float height = sample_pos.z - p[6].w;
        float density = 0.0031 * exp(-max(height, 0.0) / 84.0);
        float step_trans = exp(-density * ds);
        float3 shadow = ShaftShadowPoint(sample_pos);
        if (shadow.z >= 0 && shadow.z <= 65535) {
            float2 native_uv = shadow.xy / p[9].xy;
            float2 edge = min(native_uv, 1.0 - native_uv);
            // Use a wider interior transition when a second map can carry the light.
            float near_weight = smoothstep(0, p[15].x > 0 ? 0.29 : 0.08, min(edge.x, edge.y));
            float wide_weight = 0.0;
            float2 wide = 0.0;
            if (p[15].x > 0 && near_weight < 1.0) {
                float2 uv = ShaftWideUV(shadow.xy);
                float2 margin = min(uv, 1.0 - uv);
                wide_weight = (1.0 - near_weight) * smoothstep(0, 0.11, min(margin.x, margin.y));
                if (wide_weight > 0)
                    wide = ShaftWideVisibility(uv, shadow.z);
            }
            float narrow = near_weight > 0 ? near_weight * Shad(shadow.xy, shadow.z, true) : 0;
            scattered += trans * (1 - step_trans) * float2(narrow, wide_weight * wide.x);
            covered += ds * (near_weight + wide_weight);
            if (capture_maps) {
                supported += ds * wide_weight * wide.y;
                near_covered += ds * near_weight;
            }
        }
        trans *= step_trans;
    }
    float3 tint = phase * p[5].w * p[6].xyz;
    if (capture_maps)
        return float4(scattered * tint.r, float2(supported, near_covered) / (end_m - start_m));
    return float4((scattered.x + scattered.y) * tint, covered / (end_m - start_m));
}

float4 shaft_apply(O i) : SV_Target {
    int2 pixel = int2(i.pos.xy);
    float4 scene = t2.Load(int3(pixel, 0));
    float depth = t0.Load(int3(pixel, 0));
    bool sky = ShaftSky(depth);
    float2 coord = (float2(pixel) + 0.5) * p[8].xy / p[0].xy - 0.5;
    int2 base = (int2)floor(coord);
    float2 f = frac(coord);
    int2 last = int2(p[8].xy) - 1;
    float4 sum = 0;
    float total = 0;
    [unroll] for (int y = 0; y < 2; ++y) {
        [unroll] for (int x = 0; x < 2; ++x) {
            int2 sample_index = clamp(base + int2(x, y), 0, last);
            float other = t0.Load(int3(ShaftPixel(sample_index), 0));
            if (sky != ShaftSky(other)) continue;
            float depth_limit = max(0.02 * depth, 2.0 * p[4].z / 16777215.0);
            float same_surface = sky ? 1.0 : 1.0 - smoothstep(depth_limit, 2.0 * depth_limit, abs(other - depth));
            float2 weight = lerp(1.0 - f, f, float2(x, y));
            float w = same_surface * weight.x * weight.y;
            sum += w * t3.Load(int3(sample_index, 0));
            total += w;
        }
    }
    float4 shafts = total > 1e-4 ? sum / total : 0;
    if (p[7].x == 1) return float4(saturate(shafts.rgb * 3.0), scene.a);
    if (p[7].x == 2) return float4(saturate(shafts.aaa), scene.a);

    // Add direct scattering to the native sky and lit surfaces without reducing their contrast.
    return float4(scene.rgb + max(1.0 - scene.rgb, 0.0) * (1 - exp(-shafts.rgb)), scene.a);
}
)";

// World-space swell for normal and crest shading until a stable bed depth is available.
const char* kWaterSwellHlsl = R"(
float RampSlope(float a, float b, float x) {
    float t = saturate((x - a) / (b - a));
    return 6 * t * (1 - t) / (b - a);
}
float4 WaterSwell(float2 xy, float2 center, float time, float scale) {
    const float4 trains[2] = { float4(0.96, 0.28, 31.0, 0.050), float4(0.62, 0.78, 17.0, 0.040) };
    float2 delta = xy - center;
    float r = length(delta);
    float2 radial = delta / max(r, 1e-3);
    float near_fade = smoothstep(3, 10, r), near_slope = RampSlope(3, 10, r);
    float h = 0, bound = 0;
    float2 slope = 0;
    [unroll] for (int w = 0; w < 2; w++) {
        float4 tr = trains[w];
        float k = 6.2832 / tr.z;
        float phase = dot(tr.xy, xy) * k - sqrt(9.81 * k) * time;
        float amplitude = tr.w / k;
        float far_fade = 1 - smoothstep(1.5 * tr.z, 3 * tr.z, r);
        float envelope = near_fade * far_fade;
        float envelope_slope = near_slope * far_fade - near_fade * RampSlope(1.5 * tr.z, 3 * tr.z, r);
        float raw_height = amplitude * sin(phase);
        h += raw_height * envelope;
        bound += amplitude;
        slope += tr.xy * tr.w * cos(phase) * envelope + radial * raw_height * envelope_slope;
    }
    float crest = smoothstep(0.35, 0.85, h / bound) * saturate(2 * scale);
    return float4(h * scale, slope * scale, crest);
}
)";

// Shadows: RECOMP_FCI_XBR_SHADOW_FILTER=1 takes a 4 x 4 grid of the console's four-texel compares for softer
// edges; ext.x carries the setting, so it changes without new shaders.
struct FciShaderHooks final : gpu::ShaderHooks {
    std::string Output() const override
    {
        return "outc.rgb = saturate(outc.rgb);\n"
               "if (ext.z < -0.5) outc.rgb *= -ext.z - 1.0;\n";
    }

    std::string Shadow() const override
    {
        return R"(float4 shadow(Texture2D<float> t, SamplerComparisonState s, float2 uv, float z, int fmt, float2 px, float2 size) {
    float mx = fmt == 2 ? 65535.0 : 16777215.0;
    float r = clamp(z, 0, mx) / mx;
    if (ext.x < 0.5) return t.SampleCmpLevelZero(s, uv, r).xxxx;
    float2 st = 1.0 / size;
    float sum = 0;
    [unroll] for (int y = 0; y < 4; y++)
        [unroll] for (int x = 0; x < 4; x++) sum += t.SampleCmpLevelZero(s, uv + (float2(x, y) - 1.5) * st, r);
    return (sum / 16).xxxx;
}
)";
    }

    // ext: the extension's per-draw values (FciExtension::Constants); sun and suncol: the sun the lit
    // draws used this frame (c186, c189 there; the water's own programs use those registers otherwise)
    std::string Constants() const override
    { return "    float4 ext;\n    float4 sun;\n    float4 suncol;\n    float4 wave;\n"; }

    std::string SharedFunctions() const override { return kWaterSwellHlsl; }

    // The water (RECOMP_FCI_XBR_WATER): the game offsets its reflection (stage 1, a
    // target) by one tiled wave map (stage 0). 1 (enhanced) adds a second wave layer, calmer far reflections, a
    // Fresnel darkening and the sun's glint and sheen; 2 (modern) also sees through the surface (Combined). The
    // view comes from the game's constants: c167-c170 (view-projection), c100-c103 (reflection), c104 (wave scale).
    std::string Fetched(const gpu::TexInfo& t, int i, uint32_t mode) const override
    {
        if (i != 1 || mode != 6 || !(t.flags & kTexWater))   // 6: PS_TEXTUREMODES_BUMPENVMAP
            return {};
        std::string s = Consts(t.flags & kTexWaterPredator);
        s += (t.flags & kTexWaterModern) && !(t.flags & kTexWaterPredator)
                     ? "    const bool fw_coherent = true;\n"
                     : "    const bool fw_coherent = false;\n";
        s += R"(    float2 fw_u0 = tc0.xy / tc0.w;
    float inland = fw_coherent ? wave.w : 0;
    float3 water_body = lerp(fw_deep, float3(26, 29, 24) / 255, inland);
    float3 fw_e, fw_m;   // the camera and its mirror image: where a projection's x, y and w rows all vanish
    { float4 a = c[167], b = c[168], w = c[170]; float3 bw = cross(b.xyz, w.xyz), wa = cross(w.xyz, a.xyz), ab = cross(a.xyz, b.xyz);
      fw_e = -(bw * a.w + wa * b.w + ab * w.w) / dot(a.xyz, bw); }
    { float4 a = c[100], b = c[101], w = c[103]; float3 bw = cross(b.xyz, w.xyz), wa = cross(w.xyz, a.xyz), ab = cross(a.xyz, b.xyz);
      fw_m = -(bw * a.w + wa * b.w + ab * w.w) / dot(a.xyz, bw); }
    float2 fw_sc = c[104].xy;
    float3 fw_p = float3(fw_u0 / fw_sc, 0.5 * (fw_e.z + fw_m.z));   // the water lies halfway between the camera and its mirror
    float3 fw_V = normalize(fw_e - fw_p);
    bool fw_ok = all(isfinite(fw_V)) && all(isfinite(fw_p)) && min(abs(fw_sc.x), abs(fw_sc.y)) > 1e-9;
    // the swell and ripples shrink over shallow water, by the bed's depth under the surface as Combined sees it
    float fw_dd = 1000;   // no scene behind (enhanced): deep water, the full swell
    if (suncol.w > 0.5 && wbuf.x > 0) {   // the scene behind is bound (FciExtension::Behind)
        uint fw_W, fw_H;
        scened.GetDimensions(fw_W, fw_H);
        int2 fw_px = int2(i.pos.xy);
        float wb = scened.Load(int3(min(fw_px, int2(max(fw_W, 1u) - 1, max(fw_H, 1u) - 1)), 0)) / wbuf.x;
        float3 Pb = fw_e + (fw_p - fw_e) * (wb / i.wdep);
        float dd = max(fw_p.z - Pb.z, 0);
        if (isfinite(dd)) fw_dd = dd;
    }
    float2 fw_d = duv1 + fw_detail * sbump(tex0, smp0, float2(dot(fw_u0, float2(0.8, -0.6)), dot(fw_u0, float2(0.6, 0.8))) * 0.43 + 0.37);
    // the generated ocean (modern): two tiles of a looping Tessendorf field, the clock's slice and its
    // neighbour, blended; the slopes and the Jacobian. A fixed cost on every water pixel (the samples are
    // outside any data-dependent branch); the gate wave.y selects them (1 when the ocean is bound, 0
    // otherwise, including enhanced water, where t9 is null and the samples return 0)
    float2 o_xy = all(isfinite(fw_p.xy)) ? fw_p.xy : 0;
    float o_frac = frac(wave.x / fw_ocean_period);
    float o_i = o_frac * fw_ocean_frames, o_f = o_i - floor(o_i);
    float o_s0 = floor(o_i) % fw_ocean_frames;
    float o_s1 = (o_s0 + 1) % fw_ocean_frames;
    float2 o_uv1 = o_xy / fw_ocean_patch;
    float o_c = 0.6, o_s = 0.8;   // the second tile's fixed rotation (0.6, 0.8)
    float2 o_uv2 = float2(o_c * o_xy.x - o_s * o_xy.y, o_s * o_xy.x + o_c * o_xy.y) * (1.0 / (fw_ocean_patch * 0.37)) + 0.5;
    float4 s1 = float4(0, 0, 0, 1), s2 = float4(0, 0, 0, 1);
    if (fw_waves > 0) {
        s1 = lerp(xocean.Sample(xsmp, float3(o_uv1, o_s0)), xocean.Sample(xsmp, float3(o_uv1, o_s1)), o_f);
        s2 = lerp(xocean.Sample(xsmp, float3(o_uv2, (o_s0 + 0.5 * fw_ocean_frames) % fw_ocean_frames)),
                  xocean.Sample(xsmp, float3(o_uv2, (o_s0 + 0.5 * fw_ocean_frames + 1) % fw_ocean_frames)), o_f);
    }
    float2 S = s1.xy + 0.5 * s2.xy;
    // The spectrum varies the foam on the mesh swell's crests, with a fallback while it loads.
    float fft_foam = wave.y > 0.5 ? saturate(max(s1.w, 0.5 * s2.w)) : 0;
    float4 swell = 0;
    if (fw_coherent && fw_ok && wave.z > 0)
        swell = WaterSwell(o_xy, float2(c[171].w, c[172].w), wave.x, wave.z * lerp(1, 0.25, inland));
    float fw_crest = fw_coherent ? swell.w * lerp(0.60, 1.0, fft_foam) : fft_foam;
    // swell: the ocean's slopes when it is bound (the gate), else four wave trains of 7 to 31 m (deep water:
    // speed sqrt(g L / 2 pi)); each fades as its crests shrink below a few pixels, so the far sea does not
    // shimmer; added to the wave map's offset
    if (fw_waves > 0) {   // uniform: the derivatives below need every pixel of the quad
        float2 xy = all(isfinite(fw_p.xy)) ? fw_p.xy : 0;
        // ripples: the wave map again, drifting with the wind at its own scale
        float2 rp = sbump(tex0, smp0, fw_u0 * 2.7 + wave.x * float2(0.031, 0.017));
        // damping by the bed's depth (FciShaderHooks::Fetched, the scene-behind branch); the samples above
        // take derivatives and stay out of it, so it scales the results
        float2 dd = float2(smoothstep(0.3, 4.0, fw_dd), lerp(0.4, 1, smoothstep(0, 0.6, fw_dd)));
        if (fw_coherent) {
            float2 detail_slope = wave.y > 0.5 ? 0.35 * fw_waves * fw_ocean_gain * S : 0;
            if (abs(fw_tilt) > 1e-4)
                fw_d += (swell.yz + detail_slope) * dd.x * sign(fw_sc) / fw_tilt;
        } else if (wave.y > 0.5) {
            fw_d += fw_waves * fw_ocean_gain * S * dd.x * sign(fw_sc) / fw_tilt;
        } else {   // the procedural swell trains
            const float4 tr[4] = { float4(0.96, 0.28, 31.0, 0.050), float4(0.62, 0.78, 17.0, 0.040),
                                   float4(-0.33, 0.94, 11.0, 0.032), float4(0.88, -0.47, 7.0, 0.024) };
            float2 sl = 0;
            [unroll] for (int w = 0; w < 4; w++) {
                float kk = 6.2832 / tr[w].z, om = sqrt(9.81 * kk);
                float ph = dot(tr[w].xy, xy) * kk - om * wave.x;
                float fade = saturate(1.5 - 4 * length(float2(ddx(ph), ddy(ph))) / 6.2832);
                sl += tr[w].xy * (tr[w].w * kk * tr[w].z / 6.2832) * cos(ph) * fade;
            }
            // swells come in groups: the wave map at a ninth of its scale varies their height over 100 m or so
            float2 gp = sbump(tex0, smp0, fw_u0 * 0.11 + wave.x * float2(0.0021, -0.0013));
            float grp = 0.35 + 1.3 * saturate(0.5 + 1.5 * gp.x);
            fw_d += fw_waves * (sl * 2.0 * grp * dd.x * sign(fw_sc));
        }
        fw_d += fw_waves * 0.35 * rp * dd.y;
    }
    fw_d *= lerp(1, 0.55, inland);
    bool fw_above = fw_e.z > fw_p.z;
    // the console moves the reflection by the same amount at every distance, which scrambles far shores:
    // full ripples within the given distance, less beyond it
    float fw_k = fw_calm > 0 ? clamp(fw_calm / max(length(fw_e - fw_p), 0.01), fw_calm_min, 1) : 1;
    if (!isfinite(fw_k)) fw_k = 1;
    { float2 dk = fw_d * fw_k;
      t1 = tex1.Sample(smp1, tc1.xy + float2(dot(bumpmat[1].xz, dk), dot(bumpmat[1].yw, dk)) + texsize[1].zw); }
    float reflected_luma = dot(t1.rgb, float3(0.299, 0.587, 0.114));
    t1.rgb = lerp(t1.rgb, reflected_luma * float3(0.86, 0.93, 0.85), inland * 0.70);
    float3 fw_N = normalize(float3(-fw_d * sign(fw_sc) * fw_tilt, 1));
    float fw_F = fw_ok ? 0.02 + 0.98 * pow(1 - saturate(abs(dot(fw_N, fw_V))), 5) : 1;   // Schlick: water reflects 2 % head on
    if (fw_ok && fw_above && fw_body > 0)   // what is not reflected comes from the water's own colour
        t1.rgb = lerp(t1.rgb, water_body, fw_body * (1 - fw_F));
    float fw_g = 0;
    if (fw_ok && fw_above && sun.w > 0.5) {   // above the water, a sun
        float nh = saturate(dot(fw_N, normalize(sun.xyz + fw_V)));
        fw_g = (pow(nh, 800) * 8 + pow(nh, 120) * 0.3 + pow(nh, 24) * fw_sheen * fw_F) * smoothstep(0, 0.1, sun.z);
        t1.rgb += fw_glint * fw_g * suncol.rgb * lerp(1, 0.25, inland);
    }
)";
        if (t.flags & kTexWaterDebug)
            s += "    if (fw_ok) t1.rgb = float3(frac(fw_p.xy), saturate(fw_V.z)) + fw_g;\n";
        return s;
    }

    // Modern water: the scene behind the surface (scenec, scened: a copy made before the first water draw) seen
    // through it, bent by the waves and coloured by the water's depth, caustics on the bed, foam at the shore
    // line, and Snell's window from below. outc is the game's surface, fogged; the copy is fogged as drawn.
    std::string Combined(const gpu::PixelKey& k) const override
    {
        const gpu::TexInfo& t = k.tex[1];
        if (!k.programmable || ((k.tex_modes >> 5) & 0x1F) != 6 || !(t.flags & kTexWater)
            || !(t.flags & kTexWaterModern))
            return {};
        if (t.flags & kTexWaterPredator)
            return Predator();
        // the wave map samples take derivatives, so they stay out of the branch
        return R"(    uint fw_W, fw_H;
    scened.GetDimensions(fw_W, fw_H);
    int2 px = int2(i.pos.xy), hi = int2(max(fw_W, 1u) - 1, max(fw_H, 1u) - 1);
    float wp = i.wdep, L = length(fw_p - fw_e);
    float depth = scened.Load(int3(min(px, hi), 0));
    float wb = depth / max(wbuf.x, 1e-30);   // the depth target holds w times wbuf.x
    float3 Pb = fw_e + (fw_p - fw_e) * (wb / wp);   // what lies behind the surface on this ray
    float2 cu = Pb.xy * fw_sc * 1.7;
    if (!all(isfinite(cu))) cu = 0;
    float2 n1 = sbump(tex0, smp0, cu), n2 = sbump(tex0, smp0, float2(dot(cu, float2(0.8, -0.6)), dot(cu, float2(0.6, 0.8))) * 1.31 + 0.21);
    float fn = sbump(tex0, smp0, fw_u0 * 2.3 + 0.11).x;
    if (suncol.w > 0.5 && fw_ok && wbuf.x > 0) {   // the scene behind is bound (FciExtension::Behind)
        float tb = max(wb / wp - 1, 0) * L;             // metres of water the ray crosses
        float dv = fw_dd;                               // the bed's depth under the surface (FciShaderHooks::Fetched)
        float clarity = lerp(fw_clarity, min(fw_clarity, 5), inland);
        float3 absorb = lerp(float3(3.5, 1.15, 1.0), float3(1.4, 1.0, 1.3), inland) / clarity;
        float3 fogd = lerp(fogin.rgb, water_body, fogin.a);
        bool surface_fog = ext.z > 0.5 && ext.z < 1.5;
        // The water has its own depth even where the copied background contains sky.
        float4 f = surface_fog ? FogVolumeAt(i.pos.xy, wp * wbuf.x) : float4(0, 0, 0, 1);
        fog_composited = surface_fog;
        if (surface_fog)
            fogd = FogSurface(fogd, f);
        float3 col;
        if (fw_above) {
            // the bed seen through the waves, shifted more where the water is deeper and less far away
            float2 off = fw_N.xy * fw_refract * fw_H * saturate(tb * 0.5) / max(1, L * 0.1);
            int2 q = clamp(px + int2(off), int2(0, 0), hi);
            float qdepth = scened.Load(int3(q, 0));
            if (qdepth / wbuf.x < wp) { q = px; qdepth = depth; }
            float3 bg = scenec.Load(int3(q, 0)).rgb;
            float lit = sun.w > 0.5 ? smoothstep(0, 0.2, sun.z) : 0.5;
            float cs = pow(saturate(1 - length(n1 - n2) * 2.5), 6);   // the waves focus the light on the bed
            float caustics = fw_caustics * lit * cs * smoothstep(0, 0.4, dv) * exp(-dv * 0.25)
                            * lerp(1, 0.25, inland);
            if (surface_fog) {
                if (!FogSkyDepth(qdepth)) {
                    float4 bed = FogVolumeAt(float2(q) + 0.5, qdepth);
                    bg += caustics * max(bg - bed.rgb, 0);
                }
            } else {
                bg *= 1 + caustics;
            }
            float3 inw = lerp(fogd, bg, exp(-tb * absorb));
            float edge = saturate(tb / 0.3);   // the surface fades in from the shore line
            float3 reflected = surface_fog ? FogSurface(outc.rgb, f) : outc.rgb;
            col = lerp(inw, reflected, lerp(fw_fresnel_min, 1, fw_F) * edge);
            float band = 1 - smoothstep(0, fw_foam_width, dv);   // a thin lace where the bed meets the surface
            float fo = fw_foam * band * band * smoothstep(-0.1, 0.25, fn) * edge;
            // Break up the wash along the bank and let visible crests strengthen it.
            float wash = (1 - smoothstep(0.06, 0.60, dv)) * smoothstep(-0.02, 0.30, fn);
            fo += fw_foam * fw_waves * wash * lerp(0.18, 0.80, swell.w) * edge;
            // Keep crest foam off the damped swell in shallow water.
            fo += fw_foam * fw_ocean_foam * fw_crest * smoothstep(0.3, 4.0, dv) * smoothstep(-0.2, 0.3, fn) * edge;
            float3 foam = lerp(fogin.rgb, (0.75 + 0.25 * lit) * float3(0.92, 0.95, 0.95), fogin.a);
            col = lerp(col, surface_fog ? FogSurface(foam, f) : foam, saturate(fo * lerp(1, 0.18, inland)));
        } else {
            // from below: the world above through Snell's window (48.6 degrees), the water's colour beyond it
            float2 off = fw_N.xy * fw_refract * fw_H;
            int2 q = clamp(px + int2(off), int2(0, 0), hi);
            float3 bg = scenec.Load(int3(q, 0)).rgb;
            float win = smoothstep(0.62, 0.70, abs(fw_V.z));
            float3 outside = surface_fog ? lerp(f.rgb, fogd, 0.7) : fogd * 0.7;
            col = lerp(fogd, lerp(outside, bg, win), exp(-L * absorb));
        }
        outc = float4(col, 1);
    }
)";
    }

    // Predator water (gfx-water 3): Predator's ocean pixel program (its shaders.dat entry 2967, docs/rendering.md
    // "Predator water") on the game's water draw, with its wave normal (t7) and foam (t8) from the user's disc
    // and its literals. The game's wave map and the swell stand in for its displaced grid (the normal Ng).
    std::string Predator() const
    {
        char b[1024];
        std::snprintf(b, sizeof b,
                      "    const float pv_tile = %.4f, pv_shore = %.4f, pv_light = %.4f, pv_ambient = %.4f, "
                      "pv_base_w = %.4f;\n"
                      "    const float3 pv_base = float3(%.4f, %.4f, %.4f);\n",
                      std::max(pred_tile, 0.01f), std::max(pred_shore, 0.01f), pred_light, pred_ambient,
                      pred_base_w, pred_base[0], pred_base[1], pred_base[2]);
        // the texture samples take derivatives, so they stay out of the branch
        return std::string(b) + R"(    uint fw_W, fw_H;
    scened.GetDimensions(fw_W, fw_H);
    int2 px = int2(i.pos.xy), hi = int2(max(fw_W, 1u) - 1, max(fw_H, 1u) - 1);
    px = min(px, hi);
    float wp = i.wdep;
    float wb = scened.Load(int3(px, 0)) / max(wbuf.x, 1e-30);   // the depth target holds w times wbuf.x
    float3 Pb = fw_e + (fw_p - fw_e) * (wb / wp);   // what lies behind the surface on this ray
    float2 pv_uv = fw_p.xy / pv_tile;
    if (!all(isfinite(pv_uv))) pv_uv = 0;
    float3 pv_n = xtex0.Sample(xsmp, pv_uv).rgb * 2 - 1;   // NormalTexture (WaveNormal.xbt)
    float pv_ft = xtex1.Sample(xsmp, pv_uv * 0.5).r;        // FoamTexture (ecume.xbt), at the console's half scale
    if (suncol.w > 0.5 && fw_ok && wbuf.x > 0) {   // the scene behind is bound (FciExtension::Behind)
        float3 D = fw_p - fw_e;
        float d2 = dot(D, D);
        float3 Dn = D * rsqrt(max(d2, 1e-12));
        float f25 = saturate(d2 * 0.0016), f100 = saturate(d2 * 0.0001);   // 25 m and 100 m
        float pv_nr = saturate(saturate(abs(Dn.z) * 5) - f25 + 1);
        bool p0 = pv_nr > 0.01;   // the console skips the maps far away at grazing angles
        float3 Ng = fw_N, Tg = normalize(float3(Ng.z, 0, -Ng.x)), Bg = cross(Ng, Tg);
        float3 N = p0 ? pv_n.y * Bg + pv_n.x * Tg + pv_n.z * Ng : Ng;   // unnormalised, as on the console
        float foam = p0 ? pv_ft : 0;
        float shore = 1 - saturate(max(fw_p.z - Pb.z, 0) / pv_shore);   // its vertex shore term: 1 at the line
        float nxy = dot(N.xy, N.xy);
        float steep = pv_nr * saturate(nxy * nxy * 50);
        float3 Lv = sun.w > 0.5 ? sun.xyz : float3(0.36, 0.48, 0.8);
        float3 Lc = (sun.w > 0.5 ? suncol.rgb : float3(0.8, 0.8, 0.8)) * pv_light;
        float3 R = Dn - 2 * dot(Dn, N) * N;
        float spec = exp2(log2(max(saturate(dot(R, Lv)), 1e-30)) * 251);
        float cs = saturate(dot(-Dn, N));
        float F = lerp(pow(1 - cs, 6), 0.35, f100);   // (1 - cos)^6, flat at 0.35 by 100 m
        if (!fw_above) F = 0.5;
        // refraction: the view, less its part along the camera's x, bent at 1/2, read on the screen's axes
        float3 CX = normalize(c[167].xyz), CY = normalize(c[168].xyz);
        float3 r6 = normalize(Dn - dot(Dn, CX) * CX);
        float rn = dot(r6, N);
        float3 T = 0.5 * r6 - (0.5 * rn + sqrt(abs(1 - 0.25 * (1 - rn * rn)))) * N;
        float2 off = float2(dot(T, CX), -dot(T, CY)) * 0.025 * float2(fw_W, fw_H);
        if (!all(isfinite(off))) off = 0;
        int2 q = clamp(px + int2(off), int2(0, 0), hi);
        float3 unb = scenec.Load(int3(px, 0)).rgb;
        // the console tested the screen copy's alpha; here, whether the bent pixel lies behind the water
        bool bent = scened.Load(int3(q, 0)) / wbuf.x >= wp;
        float3 refr = bent ? scenec.Load(int3(q, 0)).rgb * (1 - nxy) : unb;
        float3 rF = refr * (1 - F);
        float3 lit = saturate(dot(Ng, Lv)) * Lc + pv_ambient;
        float3 col = lerp(rF, pv_base * lit * dot(rF, 0.33), pv_base_w);
        col += F * tex1.SampleLevel(smp1, tc1.xy + texsize[1].zw + N.xy * 0.2, 0).rgb;
        col = lerp(col, lit, saturate(foam * steep * (shore + 1)));
        col += 2 * spec * Lc;
        float a = max(1 - pow(1.2 * shore, 6), 0);
        float fog = 1 - fogin.a;   // the console fogged colour and alpha, then blended over the scene
        col = lerp(col, fogin.rgb, fog);
        a = lerp(a, 1, fog);
        outc = float4(lerp(unb, col, a), 1);
    }
)";
    }

    // the tunables, baked into the shaders at start
    std::string Consts(bool predator) const
    {
        char b[1024];
        std::snprintf(b, sizeof b,
                      "    const float fw_detail = %.4f, fw_calm = %.4f, fw_calm_min = %.4f, fw_tilt = %.4f, "
                      "fw_glint = %.4f;\n"
                      "    const float fw_body = %.4f, fw_sheen = %.4f, fw_refract = %.4f, fw_clarity = "
                      "%.4f, fw_caustics = %.4f;\n"
                      "    const float fw_foam = %.4f, fw_foam_width = %.4f, fw_fresnel_min = %.4f, fw_waves "
                      "= %.4f;\n"
                      "    const float3 fw_deep = float3(%.4f, %.4f, %.4f);\n"
                      "    const float fw_ocean_gain = %.4f, fw_ocean_foam = %.4f, fw_ocean_patch = %.4f, "
                      "fw_ocean_period = %.4f;\n"
                      "    const float fw_ocean_frames = %.0f;\n",
                      water_detail, water_calm, water_calm_min, water_tilt, predator ? 0.0f : water_glint,
                      predator ? 0.0f : water_body, water_sheen, water_refract, std::max(water_clarity, 0.1f),
                      water_caustics, water_foam, std::max(water_foam_width, 0.01f), water_fresnel_min,
                      water_waves, water_deep[0], water_deep[1], water_deep[2], ocean_gain, ocean_foam,
                      ocean_patch, ocean_period, float(ocean_frames));
        return b;
    }
    static constexpr uint8_t kTexWater = 1;   // TexInfo::flags bit 0: the water reflection target
    static constexpr uint8_t kTexWaterDebug
            = 2;   // bit 1: its 1 m world grid (red, green) and view cosine (blue)
    static constexpr uint8_t kTexWaterModern = 8;      // bit 3: modern water (Combined)
    static constexpr uint8_t kTexWaterPredator = 16;   // bit 4: with bit 3, Predator water (Predator)
    float pred_tile = 1.0f, pred_shore = 2.0f, pred_light = 1.0f, pred_ambient = 0.3f, pred_base_w = 0.5f;
    float pred_base[3]
            = {0.114f, 0.663f, 0.635f};   // BaseColor: the game's own deep colour (its combiners' pc12)
    float water_detail = 0.8f, water_tilt = 0.5f, water_glint = 1.0f;
    float water_calm = 12.0f,
          water_calm_min = 0.3f;   // full ripples within this many metres; the least beyond
    float water_body = 0.35f,
          water_sheen = 0.6f;   // enhanced: the share of the water's colour head on, the sun's sheen
    float water_refract = 0.02f, water_clarity = 8.0f, water_caustics = 0.6f;   // modern
    float water_foam = 0.7f, water_foam_width = 0.15f, water_fresnel_min = 0.3f;
    float water_waves = 1.0f;   // the swell and moving ripples' strength (enhanced and modern)
    float water_swell = 0;      // Modern's broad optical swell scale
    float water_deep[3] = {0.05f, 0.32f, 0.34f};
    // the generated ocean (modern): the slope and foam gains, and the tile's shape (baked from the
    // generator's parameters, which the shader cannot read at run time)
    float ocean_gain = 1.0f, ocean_foam = 1.0f;
    float ocean_patch = 40.0f, ocean_period = 12.0f;
    int ocean_frames = 32;
};

class FciExtension final : public gpu::Extension {
  public:
    ~FciExtension() override
    {
        if (ocean_thread_.joinable())
            ocean_thread_.join();   // the ocean's generation thread (Settings) before the process exits
        fci_texmods::Shutdown();
    }
    bool texmods_init_ = false;
    // texture packs and the texture dump (re/notes/TEXTURES.md), read at the first frame: fci.ini and the
    // launch options reach the environment after static initialisation
    void InitTexmods()
    {
        const char* mods = std::getenv("RECOMP_FCI_XBR_MODS_DIR");
        std::filesystem::path mods_dir
                = (mods && *mods) ? std::filesystem::path(mods) : app::ExeDir() / "mods";
        if (mods_dir.is_relative())
            mods_dir = app::ExeDir() / mods_dir;   // beside the executable
        const char* dump = std::getenv("RECOMP_FCI_XBR_TEXTURE_DUMP");
        const char* packs = std::getenv("RECOMP_FCI_XBR_TEXTURE_PACKS");
        fci_texmods::Init(mods_dir, dump && *dump == '1', !(packs && *packs == '0'));
        fci_texmods::SetFontCheck([](const fci_texmods::Upload& u) {
            gpu::TextureDesc d;
            d.data = u.data;
            d.format = u.format;
            d.width = u.width;
            d.height = u.height;
            d.depth = u.depth;
            d.levels = u.levels;
            d.cube = u.cube;
            return fci_glyphs::IsFontPage(d);
        });
    }

    bool Settings() override
    {
        if (!texmods_init_) {
            texmods_init_ = true;
            InitTexmods();
        }
        fci_glyphs::Poll();
        uint32_t gen = fci_gfx::Generation();
        if (gen == gen_)
            return false;
        gen_ = gen;
        float shadow = fci_gfx::Number("RECOMP_FCI_XBR_SHADOW_SCALE", 0);
        shadow = shadow >= 0.5f && shadow <= 8 ? shadow : 0;
        bool remake = shadow != shadow_scale_;
        shadow_scale_ = shadow;
        shadow_filter_ = int(fci_gfx::Number("RECOMP_FCI_XBR_SHADOW_FILTER", 0));
        ao_mode_ = int(fci_gfx::Number("RECOMP_FCI_XBR_AO", 0));
        ao_strength_ = fci_gfx::Number("RECOMP_FCI_XBR_AO_STRENGTH", 1.2f);
        ao_radius_ = fci_gfx::Number("RECOMP_FCI_XBR_AO_RADIUS", 1.5f);
        aa_mode_ = int(fci_gfx::Number("RECOMP_FCI_XBR_AA", 0));
        fog_mode_ = int(fci_gfx::Number("RECOMP_FCI_XBR_FOG", 0));
        fog_mode_ = fog_mode_ < 0 ? 0 : (fog_mode_ > 3 ? 3 : fog_mode_);
        fog_floor_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_FLOOR", 0.35f);
        fog_height_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_HEIGHT", 6.0f);
        fog_base_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_BASE", -1.0f);   // -1: the water height
        fog_sky_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_SKY", 0.2f);
        fog_wpm_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_WPM", 39475.0f);
        fog_layer_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_LAYER", 5.0f);   // its top above h0; 0 off
        fog_layer_vis_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_LAYER_VIS", 40.0f);
        fog_layer_soft_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_LAYER_SOFT", 3.0f);
        fog_noise_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_NOISE", 0.8f);
        fog_noise_scale_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_NOISE_SCALE", 25.0f);
        fog_sun_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_SUN", 0.6f);
        vol_sun_gain_ = std::clamp(fci_gfx::Number("RECOMP_FCI_XBR_FOG_VOL_SUN_GAIN", 1.8f), 0.0f, 4.0f);
        vol_layer_budget_ = std::clamp(fci_gfx::Number("RECOMP_FCI_XBR_FOG_VOL_LAYER_BUDGET", 0), 0.0f, 1.0f);
        fog_tint_ = std::clamp(fci_gfx::Number("RECOMP_FCI_XBR_FOG_TINT", 1.0f), 0.0f, 1.0f);
        vol_tint_ = std::clamp(fci_gfx::Number("RECOMP_FCI_XBR_FOG_TINT", 0), 0.0f, 1.0f);
        vol_height_mix_ = std::clamp(fci_gfx::Number("RECOMP_FCI_XBR_FOG_VOL_HEIGHT_MIX", 0), 0.0f, 1.0f);
        fog_steps_ = std::clamp(std::floor(fci_gfx::Number("RECOMP_FCI_XBR_FOG_STEPS", 16)), 0.0f, 64.0f);
        fog_march_ = std::max(1.0f, fci_gfx::Number("RECOMP_FCI_XBR_FOG_MARCH", 150));
        fog_cap_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_CAP", 0) > 0.5f ? 1.0f : 0.0f;
        fog_vol_cap_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_VOL_CAP", 1) > 0.5f;
        fog_glow_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_GLOW", 0.5f);
        fog_wisp_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_WISPS", 0.6f);
        fog_wisp_size_ = std::max(0.5f, fci_gfx::Number("RECOMP_FCI_XBR_FOG_WISP_SIZE", 4.0f));
        fog_desat_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_DESAT", 0.35f);
        vol_desat_ = std::clamp(fci_gfx::Number("RECOMP_FCI_XBR_FOG_DESAT", 0), 0.0f, 1.0f);
        fog_ceil_ = std::max(1.0f, fci_gfx::Number("RECOMP_FCI_XBR_FOG_CEIL", 150.0f));
        vol_calibrate_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_VOL_CALIBRATE", 0) > 0.5f;
        shaft_gain_ = std::clamp(fci_gfx::Number("RECOMP_FCI_XBR_FOG_SHAFTS", 1.35f), 0.0f, 4.0f);
        shaft_view_ = int(std::clamp(fci_gfx::Number("RECOMP_FCI_XBR_FOG_SHAFT_VIEW", 0), 0.0f, 2.0f));
        shaft_wide_enabled_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_SHAFT_WIDE", 1) > 0.5f;
        shaft_glare_scale_ = std::clamp(fci_gfx::Number("RECOMP_FCI_XBR_FOG_SHAFT_GLARE", 1), 0.0f, 1.0f);
        float shaft_res = fci_gfx::Number("RECOMP_FCI_XBR_FOG_SHAFT_RES", 2.0f / 3);
        shaft_resolution_ = std::isfinite(shaft_res) ? std::clamp(shaft_res, 0.5f, 1.0f) : 2.0f / 3;
        vol_medium_ = int(std::clamp(fci_gfx::Number("RECOMP_FCI_XBR_FOG_VOL_MEDIUM", 1), 0.0f, 2.0f));
        vol_medium_motion_ = fci_gfx::Number("RECOMP_FCI_XBR_FOG_VOL_MEDIUM_MOTION", 0) > 0.5f;
        vol_vista_
                = std::clamp(std::max(0.0f, fci_gfx::Number("RECOMP_FCI_XBR_FOG_VOL_VISTA", 0)), 0.0f, 0.20f);
        vol_diag_ = int(
                std::clamp(std::max(0.0f, fci_gfx::Number("RECOMP_FCI_XBR_FOG_VOL_DIAG", 0)), 0.0f, 31.0f));
        vol_view_ = int(
                std::clamp(std::max(0.0f, fci_gfx::Number("RECOMP_FCI_XBR_FOG_VOL_VIEW", 0)), 0.0f, 6.0f));
        fog_lookup_ = !vol_view_ && fci_gfx::Number("RECOMP_FCI_XBR_FOG_LOOKUP", 1) > 0.5f;
        box_mode_ = fci_gfx::Number("RECOMP_FCI_XBR_SHADOW_VOLUME", 0) > 0.5f;
        water_ = std::clamp(int(fci_gfx::Number("RECOMP_FCI_XBR_WATER", 0)), 0, 3);
        water_debug_ = water_ && fci_gfx::Number("RECOMP_FCI_XBR_WATER_DEBUG", 0) > 0.5f;
        hooks_.water_detail = fci_gfx::Number("RECOMP_FCI_XBR_WATER_DETAIL", 0.8f);
        hooks_.water_tilt = fci_gfx::Number("RECOMP_FCI_XBR_WATER_TILT", 0.5f);
        hooks_.water_glint = fci_gfx::Number("RECOMP_FCI_XBR_WATER_GLINT", 1.0f);
        hooks_.water_calm = fci_gfx::Number("RECOMP_FCI_XBR_WATER_CALM", 12.0f);
        hooks_.water_calm_min
                = std::clamp(fci_gfx::Number("RECOMP_FCI_XBR_WATER_CALM_MIN", 0.3f), 0.0f, 1.0f);
        hooks_.water_body = std::clamp(
                fci_gfx::Number("RECOMP_FCI_XBR_WATER_BODY", water_ >= 2 ? 0.0f : 0.35f), 0.0f, 1.0f);
        hooks_.water_sheen = fci_gfx::Number("RECOMP_FCI_XBR_WATER_SHEEN", 0.6f);
        hooks_.water_refract = fci_gfx::Number("RECOMP_FCI_XBR_WATER_REFRACT", 0.02f);
        hooks_.water_clarity = fci_gfx::Number("RECOMP_FCI_XBR_WATER_CLARITY", 8.0f);
        hooks_.water_caustics = fci_gfx::Number("RECOMP_FCI_XBR_WATER_CAUSTICS", 0.6f);
        hooks_.water_foam = fci_gfx::Number("RECOMP_FCI_XBR_WATER_FOAM", 0.7f);
        hooks_.water_foam_width = fci_gfx::Number("RECOMP_FCI_XBR_WATER_FOAM_WIDTH", 0.15f);
        hooks_.water_fresnel_min
                = std::clamp(fci_gfx::Number("RECOMP_FCI_XBR_WATER_FRESNEL_MIN", 0.3f), 0.0f, 1.0f);
        hooks_.water_waves = std::max(0.0f, fci_gfx::Number("RECOMP_FCI_XBR_WATER_WAVES", 1.0f));
        hooks_.water_swell
                = water_ >= 2 ? hooks_.water_waves
                                        * std::max(0.0f, fci_gfx::Number("RECOMP_FCI_XBR_WATER_SWELL", 0.5f))
                              : 0.0f;
        if (water_ == 3) {
            pred_dir_ = fci_gfx::Value("RECOMP_FCI_PREDATOR_DISC");
            hooks_.pred_tile = fci_gfx::Number("RECOMP_FCI_XBR_PREDATOR_TILE", 1.0f);
            hooks_.pred_shore = fci_gfx::Number("RECOMP_FCI_XBR_PREDATOR_SHORE", 2.0f);
            hooks_.pred_light = fci_gfx::Number("RECOMP_FCI_XBR_PREDATOR_LIGHT", 1.0f);
            hooks_.pred_ambient = fci_gfx::Number("RECOMP_FCI_XBR_PREDATOR_AMBIENT", 0.3f);
            hooks_.pred_base_w
                    = std::clamp(fci_gfx::Number("RECOMP_FCI_XBR_PREDATOR_BASE", 0.5f), 0.0f, 1.0f);
        }
        float refl = std::clamp(fci_gfx::Number("RECOMP_FCI_XBR_WATER_REFLECT", 1), 1.0f, 4.0f);
        remake = remake || refl != refl_scale_;
        refl_scale_ = refl;
        if (ModernWater() || (water_ == 3 && pred_dir_.empty()))
            StartOcean();
        return remake;   // the shadow map is made again at its new size
    }

    void Reset(Context& c) override
    {
        if (ocean_device_.Get() != c.Device()) {
            ocean_tex_.Reset();
            ocean_device_.Reset();
        }
        for (auto& r : ao_)
            r.Reset();
        ao_depth_.Reset();
        water_depth_.Reset();
        behind_colour_ = nullptr;
        behind_frame_ = ~0ull;
        refl_data_ = 0;
        ao_split_ = false;
        post_.Reset();
        notice_.Reset();
        box_.Reset();
        shaft_light_.Reset();
        shaft_wide_.Reset();
        shaft_glare_texture_.clear();
        shaft_glare_draw_ = shaft_composite_ = false;
        shaft_done_ = shaft_main_shadow_ = shaft_camera_ = shaft_water_seen_ = false;
        scene_rt_ = scene_ds_ = nullptr;
        refl_rt_ = nullptr;
        shadow_target_ = nullptr;
        replay_shadow_target_ = nullptr;
        shadow_fade_ = 0;
        shadow_decay_ = 0;
        have_history_ = false;
        done_ = fog_done_ = false;
        fog_captured_ = refl_captured_ = game_fog_ = false;
        fog_gate_ = 0;
        vol_ready_ = vol_attempted_ = vol_missed_capture_ = false;
    }

    void TargetReleased(const Target& target) override
    {
        if (shadow_target_ == &target)
            shadow_target_ = nullptr;
        if (replay_shadow_target_ == &target)
            replay_shadow_target_ = nullptr;
    }

    // the sun shadow map: a square depth target drawn with a colour target of its size (1024 x 1024 in
    // Training); it takes the larger render scale so it stays square, other targets keep the render scale.
    // A whole number: the game moves the map in whole texels, which a fractional scale makes edges crawl.
    // The water reflection and its depth, 512 x 256 (both titles): gfx-water-reflection draws them at that
    // many times the render scale; at the render scale the reflection had half the screen's lines.
    void MakeTarget(const gpu::Surface&, bool, uint32_t gw, uint32_t gh, float& sx, float& sy,
                    DXGI_FORMAT&) override
    {
        if (gw == kReflW && gh == kReflH && refl_scale_ > 1) {
            float k = std::min(refl_scale_, 4096.0f / (gw * std::max(sx, sy)));   // at most 4096 wide
            sx *= std::max(1.0f, k);
            sy *= std::max(1.0f, k);
            return;
        }
        if (gw != gh || gw < kShadowMin)
            return;
        sx = sy = std::max(1.0f, std::round(shadow_scale_ > 0 ? shadow_scale_ : std::max(sx, sy)));
    }

    const gpu::ShaderHooks* Shaders() const override { return &hooks_; }

    void Decoded(const gpu::TextureDesc& d, const gpu::FormatInfo& fi, uint32_t face, uint32_t level,
                 std::vector<uint8_t>& px, uint32_t pitch, uint8_t&) override
    {
        if (face == 0 && level == 0 && d.format == 6 && d.width == 32 && d.height == 32 && !d.cube
            && pitch == 128 && px.size() >= 4096) {
            uint32_t hash = 2166136261u;
            for (size_t i = 0; i < 4096; ++i)
                hash = (hash ^ px[i]) * 16777619u;
            // Native's captured sun-glare sprite. Match its pixels rather than its guest address.
            if (hash == 0x0F95B5F3u)
                shaft_glare_texture_.insert(d.data);
            else
                shaft_glare_texture_.erase(d.data);
        }
        fci_glyphs::Patch(d, fi, level, px, pitch);
    }

    const fci_texmods::Loaded* Replaced(const gpu::TextureDesc& d, const uint8_t* top, uint32_t top_size,
                                        const uint32_t* palette, uint64_t& name) override
    {
        fci_texmods::Upload up;
        up.data = d.data;
        up.width = d.width;
        up.height = d.height;
        up.depth = d.depth;
        up.levels = d.levels;
        up.format = d.format;
        up.cube = d.cube;
        up.top = top;
        up.top_size = top_size;
        up.palette = palette;
        return fci_texmods::Replace(up, name);
    }

    void Constants(float (*)[4], float* ext, float* vol, float* volsize, const Target* rt, uint32_t src,
                   uint32_t dst) override
    {
        ext[0] = float(shadow_filter_);
        ext[1] = fog_gate_;   // the per-draw fog kill: the scene weight is 1 (no game fog) on gated draws
        ext[2] = shaft_glare_draw_ ? -(1.0f + shaft_glare_scale_) : 0.0f;
        ext[3] = 0;
        for (int i = 0; i < 3; i++) {   // the sun for the water's glint (FciShaderHooks::Constants)
            ext[4 + i] = sun_dir_[i];
            ext[8 + i] = sun_col_[i];
        }
        ext[7] = water_ && sun_seen_ ? 1.0f : 0.0f;
        bool replace = (src == 1 && dst == 0) || (src == kBlendSrcAlpha && dst == kBlendInvSrcAlpha);
        ext[11] = water_draw_ && replace ? 1.0f
                                         : 0.0f;   // modern water: Behind bound, the draw may be opaque
        ext[12] = float(std::fmod(WaveClock(), 3600.0));   // wave.x: seconds, wrapped to keep float precision
        ext[13] = water_draw_ && ModernWater() && ocean_tex_
                          ? 1.0f
                          : 0;   // the generated ocean's gate (the shader's fw_ocean)
        ext[14] = hooks_.water_swell;
        ext[15] = rain_forest_ ? 1.0f : 0.0f;
        if (fog_gate_ > 0 && fog_mode_ == 3 && fog_lookup_ && vol_ready_ && !vol_splitscreen_) {
            // each draw is fogged before it blends with the fogged colour behind it, so what it adds
            // depends on the blend (docs/rendering.md): 1 col*T + S, 2 col*T (dest ONE), 3 col*T + a*S
            // (premultiplied), 4 and 5 multiply blends fade to their neutral (1, 0.5 for 2x)
            ext[2] = dst == kBlendOne                                  ? 2.0f
                     : src == kBlendOne && dst == kBlendInvSrcAlpha    ? 3.0f
                     : src == kBlendDestColor && dst == kBlendSrcColor ? 5.0f
                     : (src == kBlendDestColor && dst == kBlendZero)
                                     || (src == kBlendZero && dst == kBlendSrcColor)
                             ? 4.0f
                             : 1.0f;
            ext[3] = VolDesat();
            vol[0] = kNearM;
            vol[1] = 1.0f / logf(kFarM / kNearM);
            vol[2] = float(kVZ);
            vol[3] = 1.0f / fog_wpm_frame_;
            if (rt) {
                volsize[0] = float(rt->w);
                volsize[1] = float(rt->h);
            }
        } else if (fog_mode_ == 3 && !vol_calibrate_ && refl_world_draw_ && rt == refl_rt_
                   && fog_end_w_ > 0) {
            // Only reflected geometry receives the uniform approximation.
            float s0 = VolDensity() * fog_wpm_frame_ / fog_end_w_;
            float layer = fog_layer_ > 0 && fog_layer_vis_ > 0 ? 3.0f / fog_layer_vis_ : 0.0f;
            ext[1] = 1.0f;   // the game's own fog off: this replaces it
            ext[2] = dst == kBlendOne ? 7.0f : 6.0f;
            vol[0] = fog_thick_ * (s0 + std::min(0.5f * layer, s0 * VolLayerBudget()));
            vol[1] = kFarM;
            vol[3] = 1.0f / (refl_wpm_ > 0 ? refl_wpm_ : fog_wpm_frame_);
            volsize[0] = fog_col_[0];
            volsize[1] = fog_col_[1];
            volsize[2] = fog_col_[2];
        }
    }

    // The world is the guest-size target the W-buffered draws write to; after its opaque draws the
    // first non-world draw is the moment the passes run: the AO and the fog, on the world scene target,
    // the fog after the AO. The water leaves depth alone, so the AO runs before it (the one world draw
    // that samples the scene's depth) and again at the end for what was drawn over it since. Each reads
    // the scene's depth and colour; the result is copied back in place with c.Feedback. The scene
    // tracking runs for both, so the fog works with the AO off.
    bool Bound(Context& c, const State& s, Target* rt, Target* ds, bool pretransformed) override
    {
        uint64_t frame = c.Presents();
        if (frame != frame_) {
            frame_ = frame;
            const std::string level
                    = water_ >= 2 || fog_mode_ == 3 || box_mode_ ? fci_quicksave::CurrentLevel() : "";
            if (level != level_) {
                level_ = level;
                shadow_target_ = nullptr;
                shadow_fade_ = 0;
                shadow_decay_ = 0;
                have_history_ = false;
                water_height_valid_ = false;
                shaft_logged_ = shaft_water_seen_ = false;
                if (vol_medium_)
                    water_seen_ = false;
            }
            bool rain_forest = _stricmp(level.c_str(), "04_rain_forest") == 0;
            if (rain_forest && !rain_forest_)
                LOGI("fci visuals: Rain Forest profile active (%s)", level.c_str());
            rain_forest_ = rain_forest;
            shaft_scene_ = shaft_gain_ > 0 && !vol_view_ && !vol_calibrate_ && !(vol_diag_ & kFogNoSun);
            shaft_done_ = shaft_main_shadow_ = shaft_camera_ = shaft_composite_ = false;
            done_ = fog_done_ = false;
            ao_split_ = false;
            opaque_ = 0;
            late_ = 0;
            scene_rt_ = scene_ds_ = nullptr;
            fog_captured_ = refl_captured_ = game_fog_ = false;
            vol_ready_ = vol_attempted_ = vol_missed_capture_ = false;
            vol_splitscreen_ = false;
        }
        water_draw_ = refl_world_draw_ = shaft_glare_draw_ = false;
        if (!rt)
            return false;
        uint32_t gw, gh;
        c.GuestSize(gw, gh);
        bool world = ds && !pretransformed && s.rs[kRsZEnable] == 2;   // W-buffered: FCI's world
        refl_world_draw_ = world && rt->gw == 2 * rt->gh;
        bool main = rt->gw == gw && rt->gh == gh && world && ds->w == rt->w && ds->h == rt->h;
        // kill the game fog on the draws our pass covers; in mode 3 the volume lookup covers all main draws
        // once built (splitscreen: post-pass route, gate until the trigger as in mode 1)
        // mode 3 also fogs fog-off draws of the game's vertex programs (the water popped out of the fog);
        // fixed function fog-off draws are the editor's cursor and lines, kept clear
        bool fog_on = s.rs[kRsFogEnable] != 0;
        bool vol_lookup = fog_lookup_ && !vol_splitscreen_;
        bool gate = fog_mode_ != 0 && fog_on && !fog_done_;
        if (fog_mode_ == 3)
            gate = vol_ready_ && (vol_lookup ? (fog_on || (s.vs_handle & 1)) : gate);
        fog_gate_ = main && gate ? 1.0f : 0.0f;
        bool refresh_main_shadow = shaft_scene_ && fog_mode_ == 3 && main && !shaft_main_shadow_;
        if ((fog_mode_ == 3 || box_mode_) && (main || (world && rt->gw == 2 * rt->gh))
            && s.simple[kMZWriteEnable >> 2]
            && (refresh_main_shadow || !ShadowCurrent() || shadow_frame_ != frame_)) {
            if (CaptureFogSun(c, s) && main)
                shaft_main_shadow_ = true;
        }
        if (main) {
            bool zwrite = s.simple[kMZWriteEnable >> 2] != 0;
            bool alpha = s.simple[kMBlendEnable >> 2] && s.simple[kMSrcBlend >> 2] == kBlendSrcAlpha;
            if (zwrite) {   // opaque, alpha tested or blended foliage: all in the depth the pass reads
                opaque_++;
                late_ += ao_split_ ? 1 : 0;
                scene_rt_ = rt;
                scene_ds_ = ds;
                // the view's projection, as the title also sets it for its fixed function draws
                const float* pm = s.transforms[kTsProjection].data();
                if (pm[0] > 0.1f && pm[5] > 0.1f) {
                    tan_x_ = 1.0f / pm[0];
                    tan_y_ = 1.0f / pm[5];
                }
                if (shaft_scene_ && fog_mode_ == 3 && !shaft_camera_ && (s.vs_handle & 1) && s.viewport.x == 0
                    && s.viewport.y == 0 && s.viewport.w == gw && s.viewport.h == gh)
                    CaptureShaftCamera(s);
                if (fog_mode_ && s.rs[kRsFogEnable] != 0 && !fog_captured_)
                    CaptureFog(s);
                else if (!fog_mode_ && ao_mode_ && s.rs[kRsFogEnable] != 0 && !game_fog_)
                    GameFog(s);
                if (box_mode_ && s.rs[kRsFogEnable] != 0 && box_frame_ != frame_)
                    CaptureBox(s);
                if (fog_mode_ || water_)
                    CaptureSun(s);
                if (fog_mode_ == 3 && fog_on && !vol_attempted_) {
                    if (!fog_captured_) {
                        vol_missed_capture_ = true;
                    } else {
                        vol_attempted_ = true;
                        vol_splitscreen_ = s.viewport.x != 0 || s.viewport.y != 0 || s.viewport.w != gw
                                           || s.viewport.h != gh;
                        // A fullscreen composite would fog the earlier draws a second time.
                        if ((fog_lookup_ && !vol_splitscreen_) || !vol_missed_capture_) {
                            WaterHeight();
                            vol_ready_ = Volume(c);
                            fog_gate_ = vol_ready_ ? 1.0f : 0.0f;
                            if (!vol_ready_)
                                LOG_FIRST(1, "fci volfog: volume build failed; using original fog");
                            return true;   // passes may have unbound the draw's targets
                        }
                    }
                }
                if (!logged_) {
                    logged_ = true;
                    LOGI("fci ao: scene %ux%u, projection %.3f %.3f %.3f %.3f, zscale %.0f", rt->w, rt->h,
                         pm[0], pm[5], pm[10], pm[14], s.zscale);
                }
                return false;
            }
            if (fog_mode_ == 3 && fog_on && !vol_attempted_)
                vol_missed_capture_ = true;
            // the first see-through surface that leaves depth alone (the water, the 2D grass): occluded after
            // it, the ground's occlusion behind it would darken its own colour (seams under the water, the
            // grass flickering with the ground's AO)
            bool rebind = false;
            if (ao_mode_ && !done_ && alpha && opaque_ >= kOpaqueDraws) {
                done_ = true;
                ao_split_ = SnapDepth(c, *ds);
                rebind = Occlude(c, *scene_rt_, *scene_ds_, false);
            }
            // modern water: the scene behind it, once a frame before its first draw (after the AO above)
            if (water_ >= 2 && IsWater(s)) {
                if (water_ == 3 && !pred_tried_) {
                    if (LoadPredator(c))
                        rebind = true;
                    else
                        StartOcean();
                }
                // Upload once per device. A failed upload leaves procedural waves active.
                if (ModernWater() && !ocean_device_ && ocean_cpu_.load(std::memory_order_acquire)) {
                    ocean_device_ = c.Device();
                    if (!OceanUpload(c))
                        LOGI("fci water: ocean upload failed; using procedural waves");
                }
                if (behind_frame_ != frame_) {
                    behind_frame_ = frame_;
                    behind_colour_ = c.Feedback(*rt);
                    behind_fmt_ = rt->fmt;
                    if (!behind_colour_ || !CopyDepth(c, *ds, water_depth_, water_depth_state_))
                        behind_colour_ = nullptr;
                    if (!behind_logged_) {
                        behind_logged_ = true;
                        LOGI("fci water: modern, the scene behind %ux%u %s", rt->w, rt->h,
                             behind_colour_ ? "copied" : "not copied");
                    }
                    rebind = true;
                }
                water_draw_ = behind_colour_ != nullptr;
            }
            return rebind;
        }
        // the water's reflection pass: a 2:1 target the W-buffered world is drawn into
        if (world && !rt->depth && rt->gw == 2 * rt->gh)
            refl_data_ = rt->data;
        // a non-main W-buffered fogged draw: the water reflection; its camera sets the water height
        if (fog_mode_ && !refl_captured_ && world && s.rs[kRsFogEnable] != 0
            && (fog_mode_ != 3 || (!rt->depth && rt->gw == 2 * rt->gh))) {
            CaptureRefl(s);
            refl_rt_ = rt;   // kept across frames: its sky is drawn before its first W-buffered draw
            if (fog_mode_ == 3 && !refl_logged_) {
                refl_logged_ = true;
                LOGI("fci volfog: reflection %ux%u, w per metre %.0f", rt->w, rt->h, refl_wpm_);
            }
        }
        // the world is done: the first non-main draw after the opaque world; the AO (or its late pass for
        // what was drawn over the water) and the fog run here, the fog after the AO
        if (opaque_ >= kOpaqueDraws && scene_rt_) {
            bool rebind = false;
            if (ao_mode_ && !done_) {
                done_ = true;
                rebind = Occlude(c, *scene_rt_, *scene_ds_, false);
            } else if (ao_mode_ && ao_split_ && late_) {
                ao_split_ = false;
                rebind = Occlude(c, *scene_rt_, *scene_ds_, true);
            }
            if (fog_mode_ && !fog_done_ && fog_captured_) {
                if (fog_mode_ == 3)
                    rebind = (vol_ready_ && Fog(c, *scene_rt_, *scene_ds_, true)) || rebind;
                else
                    return Fog(c, *scene_rt_, *scene_ds_) || rebind;
            }
            if (fog_mode_ == 3 && shaft_scene_ && shaft_camera_ && !shaft_done_ && !vol_splitscreen_)
                rebind = SunShafts(c, *scene_rt_, *scene_ds_) || rebind;
            if (shaft_composite_ && !shaft_view_ && shaft_glare_scale_ < 1.0f && rt == scene_rt_ && !ds
                && pretransformed && s.vs_handle == 0x144 && !s.ps && s.simple[kMBlendEnable >> 2]
                && s.simple[kMSrcBlend >> 2] == kBlendOne && s.simple[gpu::kMDestBlend >> 2] == kBlendOne) {
                gpu::TextureDesc texture;
                shaft_glare_draw_ = gpu::Describe(s.textures[0], texture) && texture.format == 6
                                    && texture.width == 32 && texture.height == 32
                                    && shaft_glare_texture_.contains(texture.data);
                if (shaft_glare_draw_)
                    LOG_FIRST(1, "fci fogshaft: softened matched Native sun glare");
            }
            return rebind;
        }
        return false;
    }

    ID3D12Resource* Present(Context& c, Target& t, DXGI_FORMAT& fmt) override
    {
        if (fog_mode_ == 3 && scene_rt_ && !shaft_done_) {
            if (vol_diag_ & kFogTrace)
                LOGI("fci fogshaft: skipped level=%s enabled=%d camera=%d split=%d opaque=%u native_fog=%d",
                     level_.c_str(), int(shaft_scene_), int(shaft_camera_), int(vol_splitscreen_), opaque_,
                     int(fog_captured_));
            else if (shaft_scene_)
                LOG_FIRST(1, "fci fogshaft: skipped level=%s camera=%d split=%d opaque=%u native_fog=%d",
                          level_.c_str(), int(shaft_camera_), int(vol_splitscreen_), opaque_,
                          int(fog_captured_));
        }
        ID3D12Resource* shown = Box(c, t, Antialias(c, t, fmt), fmt);
        std::string msg = fci_quicksave::Notice();
        if (msg.empty() || t.depth || !EnsureTexture(c, notice_, notice_state_, t.w, t.h, t.fmt, kNoticeSlot))
            return shown;
        if (!shown)
            c.Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        c.Transition(notice_.Get(), notice_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        size_t n = std::min<size_t>(msg.size(), 30);
        float p[68] = {};
        float cell
                = std::max(2.0f, std::floor(t.h / 240.0f));   // 2 screen pixels per font pixel at 480 lines
        p[0] = std::floor(t.w * 0.5f - (n * 6 - 1) * cell * 0.5f);
        p[1] = std::floor(t.h / 5.0f);   // below the compass
        p[2] = cell;
        p[3] = float(n);
        p[4] = float(t.w);
        p[5] = float(t.h);
        for (size_t i = 0; i < n; i++) {
            uint8_t r[7] = {};
            fci_quicksave::GlyphRows(msg[i], r);   // a character the font lacks stays blank
            uint32_t lo = 0, hi = 0;
            for (int k = 0; k < 4; k++)
                lo |= uint32_t(r[k] & 31) << (k * 5);
            for (int k = 0; k < 3; k++)
                hi |= uint32_t(r[4 + k] & 31) << (k * 5);
            p[8 + i * 2] = float(lo);   // 20 and 15 bits: exact in a float
            p[9 + i * 2] = float(hi);
        }
        ID3D12Resource* src[4] = {shown ? shown : t.res.Get(), nullptr, nullptr, nullptr};
        DXGI_FORMAT sf[4] = {t.fmt, kBgra, kBgra, kBgra};
        c.Pass(kNoticeHlsl, "notice", t.fmt, Rtv(kNoticeSlot), t.w, t.h, src, sf, p, 8 + n * 2, -1);
        c.Unbind();
        Target out;   // F3 / RECOMP_FCI_XBR_CAPTURE: the picture as shown, as the anti-aliasing saves it
        out.res = notice_;
        out.w = out.gw = t.w;
        out.h = out.gh = t.h;
        out.fmt = t.fmt;
        out.state = notice_state_;
        c.Capture(out, "shown", 1);
        notice_state_ = out.state;
        c.Transition(notice_.Get(), notice_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        fmt = t.fmt;
        return notice_.Get();
    }

    // the debug shadow volume over the picture (shown, or t when null) into box_; shown when off
    ID3D12Resource* Box(Context& c, Target& t, ID3D12Resource* shown, DXGI_FORMAT& fmt)
    {
        float seg[12][4], col[12][3];
        bool fresh = frame_ - box_frame_ <= 1 && ShadowCurrent();
        int n = box_mode_ && !t.depth && fresh ? BoxEdges(t.w, t.h, seg, col) : 0;
        if (!n || !EnsureTexture(c, box_, box_state_, t.w, t.h, t.fmt, kBoxSlot))
            return shown;
        if (!shown)
            c.Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        c.Transition(box_.Get(), box_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        float p[100] = {float(t.w), float(t.h), float(n), std::max(1.5f, t.h / 540.0f)};
        for (int i = 0; i < n; i++) {
            std::copy(seg[i], seg[i] + 4, p + 4 + i * 4);
            std::copy(col[i], col[i] + 3, p + 52 + i * 4);
        }
        ID3D12Resource* src[4] = {shown ? shown : t.res.Get(), nullptr, nullptr, nullptr};
        DXGI_FORMAT sf[4] = {t.fmt, kBgra, kBgra, kBgra};
        c.Pass(kBoxHlsl, "box", t.fmt, Rtv(kBoxSlot), t.w, t.h, src, sf, p, 100, -1);
        c.Unbind();
        Target out;   // F3 / RECOMP_FCI_XBR_CAPTURE: the picture with the box, as the anti-aliasing saves it
        out.res = box_;
        out.w = out.gw = t.w;
        out.h = out.gh = t.h;
        out.fmt = t.fmt;
        out.state = box_state_;
        c.Capture(out, "shown", 1);
        box_state_ = out.state;
        c.Transition(box_.Get(), box_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        if (!box_logged_) {
            box_logged_ = true;
            LOGI("fci shadow volume: %d edges, map %ux%u", n, shadow_target_->gw, shadow_target_->gh);
        }
        fmt = t.fmt;
        return box_.Get();
    }

    // edge anti-aliasing into post_ (left in the pixel shader resource state), or null when off
    ID3D12Resource* Antialias(Context& c, Target& t, DXGI_FORMAT& fmt)
    {
        if (!aa_mode_ || t.depth || !EnsureTexture(c, post_, post_state_, t.w, t.h, t.fmt, 2))
            return nullptr;
        c.Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        c.Transition(post_.Get(), post_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12Resource* src[4] = {t.res.Get(), nullptr, nullptr, nullptr};
        DXGI_FORMAT sf[4] = {t.fmt, kBgra, kBgra, kBgra};
        float p[8] = {1.0f / t.w, 1.0f / t.h, 0, 0, float(aa_mode_)};
        c.Pass(kAaHlsl, "aa", t.fmt, Rtv(2), t.w, t.h, src, sf, p, 8, -1);
        c.Unbind();
        Target shown;   // F3 / RECOMP_FCI_XBR_CAPTURE: the picture as shown, at full size
        shown.res = post_;
        shown.w = shown.gw = t.w;
        shown.h = shown.gh = t.h;
        shown.fmt = t.fmt;
        shown.state = post_state_;
        c.Capture(shown, "shown", 1);
        c.Transition(post_.Get(), shown.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        post_state_ = shown.state;
        fmt = t.fmt;
        return post_.Get();
    }

    ID3D12Resource* Volume() override
    {
        if (fog_mode_ == 3 && fog_lookup_ && vol_ready_ && !vol_splitscreen_ && vol_int_
            && vol_int_state_ == D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)
            return vol_int_.Get();
        return nullptr;
    }

  private:
    // a w x h render target of format f with its view at Rtv(slot); made again when the size changes
    bool EnsureTexture(Context& c, ComPtr<ID3D12Resource>& r, D3D12_RESOURCE_STATES& st, uint32_t w,
                       uint32_t h, DXGI_FORMAT f, int slot)
    {
        if (r) {
            D3D12_RESOURCE_DESC d = r->GetDesc();
            if (d.Width == w && d.Height == h && d.Format == f)
                return true;
            c.Release(r);
            r.Reset();
        }
        if (!EnsureHeap(c))
            return false;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w;
        td.Height = h;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = f;
        td.SampleDesc.Count = 1;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        st = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (FAILED(c.Device()->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, st, nullptr,
                                                       IID_PPV_ARGS(&r))))
            return false;
        c.Device()->CreateRenderTargetView(r.Get(), nullptr, Rtv(slot));
        return true;
    }

    bool EnsureHeap(Context& c)
    {
        if (rtv_heap_)
            return true;
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvSlots};
        if (FAILED(c.Device()->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap_))))
            return false;
        rtv_inc_ = c.Device()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        return true;
    }

    bool EnsureAo(Context& c, uint32_t w, uint32_t h)
    {
        return EnsureTexture(c, ao_[0], ao_state_[0], w, h, kAoFormat, 0)
               && EnsureTexture(c, ao_[1], ao_state_[1], w, h, kAoFormat, 1);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE Rtv(int i) const
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
        h.ptr += size_t(i) * rtv_inc_;
        return h;
    }

    // a copy of the scene's depth as it is now, for the late pass; false when it cannot be made
    bool SnapDepth(Context& c, Target& ds) { return CopyDepth(c, ds, ao_depth_, ao_depth_state_); }

    // ds copied into to (made or remade at its size), left readable by pixel shaders
    bool CopyDepth(Context& c, Target& ds, ComPtr<ID3D12Resource>& to, D3D12_RESOURCE_STATES& state)
    {
        D3D12_RESOURCE_DESC want = ds.res->GetDesc();
        if (to) {
            D3D12_RESOURCE_DESC have = to->GetDesc();
            if (have.Width != want.Width || have.Height != want.Height || have.Format != want.Format) {
                c.Release(to);
                to.Reset();
            }
        }
        if (!to) {
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            if (FAILED(c.Device()->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &want,
                                                           D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                           IID_PPV_ARGS(&to))))
                return false;
            state = D3D12_RESOURCE_STATE_COPY_DEST;
        }
        c.Transition(ds.res.Get(), ds.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        c.Transition(to.Get(), state, D3D12_RESOURCE_STATE_COPY_DEST);
        c.List()->CopyResource(to.Get(), ds.res.Get());
        c.Transition(to.Get(), state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        return true;
    }

    // the game's clock, so the waves stop with the game; the host's when the title has none
    static double WaveClock()
    {
        double t = fci_game_clock();
        if (std::isfinite(t) && t > 0)
            return t;
        static const ULONGLONG start = GetTickCount64();
        return (GetTickCount64() - start) / 1000.0;
    }

    // the water draw: a V8U8 wave map at stage 0 bump-mapping the reflection pass's target at stage 1
    bool IsWater(const State& s) const
    {
        gpu::TextureDesc d0, d1;
        return refl_data_ && s.textures[0] && s.textures[1] && gpu::Describe(s.textures[0], d0)
               && d0.format == 0x28 && gpu::Describe(s.textures[1], d1)
               && (d1.data & 0x0FFFFFFF) == (refl_data_ & 0x0FFFFFFF);
    }

    int ClockSlot() const override { return 12; }   // ext[12]: the wave clock

    void Extra(ID3D12Resource*& t7, ID3D12Resource*& t8, ID3D12Resource*& t9) override
    {
        if (water_draw_ && water_ == 3 && pred_ok_) {
            t7 = pred_tex_[0].Get();
            t8 = pred_tex_[1].Get();
        }
        // modern water: the generated ocean (Predator keeps its own t7/t8 and leaves t9 null)
        if (water_draw_ && ModernWater() && ocean_tex_)
            t9 = ocean_tex_.Get();
    }

    // Predator water's textures, once: the wave normal and the foam from the user's Predator disc (its
    // common archive), uploaded as they are (plain DDS: 32-bit or DXT1). Without them mode 3 draws as 2.
    bool LoadPredator(Context& c)
    {
        pred_tried_ = true;
        static const char* const kPaths[2]
                = {"Shaders\\HLSL\\Textures\\WaveNormal.xbt", "Shaders\\HLSL\\Textures\\ecume.xbt"};
        if (pred_dir_.empty()) {
            LOGI("fci water: Predator needs its disc (predator-disc in fci.ini); drawn as modern");
            return false;
        }
        for (int i = 0; i < 2; i++) {
            size_t n = 0;
            uint8_t* b = fci_predator_disc_read(pred_dir_.c_str(), kPaths[i], &n);
            bool ok = b && UploadDds(c, b, n, pred_tex_[i]);
            std::free(b);
            if (!ok) {
                LOGI("fci water: Predator texture %s not loaded; drawn as modern", kPaths[i]);
                for (auto& texture : pred_tex_)
                    if (texture)
                        c.Release(std::move(texture));
                return false;
            }
        }
        pred_ok_ = true;
        LOGI("fci water: Predator, its wave normal and foam from %s", pred_dir_.c_str());
        return true;
    }

    bool ModernWater() const { return water_ == 2 || (water_ == 3 && pred_tried_ && !pred_ok_); }

    // The generator's parameters are baked before the first modern water shader is used.
    void StartOcean()
    {
        if (ocean_tried_)
            return;
        ocean_tried_ = true;
        int n = int(fci_gfx::Number("RECOMP_FCI_XBR_OCEAN_SIZE", 256));
        if (n < 64)
            n = 64;
        if (n > 512)
            n = 512;
        int np2 = 1;
        while (np2 * 2 <= n)
            np2 *= 2;   // the largest power of two not above n
        n = np2;
        ocean_n_ = n;
        ocean_mips_ = int(std::log2(n)) + 1;
        const float patch = fci_gfx::Number("RECOMP_FCI_XBR_OCEAN_PATCH", 40.0f);
        const float wind = fci_gfx::Number("RECOMP_FCI_XBR_OCEAN_WIND", 6.0f);
        const float wind_dir = fci_gfx::Number("RECOMP_FCI_XBR_OCEAN_WIND_DIR", 0.6f);
        const float hs = fci_gfx::Number("RECOMP_FCI_XBR_OCEAN_HS", 0.3f);
        const float small = fci_gfx::Number("RECOMP_FCI_XBR_OCEAN_SMALL", 0.25f);
        const float chop = fci_gfx::Number("RECOMP_FCI_XBR_OCEAN_CHOP", 0.8f);
        const float period = fci_gfx::Number("RECOMP_FCI_XBR_OCEAN_PERIOD", 12.0f);
        int frames = int(fci_gfx::Number("RECOMP_FCI_XBR_OCEAN_FRAMES", 32));
        if (frames < 8)
            frames = 8;
        if (frames > 64)
            frames = 64;
        ocean_frames_ = frames;
        hooks_.ocean_patch = patch;
        hooks_.ocean_period = period;
        hooks_.ocean_frames = frames;
        hooks_.ocean_gain = fci_gfx::Number("RECOMP_FCI_XBR_OCEAN_GAIN", 1.0f);
        hooks_.ocean_foam = fci_gfx::Number("RECOMP_FCI_XBR_OCEAN_FOAM", 1.0f);
        if (!(patch > 0) || !(wind > 0) || !(period > 0) || !(hs > 0)) {
            LOGI("fci water: ocean parameters out of range; drawn as today");
            ocean_tried_ = false;   // allow a retry if the parameters are fixed
        } else {
            // a fixed seed (documented): the random field is a function of (n, seed), so the ocean is the
            // same for a given size across runs
            ocean_thread_ = std::thread([this, n, patch, wind, wind_dir, hs, small, chop, period, frames] {
                OceanGenerate(n, patch, wind, wind_dir, hs, small, chop, period, frames);
            });
        }
    }

    // the ocean's frames, off the render thread: init, the Phillips constant for the requested
    // Hs, F frames with their mips and the half conversion into ocean_data_ (tight per subresource), then
    // the reported numbers and the ready flag. The generator's workspace is this function's locals.
    void OceanGenerate(int n, float patch, float wind, float wind_dir, float hs, float small, float chop,
                       float period, int frames)
    {
        const uint64_t seed = 0x0CEA11FC1ull;
        const uint32_t mips = uint32_t(ocean_mips_);
        std::vector<uint8_t> gen(fci_ocean_mem(n));
        fci_ocean oc;
        fci_ocean_params p;
        p.n = n;
        p.patch_m = patch;
        p.wind_ms = wind;
        p.wind_dir = wind_dir;
        p.amp = 1.0f;
        p.small_m = small;
        p.chop = chop;
        p.period_s = period;
        p.seed = seed;
        if (fci_ocean_init(&oc, &p, gen.data(), gen.size()) != FCI_OCEAN_OK)
            return;   // ocean_cpu_ stays false, so the upload is never triggered
        // the Phillips constant for the requested significant wave height: Hs = 4 std(h) and h scales with
        // sqrt(amp), so scale amp by (hs / (4 std(h)))^2 from a unit-amp frame
        std::vector<float> f0(size_t(n) * n * 4);
        fci_ocean_frame(&oc, 0.0f, f0.data());
        double hsum = 0, hsum2 = 0;
        for (int i = 0; i < n * n; i++) {
            float h = f0[size_t(i) * 4 + 2];
            hsum += h;
            hsum2 += double(h) * h;
        }
        const double mean = hsum / (n * n);
        const double stdh = std::sqrt(hsum2 / (n * n) - mean * mean > 0 ? hsum2 / (n * n) - mean * mean : 0);
        const float amp = stdh > 0 ? float((hs / (4.0 * stdh)) * (hs / (4.0 * stdh))) : 1.0f;
        p.amp = amp;
        if (fci_ocean_init(&oc, &p, gen.data(), gen.size()) != FCI_OCEAN_OK)
            return;
        // crest foam: the Jacobian averages 1, so about half the surface is below 1 at any chop; foam starts
        // at its 8th percentile and is full at its 1st (frame 0), stored as 0..1 coverage, which mips average
        fci_ocean_frame(&oc, 0.0f, f0.data());
        std::vector<float> js(size_t(n) * n);
        for (size_t i = 0; i < js.size(); i++)
            js[i] = f0[i * 4 + 3];
        std::sort(js.begin(), js.end());
        const float j_full = js[js.size() / 100], j_start = js[js.size() * 8 / 100];
        const float j_span = std::max(j_start - j_full, 1e-4f);
        // one frame at a time: level 0 from the generator, the mips by 2 x 2 averaging (all four channels,
        // each slice separately); floats in, half out, tight per subresource (R16G16B16A16's row pitch is
        // w * 8, so each level is contiguous). D3D12 numbers subresources mip + slice * mips.
        size_t total = 0;
        for (uint32_t m = 0; m < mips; m++)
            total += size_t(n >> m) * (n >> m) * 8 * frames;
        std::vector<uint8_t> data(total);
        std::vector<float> lev0(size_t(n) * n * 4), lev1(size_t(n) * n * 4);
        size_t off = 0;
        for (int s = 0; s < frames; s++) {
            fci_ocean_frame(&oc, float(s) * period / frames, lev0.data());
            for (size_t i = 0; i < size_t(n) * n; i++)
                lev0[i * 4 + 3] = std::clamp((j_start - lev0[i * 4 + 3]) / j_span, 0.0f, 1.0f);
            for (uint32_t m = 0; m < mips; m++) {
                const float* src = m == 0 ? lev0.data() : lev1.data();
                const uint32_t w = uint32_t(n) >> m;
                uint8_t* dst = data.data() + off;
                for (uint32_t r = 0; r < w; r++)
                    for (uint32_t x = 0; x < w; x++) {
                        const float* v = src + (size_t(r) * w + x) * 4;
                        for (int c = 0; c < 4; c++) {
                            _Float16 hv = (_Float16)v[c];
                            std::memcpy(dst + (size_t(r) * w + x) * 8 + c * 2, &hv, 2);
                        }
                    }
                off += size_t(w) * w * 8;
                if (m + 1 < mips) {   // average this level down into the next
                    const uint32_t hw = w / 2;
                    for (uint32_t r = 0; r < hw; r++)
                        for (uint32_t x = 0; x < hw; x++) {
                            const float *a = src + (size_t(2 * r) * w + 2 * x) * 4,
                                        *b = src + (size_t(2 * r) * w + 2 * x + 1) * 4,
                                        *c2 = src + (size_t(2 * r + 1) * w + 2 * x) * 4,
                                        *d = src + (size_t(2 * r + 1) * w + 2 * x + 1) * 4;
                            float* o = lev1.data() + (size_t(r) * hw + x) * 4;
                            for (int ch = 0; ch < 4; ch++)
                                o[ch] = 0.25f * (a[ch] + b[ch] + c2[ch] + d[ch]);
                        }
                }
            }
        }
        // the reported numbers, measured from the final (scaled) frame 0
        fci_ocean_frame(&oc, 0.0f, f0.data());
        double rhsum = 0, rhsum2 = 0, dxs = 0, dys = 0, dxs2 = 0, dys2 = 0;
        int jless = 0;
        for (int i = 0; i < n * n; i++) {
            const float h = f0[size_t(i) * 4 + 2];
            const float a = f0[size_t(i) * 4], b = f0[size_t(i) * 4 + 1];
            rhsum += h;
            rhsum2 += double(h) * h;
            dxs += a;
            dxs2 += double(a) * a;
            dys += b;
            dys2 += double(b) * b;
            if (f0[size_t(i) * 4 + 3] < 1.0f)
                jless++;
        }
        const double N = n * n;
        const double hmean = rhsum / N;
        ocean_hs_ = 4.0 * std::sqrt(rhsum2 / N - hmean * hmean > 0 ? rhsum2 / N - hmean * hmean : 0);
        const double dmx = dxs / N, dmy = dys / N;
        ocean_slx_ = std::sqrt(dxs2 / N - dmx * dmx > 0 ? dxs2 / N - dmx * dmx : 0);
        ocean_sly_ = std::sqrt(dys2 / N - dmy * dmy > 0 ? dys2 / N - dmy * dmy : 0);
        ocean_jless_ = jless;
        ocean_data_ = std::move(data);
        ocean_cpu_.store(true, std::memory_order_release);   // the frames are ready for the upload
    }

    // the ocean's GPU upload, on the render thread (the first water draw after OceanGenerate is done, or
    // again if the device was remade): the Texture2DArray from ocean_data_, then the reported line.
    bool OceanUpload(Context& c)
    {
        if (!ocean_cpu_.load(std::memory_order_acquire) || ocean_n_ == 0 || ocean_data_.empty())
            return false;
        const ULONGLONG t0 = GetTickCount64();
        const int n = ocean_n_;
        const int frames = ocean_frames_;
        const uint32_t mips = uint32_t(ocean_mips_);
        const uint32_t total = uint32_t(frames) * mips;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = uint32_t(n);
        td.Height = uint32_t(n);
        td.DepthOrArraySize = uint32_t(frames);
        td.MipLevels = mips;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        ComPtr<ID3D12Resource> tex, up;
        if (FAILED(c.Device()->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                                                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                       IID_PPV_ARGS(&tex))))
            return false;
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(total);
        std::vector<UINT> rows(total);
        std::vector<UINT64> rowb(total);
        UINT64 bytes = 0;
        c.Device()->GetCopyableFootprints(&td, 0, total, 0, fp.data(), rows.data(), rowb.data(), &bytes);
        D3D12_HEAP_PROPERTIES uh{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = bytes;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        uint8_t* map = nullptr;
        if (FAILED(c.Device()->CreateCommittedResource(&uh, D3D12_HEAP_FLAG_NONE, &bd,
                                                       D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                       IID_PPV_ARGS(&up)))
            || FAILED(up->Map(0, nullptr, reinterpret_cast<void**>(&map)))) {
            tex.Reset();
            return false;   // the ComPtrs release their resources on return
        }
        // Narrow mips have padding between upload rows, while the generated data is tightly packed.
        size_t off = 0;
        for (uint32_t i = 0; i < total; i++) {
            uint8_t* dst = map + fp[i].Offset;
            const size_t row_size = size_t(rowb[i]);
            for (UINT row = 0; row < rows[i]; row++) {
                std::memcpy(dst + size_t(row) * fp[i].Footprint.RowPitch, ocean_data_.data() + off, row_size);
                off += row_size;
            }
        }
        up->Unmap(0, nullptr);
        for (uint32_t i = 0; i < total; i++) {
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = tex.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = i;
            D3D12_TEXTURE_COPY_LOCATION from{};
            from.pResource = up.Get();
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint = fp[i];
            c.List()->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
        }
        D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COPY_DEST;
        c.Transition(tex.Get(), st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        c.Release(up);
        ocean_tex_ = std::move(tex);
        LOGI("fci water: generated ocean %dx%d x%d frames, Hs %.2f m, slope std %.2f %.2f, J<1 %.0f%%, %llu "
             "ms",
             n, n, frames, ocean_hs_, ocean_slx_, ocean_sly_, 100.0 * double(ocean_jless_) / (n * n),
             GetTickCount64() - t0);
        return true;
    }

    // a DDS (32-bit A8R8G8B8 or DXT1, its mips after the 128-byte header) into a new texture, read by draws
    bool UploadDds(Context& c, const uint8_t* b, size_t n, ComPtr<ID3D12Resource>& out)
    {
        auto u32 = [&](size_t o) {
            uint32_t v;
            std::memcpy(&v, b + o, 4);
            return v;
        };
        if (n < 128 || std::memcmp(b, "DDS ", 4) != 0)
            return false;
        uint32_t h = u32(12), w = u32(16), mips = std::max(1u, u32(28)), bits = u32(88);
        bool bc1 = std::memcmp(b + 84, "DXT1", 4) == 0;
        if (!bc1 && !(bits == 32 && u32(92) == 0x00FF0000 && u32(100) == 0xFF))
            return false;   // only the formats the water's textures use
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w;
        td.Height = h;
        td.DepthOrArraySize = 1;
        td.MipLevels = UINT16(mips);
        td.Format = bc1 ? DXGI_FORMAT_BC1_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        ComPtr<ID3D12Resource> tex, up;
        if (FAILED(c.Device()->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                                                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                       IID_PPV_ARGS(&tex))))
            return false;
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(mips);
        std::vector<UINT> rows(mips);
        std::vector<UINT64> rowb(mips);
        UINT64 total = 0;
        c.Device()->GetCopyableFootprints(&td, 0, mips, 0, fp.data(), rows.data(), rowb.data(), &total);
        D3D12_HEAP_PROPERTIES uh{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        uint8_t* map = nullptr;
        if (FAILED(c.Device()->CreateCommittedResource(&uh, D3D12_HEAP_FLAG_NONE, &bd,
                                                       D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                       IID_PPV_ARGS(&up)))
            || FAILED(up->Map(0, nullptr, reinterpret_cast<void**>(&map))))
            return false;
        size_t src = 128;
        for (uint32_t m = 0; m < mips; m++) {
            uint32_t mw = std::max(1u, w >> m), mh = std::max(1u, h >> m);
            size_t pitch = bc1 ? size_t(std::max(1u, (mw + 3) / 4)) * 8 : size_t(mw) * 4;
            uint32_t nrows = bc1 ? std::max(1u, (mh + 3) / 4) : mh;
            if (src + pitch * nrows > n || nrows != rows[m]) {
                up->Unmap(0, nullptr);
                return false;
            }
            for (uint32_t r = 0; r < nrows; r++)
                std::memcpy(map + fp[m].Offset + size_t(r) * fp[m].Footprint.RowPitch, b + src + r * pitch,
                            pitch);
            src += pitch * nrows;
        }
        up->Unmap(0, nullptr);
        for (uint32_t m = 0; m < mips; m++) {
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = tex.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = m;
            D3D12_TEXTURE_COPY_LOCATION from{};
            from.pResource = up.Get();
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint = fp[m];
            c.List()->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
        }
        D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COPY_DEST;
        c.Transition(tex.Get(), st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        c.Release(up);
        out = tex;
        return true;
    }

    bool Behind(ID3D12Resource*& colour, DXGI_FORMAT& cfmt, ID3D12Resource*& depth) override
    {
        if (!water_draw_ || !behind_colour_ || !water_depth_)
            return false;
        colour = behind_colour_;
        cfmt = behind_fmt_;
        depth = water_depth_.Get();
        return true;
    }

    // Mode 3 follows the level's fog (GameSigma: thickness * distance / end, flat beyond the end). The
    // reflection's uniform fog matches it at half the end: times thickness, -2 ln(1 - thickness / 2).
    float VolDensity() const
    {
        float t = std::clamp(fog_thick_, 0.01f, 1.0f);
        return -2.0f * std::log(1.0f - 0.5f * t) / t;
    }
    float VistaOpacity(float end_m, bool aerial) const
    {
        const float strength = aerial ? std::max(0.16f, vol_vista_) : vol_vista_;
        if (!strength || vol_calibrate_ || rain_forest_ || !(end_m > 0))
            return 0;
        float native = std::clamp(fog_thick_, 0.0f, 1.0f) * std::min(140.0f / end_m, 1.0f);
        float t = std::clamp((native - 0.30f) / 0.25f, 0.0f, 1.0f);
        return strength * (1.0f - t * t * (3.0f - 2.0f * t));
    }

    float VolCap(float vista) const
    { return fog_vol_cap_ ? std::lerp(std::clamp(fog_thick_, 0.0f, 1.0f), 1.0f, vista) : 0.0f; }
    float VolLayerBudget() const { return vol_calibrate_ || rain_forest_ ? 0 : vol_layer_budget_; }
    float VolTint() const
    { return vol_calibrate_ || (vol_diag_ & kFogNoTint) ? 0 : vol_tint_ * (rain_forest_ ? 0.15f : 1.0f); }
    float VolDesat() const { return vol_calibrate_ || rain_forest_ ? 0 : vol_desat_; }

    // occlusion into ao_[0], blurred across and back, then the scene colour times it; late: only where the
    // depth changed since SnapDepth (the rest was occluded before the water); true: rebind
    bool Occlude(Context& c, Target& rt, Target& ds, bool late)
    {
        if (!EnsureAo(c, rt.w, rt.h))
            return false;
        uint32_t w = rt.w, h = rt.h;
        // depth units per metre: Training's 39,475 w per metre over the 24 bit range
        constexpr float kDepthPerMetre = 39475.0f / 16777215.0f;
        float radius = ao_radius_ * kDepthPerMetre;
        c.Transition(ds.res.Get(), ds.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        c.Transition(ao_[0].Get(), ao_state_[0], D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12Resource* src[4] = {ds.res.Get(), late ? ao_depth_.Get() : nullptr, nullptr, nullptr};
        DXGI_FORMAT fmt[4] = {kDepthRead, late ? kDepthRead : kBgra, kBgra, kBgra};
        // fades out from 80 to 200 metres, into FCI's fog
        float p[12] = {1.0f / w,
                       1.0f / h,
                       tan_x_,
                       tan_y_,
                       radius,
                       ao_strength_,
                       80 * kDepthPerMetre,
                       200 * kDepthPerMetre,
                       late ? 1.0f : 0.0f};
        c.Pass(kAoHlsl, "ao", kAoFormat, Rtv(0), w, h, src, fmt, p, 12, -1);
        for (int axis = 0; axis < 2; axis++) {
            int from = axis, to = 1 - axis;
            c.Transition(ao_[from].Get(), ao_state_[from], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            c.Transition(ao_[to].Get(), ao_state_[to], D3D12_RESOURCE_STATE_RENDER_TARGET);
            ID3D12Resource* bs[4] = {ao_[from].Get(), nullptr, nullptr, nullptr};
            DXGI_FORMAT bf[4] = {kAoFormat, kBgra, kBgra, kBgra};
            float bp[8] = {axis == 0 ? 1.0f / w : 0.0f, axis == 1 ? 1.0f / h : 0.0f};
            c.Pass(kAoHlsl, "blur", kAoFormat, Rtv(to), w, h, bs, bf, bp, 8, -1);
        }
        c.Transition(ao_[0].Get(), ao_state_[0], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        ID3D12Resource* fb = c.Feedback(rt);
        if (!fb)
            return true;
        c.Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (Volume()) {   // mode 3's surfaces are already fogged: occlude their share, not the fog's light
            ID3D12Resource* vs[4] = {ds.res.Get(), vol_int_.Get(), fb, ao_[0].Get()};
            DXGI_FORMAT vf[4] = {kDepthRead, DXGI_FORMAT_R16G16B16A16_FLOAT, rt.fmt, kAoFormat};
            float vp[32] = {float(ao_mode_)};
            vp[16] = fog_wpm_frame_;
            vp[28] = kNearM;
            vp[29] = kFarM;
            vp[30] = float(kVZ);
            c.Pass(kVolHlsl, "aoapply", rt.fmt, c.View(rt), w, h, vs, vf, vp, 32, -1);
            c.Unbind();
            return true;
        }
        ID3D12Resource* as[4] = {fb, ao_[0].Get(), ds.res.Get(), nullptr};
        DXGI_FORMAT af[4] = {rt.fmt, kAoFormat, kDepthRead, kBgra};
        bool fogged = !fog_mode_ && game_fog_;   // the game's own fog, in the surfaces' colour
        float ap[12] = {float(ao_mode_),
                        0,
                        0,
                        0,
                        fog_end_w_ / 16777215.0f,
                        fogged ? fog_thick_ : 0.0f,
                        0,
                        0,
                        fog_col_[0],
                        fog_col_[1],
                        fog_col_[2],
                        0};
        c.Pass(kAoHlsl, "apply", rt.fmt, c.View(rt), w, h, as, af, ap, 12, -1);
        c.Unbind();
        return true;
    }

    // the fog register and colour; false without the register
    bool GameFog(const State& s)
    {
        fog_end_w_ = 0;
        fog_reg_ = -1;
        for (const auto& v : s.vsc)
            if (v[0] < -1e-9f && std::abs(v[1] - 1.0f) < 1e-5f && v[2] > 1000.0f
                && std::abs(v[3] - 1.0f) < 1e-5f) {
                fog_end_w_ = v[2];
                fog_thick_ = -v[0] * v[2];
                fog_reg_ = int(&v - s.vsc.data());
                break;
            }
        if (fog_end_w_ <= 0)
            return false;
        uint32_t argb = s.rs[kRsFogColor];
        fog_col_[0] = ((argb >> 16) & 255) / 255.0f;
        fog_col_[1] = ((argb >> 8) & 255) / 255.0f;
        fog_col_[2] = (argb & 255) / 255.0f;
        game_fog_ = true;
        return true;
    }

    // the fog register, the colour and the main view, from the first gated (main, fogged) draw. The
    // register is the c[k] with {x < 0, y = 1, z > 0, w = 1}: the end in w-units is z, the thickness
    // -x * z
    void CaptureFog(const State& s)
    {
        if (!GameFog(s))
            return;   // no register: the pass does nothing this frame
        const float* vm = s.transforms[kTsView].data();
        // D3D's row vectors: rows 0..2 rotate, row 3 translates; the shader takes the rows with T in .w
        for (int r = 0; r < 3; r++) {
            for (int cc = 0; cc < 3; cc++)
                view_[r * 4 + cc] = vm[r * 4 + cc];
            view_[r * 4 + 3] = vm[12 + r];
        }
        Camera(vm, cam_main_);
        Projection(s, vm);
        fog_captured_ = true;
    }

    // The sun, from a lit draw: Evolution's vertex programs light with max(dot(c186, N), c165.x) * c189, so
    // c186 is toward the sun (unit, w 1) and c189 its colour (w 1). Other programs use c186 otherwise.
    void CaptureSun(const State& s)
    {
        const auto& d = s.vsc[186];
        const auto& k = s.vsc[189];
        float n = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        if (std::abs(n - 1.0f) > 0.01f || d[3] != 1.0f || k[3] != 1.0f)
            return;
        for (int i = 0; i < 3; i++) {
            if (!(k[i] >= 0.0f && k[i] <= 4.0f))
                return;
        }
        for (int i = 0; i < 3; i++) {
            sun_dir_[i] = d[i];
            sun_col_[i] = k[i];
        }
        if (!sun_seen_)
            LOGI("fci sun: toward %.3f %.3f %.3f, colour %.3f %.3f %.3f", d[0], d[1], d[2], k[0], k[1], k[2]);
        sun_seen_ = true;
    }

    bool ShadowCurrent() const
    {
        return shadow_target_ && frame_ - shadow_frame_ <= 1
               && shadow_revision_ == shadow_target_->depth_revision;
    }

    bool CaptureFogSun(Context& c, const State& s)
    {
        if (!s.ps || !(s.vs_handle & 1))
            return false;
        const auto& direction = s.vsc[186];
        const auto& color = s.vsc[189];
        const auto& dx = s.vsc[161];
        const auto& dy = s.vsc[162];
        const auto& dz = s.vsc[163];
        const auto& w = s.vsc[164];
        if (w != std::array<float, 4>{0, 0, 0, 1} || direction[3] != 1 || color[3] != 1)
            return false;
        auto dot3 = [](const auto& a, const auto& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
        float x2 = dot3(dx, dx), y2 = dot3(dy, dy), z2 = dot3(dz, dz), n2 = dot3(direction, direction);
        if (!(x2 > 0 && y2 > 0 && z2 > 0 && n2 > 0.98f && n2 < 1.02f
              && dot3(direction, dz) < -0.98f * std::sqrt(n2 * z2)
              && std::abs(dot3(dx, dy)) < 0.02f * std::sqrt(x2 * y2)
              && std::abs(dot3(dx, dz)) < 0.02f * std::sqrt(x2 * z2)
              && std::abs(dot3(dy, dz)) < 0.02f * std::sqrt(y2 * z2) && std::isfinite(dx[3])
              && std::isfinite(dy[3]) && std::isfinite(dz[3])))
            return false;
        for (int i = 0; i < 3; i++) {
            if (!(color[i] >= 0 && color[i] <= 4))
                return false;
        }

        Target* target = nullptr;
        for (int stage = 0; stage < 4; stage++) {
            uint32_t mode = (s.rs[gpu::kRsPsTextureModes] >> (stage * 5)) & 0x1F;
            if (mode < 1 || mode > 3 || !s.textures[stage])
                continue;
            gpu::TextureDesc d;
            if (!gpu::Describe(s.textures[stage], d) || d.width != d.height || d.width < kShadowMin
                || (d.format != 0x2C && d.format != 0x30))
                continue;
            Target* bound = c.FindDepthTexture(d, stage);
            if (!bound || !bound->depth_revision)
                continue;
            if (target && target != bound)
                return false;
            target = bound;
        }
        if (!target)
            return false;
        shadow_target_ = target;
        shadow_frame_ = frame_;
        shadow_revision_ = target->depth_revision;
        for (int i = 0; i < 4; i++)
            std::copy_n(s.vsc[161 + i].data(), 4, shadow_mtx_ + i * 4);
        std::copy_n(direction.data(), 3, volume_sun_dir_);
        std::copy_n(color.data(), 3, shadow_sun_color_);
        return true;
    }

    // the reflection camera, from a fogged W-buffered draw on the other target (the water reflection)
    void CaptureRefl(const State& s)
    {
        const float* vm = s.transforms[kTsView].data();
        Camera(vm, cam_refl_);
        refl_captured_ = true;
        // its own w units per metre (Projection()'s pw), for mode 3's reflection fog
        const auto& r = s.vsc[170];
        float pw = std::abs(vm[2] * r[0] + vm[6] * r[1] + vm[10] * r[2]);
        refl_wpm_ = pw > 1 ? pw : 0;
    }

    // The projection the vertex programs use: Evolution's view-projection columns in c167-c170 (hardware
    // order) times the view's inverse. The fixed function projection is a stand-in there (1, 1, 1, 0).
    // Gives the tangents, the W units per metre and which way view space faces; else the defaults.
    void Projection(const State& s, const float* vm)
    { Projection(s, vm, fog_tan_x_, fog_tan_y_, fog_zsign_, fog_wpm_frame_); }

    bool Projection(const State& s, const float* vm, float& tan_x, float& tan_y, float& zsign,
                    float& wpm) const
    {
        const auto& c = s.vsc;
        float m[3][4];   // view-space columns x, y, w of the clip transform: P = V^-1 M, rows 0..2 of V^-1
        for (int col = 0, reg = 0; col < 3; col++, reg = col == 2 ? 3 : col) {
            const auto& r = c[167 + reg];
            for (int i = 0; i < 3; i++)   // V^-1's rotation is R^T: P[i][col] = sum_j R[j][i] M[j][col]
                m[col][i] = vm[i] * r[0] + vm[4 + i] * r[1] + vm[8 + i] * r[2];
            m[col][3] = r[3];
        }
        float px = m[0][0], py = m[1][1], pw = m[2][2];   // x from view x, y from view y, w from view z
        bool ok = std::abs(px) > 1 && std::abs(py) > 1 && std::abs(pw) > 1
                  && std::abs(m[0][1]) < 1e-3f * std::abs(px) && std::abs(m[1][0]) < 1e-3f * std::abs(py)
                  && std::abs(m[2][0]) < 1e-3f * std::abs(pw);
        if (!ok) {
            tan_x = tan_x_, tan_y = tan_y_, zsign = 1, wpm = fog_wpm_;
            return false;
        }
        tan_x = std::abs(pw / px);
        tan_y = std::abs(pw / py);
        zsign = pw < 0 ? -1.0f : 1.0f;   // w = pw * view z: forward is -z when pw < 0
        wpm = std::abs(pw);
        return true;
    }

    void CaptureShaftCamera(const State& s)
    {
        const float* vm = s.transforms[kTsView].data();
        if (!std::all_of(vm, vm + 16, [](float v) { return std::isfinite(v); })
            || !Projection(s, vm, shaft_lens_[0], shaft_lens_[1], shaft_lens_[2], shaft_lens_[3])
            || !std::all_of(std::begin(shaft_lens_), std::end(shaft_lens_),
                            [](float v) { return std::isfinite(v); }))
            return;
        for (int r = 0; r < 3; ++r) {
            std::copy_n(vm + r * 4, 3, shaft_view_matrix_ + r * 4);
            shaft_view_matrix_[r * 4 + 3] = vm[12 + r];
        }
        Camera(vm, shaft_position_);
        shaft_camera_ = true;
    }

    // The debug shadow volume (RECOMP_FCI_XBR_SHADOW_VOLUME): the box the sun shadow map covers, after the
    // prototype's r_sunshadow_drawvolume wireframe. The main view, once a frame from the first main fogged draw.
    void CaptureBox(const State& s)
    {
        const float* vm = s.transforms[kTsView].data();
        std::copy(vm, vm + 16, box_view_);
        float wpm;
        Projection(s, vm, box_tan_x_, box_tan_y_, box_zsign_, wpm);
        box_frame_ = frame_;
    }

    // The box's 12 edges in pixels of a w x h picture, clipped at the camera; the count drawn. Shadow texel
    // s.xyz = R P + t (c161-c163, no divide: Shad() in kVolHlsl), corners at x 0..map width, y 0..height, z 0..65535.
    int BoxEdges(uint32_t w, uint32_t h, float seg[12][4], float col[12][3]) const
    {
        const float* a = shadow_mtx_;
        float det = a[0] * (a[5] * a[10] - a[6] * a[9]) - a[1] * (a[4] * a[10] - a[6] * a[8])
                    + a[2] * (a[4] * a[9] - a[5] * a[8]);
        if (!(std::abs(det) > 1e-12f))
            return 0;
        float inv[9] = {(a[5] * a[10] - a[6] * a[9]) / det, (a[2] * a[9] - a[1] * a[10]) / det,
                        (a[1] * a[6] - a[2] * a[5]) / det,  (a[6] * a[8] - a[4] * a[10]) / det,
                        (a[0] * a[10] - a[2] * a[8]) / det, (a[2] * a[4] - a[0] * a[6]) / det,
                        (a[4] * a[9] - a[5] * a[8]) / det,  (a[1] * a[8] - a[0] * a[9]) / det,
                        (a[0] * a[5] - a[1] * a[4]) / det};
        float span[3] = {float(shadow_target_->gw), float(shadow_target_->gh), 65535.0f};
        float v[8][3];   // the corners in view space; bit 0 x, bit 1 y, bit 2 z (0: one end of the box)
        for (int k = 0; k < 8; k++) {
            float d[3], p[3];
            for (int i = 0; i < 3; i++)
                d[i] = ((k >> i) & 1 ? span[i] : 0.0f) - a[i * 4 + 3];
            for (int i = 0; i < 3; i++)
                p[i] = inv[i * 3] * d[0] + inv[i * 3 + 1] * d[1] + inv[i * 3 + 2] * d[2];
            for (int j = 0; j < 3; j++)
                v[k][j] = p[0] * box_view_[j] + p[1] * box_view_[4 + j] + p[2] * box_view_[8 + j]
                          + box_view_[12 + j];
        }
        int n = 0;
        for (int k = 0; k < 8; k++)
            for (int bit = 0; bit < 3; bit++) {
                int m = k | (1 << bit);
                if (m == k)
                    continue;
                float p0[3], p1[3];
                std::copy(v[k], v[k] + 3, p0);
                std::copy(v[m], v[m] + 3, p1);
                float f0 = p0[2] * box_zsign_, f1 = p1[2] * box_zsign_;   // forward depth
                constexpr float kNear = 0.1f;
                if (f0 < kNear && f1 < kNear)
                    continue;
                if (f0 < kNear || f1 < kNear) {   // cut at the near plane
                    float t = (kNear - f0) / (f1 - f0);
                    float* q = f0 < kNear ? p0 : p1;
                    for (int j = 0; j < 3; j++)
                        q[j] = v[k][j] + (v[m][j] - v[k][j]) * t;
                }
                for (float* q : {p0, p1}) {
                    float f = q[2] * box_zsign_;
                    float x = q[0] / (f * box_tan_x_), y = q[1] / (f * box_tan_y_);
                    q[0] = std::clamp((x * 0.5f + 0.5f) * w, -1e5f, 1e5f);
                    q[1] = std::clamp((0.5f - y * 0.5f) * h, -1e5f, 1e5f);
                }
                seg[n][0] = p0[0], seg[n][1] = p0[1], seg[n][2] = p1[0], seg[n][3] = p1[1];
                // as the prototype: the ends red and blue, the edges along the light white
                bool along = bit == 2, far_end = (k >> 2) & 1;
                col[n][0] = along || !far_end ? 1.0f : 0.2f;
                col[n][1] = along ? 1.0f : 0.2f;
                col[n][2] = along || far_end ? 1.0f : 0.2f;
                n++;
            }
        return n;
    }

    // a view's camera in the world: -T R^T, T the translation row, R the rotation rows
    static void Camera(const float* vm, float out[3])
    {
        for (int r = 0; r < 3; r++)
            out[r] = -(vm[12] * vm[r * 4] + vm[13] * vm[r * 4 + 1] + vm[14] * vm[r * 4 + 2]);
    }

    // the water height: the two cameras' mean, held when the reflection is skipped
    void WaterHeight()
    {
        if (refl_captured_) {
            water_h_ = (cam_main_[2] + cam_refl_[2]) * 0.5f;
            water_seen_ = water_height_valid_ = true;
        } else if (!water_seen_) {
            water_h_ = cam_main_[2];
            water_seen_ = true;
        }
    }

    // the post-pass fog: one full-screen pass over the scene, composited in place with c.Feedback
    // vol: mode 3, the ring and glow as here, then the volume's composite (Volfog) in place of the fog
    bool Fog(Context& c, Target& rt, Target& ds, bool vol = false)
    {
        const bool composite = !vol || vol_view_ || !fog_lookup_ || vol_splitscreen_;
        if (!composite && VolTint() == 0) {
            fog_done_ = true;
            return false;
        }
        WaterHeight();
        float hw = water_h_;
        float h0 = fog_base_ >= 0 ? fog_base_ : hw;
        // the base density: 3 optical depths over the game's fog end, in metres
        float end_m = fog_end_w_ / fog_wpm_frame_;
        float s0 = end_m > 0 ? 3.0f / end_m : 0.0f;
        // the ground layer (Far Cry 1's FogVolume as a layer over h0): 3 optical depths over its visibility
        float layer_s = fog_layer_ > 0 && fog_layer_vis_ > 0 ? 3.0f / fog_layer_vis_ : 0.0f;
        float soft = std::clamp(fog_layer_soft_, 0.1f, std::max(0.1f, fog_layer_));
        float scale = std::max(1.0f, fog_noise_scale_);
        float secs = float(GetTickCount64() % 3600000) * 0.001f;   // the noise drift; wraps hourly
        float sun = sun_seen_ ? fog_sun_ : 0.0f;
        float p[56] = {1.0f / rt.w,
                       1.0f / rt.h,
                       fog_tan_x_,
                       fog_tan_y_,
                       s0,
                       fog_floor_,
                       fog_height_,
                       h0,
                       sun_dir_[0],
                       sun_dir_[1],
                       sun_dir_[2],
                       sun,
                       fog_col_[0],
                       fog_col_[1],
                       fog_col_[2],
                       fog_wpm_frame_,
                       view_[0],
                       view_[1],
                       view_[2],
                       view_[3],
                       view_[4],
                       view_[5],
                       view_[6],
                       view_[7],
                       view_[8],
                       view_[9],
                       view_[10],
                       view_[11],
                       fog_thick_,
                       fog_sky_,
                       float(fog_mode_),
                       hw,
                       fog_zsign_,
                       0,
                       0,
                       0,
                       layer_s,
                       h0 + fog_layer_,
                       soft,
                       secs,
                       fog_noise_,
                       scale,
                       fog_far_,
                       0,
                       sun_col_[0],
                       sun_col_[1],
                       sun_col_[2],
                       fog_tint_,
                       fog_steps_,
                       fog_march_,
                       fog_cap_,
                       0,
                       fog_glow_,
                       fog_wisp_,
                       fog_wisp_size_,
                       fog_desat_};
        c.Transition(ds.res.Get(), ds.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        ID3D12Resource* fb = c.Feedback(rt);
        fog_done_ = true;
        if (!fb)
            return true;
        if (vol && (VolTint() == 0 || vol_view_))
            return Volfog(c, rt, ds, fb);
        bool fresh = !ring_;
        if (!EnsureTexture(c, ring_, ring_state_, 64, 1, kBgra, 3))
            return true;
        uint32_t gw = (rt.w + 7) / 8, gh = (rt.h + 7) / 8;   // the glow, an eighth of the scene
        if (!vol && fog_glow_ > 0
            && (!EnsureTexture(c, glow_[0], glow_state_[0], gw, gh, kBgra, 4)
                || !EnsureTexture(c, glow_[1], glow_state_[1], gw, gh, kBgra, 5)))
            return true;
        // the sky's horizon colours: seeded with the fog colour, then a running mean of what is visible
        ID3D12Resource* fs[4] = {ds.res.Get(), fb, nullptr, nullptr};
        DXGI_FORMAT ff[4] = {kDepthRead, rt.fmt, kBgra, kBgra};
        c.Transition(ring_.Get(), ring_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (fresh)
            c.Pass(kFogHlsl, "ringinit", kBgra, Rtv(3), 64, 1, fs, ff, p, 56, -1);
        c.Pass(kFogHlsl, "ringp", kBgra, Rtv(3), 64, 1, fs, ff, p, 56, 0.1f);
        c.Transition(ring_.Get(), ring_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        if (!vol && fog_glow_ > 0) {   // the height-fog pass scatters the bright parts
            ID3D12Resource* gs[4] = {nullptr, fb, nullptr, nullptr};
            DXGI_FORMAT gf[4] = {kBgra, rt.fmt, kBgra, kBgra};
            c.Transition(glow_[0].Get(), glow_state_[0], D3D12_RESOURCE_STATE_RENDER_TARGET);
            c.Pass(kFogHlsl, "glowdown", kBgra, Rtv(4), gw, gh, gs, gf, p, 56, -1);
            for (int axis = 0; axis < 2; axis++) {
                int from = axis, to = 1 - axis;
                p[48 + 3] = float(axis);   // p12.w: across, then down
                c.Transition(glow_[from].Get(), glow_state_[from],
                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                c.Transition(glow_[to].Get(), glow_state_[to], D3D12_RESOURCE_STATE_RENDER_TARGET);
                ID3D12Resource* bs[4] = {nullptr, glow_[from].Get(), nullptr, nullptr};
                DXGI_FORMAT bf[4] = {kBgra, kBgra, kBgra, kBgra};
                c.Pass(kFogHlsl, "glowblur", kBgra, Rtv(to), gw, gh, bs, bf, p, 56, -1);
            }
            c.Transition(glow_[0].Get(), glow_state_[0], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        if (vol) {
            if (composite)
                return Volfog(c, rt, ds, fb);
            c.Unbind();
            return true;
        }
        c.Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        fs[2] = ring_.Get();
        if (fog_glow_ > 0)
            fs[3] = glow_[0].Get();
        c.Pass(kFogHlsl, "fog", rt.fmt, c.View(rt), rt.w, rt.h, fs, ff, p, 56, -1);
        c.Unbind();
        if (!fog_logged_) {
            fog_logged_ = true;
            LOGI("fci fog: end_w %.0f, thickness %.3f, colour %02X%02X%02X, h0 %.1f, camera %.1f, "
                 "water %.1f, sun %d (%.3f %.3f %.3f) colour %.3f %.3f %.3f",
                 fog_end_w_, fog_thick_, int(fog_col_[0] * 255), int(fog_col_[1] * 255),
                 int(fog_col_[2] * 255), h0, cam_main_[2], hw, int(sun_seen_), sun_dir_[0], sun_dir_[1],
                 sun_dir_[2], sun_col_[0], sun_col_[1], sun_col_[2]);
        }
        return true;
    }

    bool EnsureVolumes(Context& c)
    {
        if (vols_ready_)
            return true;
        if (!EnsureHeap(c))
            return false;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        rd.Width = kVX;
        rd.Height = kVY;
        rd.DepthOrArraySize = kVZ;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        rd.SampleDesc.Count = 1;
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{rd.Format};
        vol_compute_ = SUCCEEDED(c.Device()->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support,
                                                                 sizeof(support)))
                       && (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
        for (int i = 0; i < 3; i++) {
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            if (i == 2 && vol_compute_)
                rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource>& v = i == 0 ? vol_a_ : (i == 1 ? vol_b_ : vol_int_);
            auto allocate = [&] {
                return SUCCEEDED(c.Device()->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                                     D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                                     IID_PPV_ARGS(&v)));
            };
            if (!allocate()) {
                if (i != 2 || !vol_compute_)
                    return false;
                vol_compute_ = false;
                rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                if (!allocate())
                    return false;
            }
            for (int k = 0; k < kVZ; k++) {
                D3D12_RENDER_TARGET_VIEW_DESC rv{};
                rv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
                rv.Texture3D.MipSlice = 0;
                rv.Texture3D.FirstWSlice = k;
                rv.Texture3D.WSize = 1;
                c.Device()->CreateRenderTargetView(v.Get(), &rv, Rtv(6 + i * kVZ + k));
            }
        }
        vol_a_state_ = D3D12_RESOURCE_STATE_COMMON;
        vol_b_state_ = D3D12_RESOURCE_STATE_COMMON;
        vol_int_state_ = D3D12_RESOURCE_STATE_COMMON;
        vols_ready_ = true;
        return true;
    }

    bool Volume(Context& c)
    {
        if (!EnsureVolumes(c))
            return false;
        bool paired = ShadowCurrent();
        bool late_direct = shaft_scene_ && shaft_camera_ && !vol_splitscreen_
                           && (!shaft_water_seen_ || shaft_position_[2] >= shaft_water_height_);
        bool directional = !late_direct && !vol_calibrate_ && !(vol_diag_ & kFogNoSun);
        bool shadow = paired && directional;
        if (shadow) {
            for (int i = 0; i < 3; ++i)
                volume_sun_color_[i] = std::lerp(volume_sun_color_[i], shadow_sun_color_[i],
                                                 shadow_fade_ > 0 ? 0.35f : 1.0f);
            shadow_fade_ = std::min(1.0f, shadow_fade_ + 0.25f);
            shadow_decay_ = 4;
        } else {
            shadow_fade_ = 0;
            shadow_decay_ = std::max(0, shadow_decay_ - 1);
        }
        // which accumulated volume this frame: ping-pong A/B
        bool use_a = (vol_frame_ >= 0 && vol_frame_ % 2 == 0);
        ComPtr<ID3D12Resource>& cur = use_a ? vol_a_ : vol_b_;
        ComPtr<ID3D12Resource>& hist = use_a ? vol_b_ : vol_a_;
        D3D12_RESOURCE_STATES& cur_st = use_a ? vol_a_state_ : vol_b_state_;
        D3D12_RESOURCE_STATES& hist_st = use_a ? vol_b_state_ : vol_a_state_;
        bool medium = vol_medium_ && !vol_calibrate_ && (!water_height_valid_ || cam_main_[2] >= water_h_);
        bool suspended = medium && (rain_forest_ || vol_medium_ == 2);
        bool aerial = medium && !suspended;
        int medium_profile = suspended ? 1 : (aerial ? 2 : 0);
        bool prototype = medium_profile != 0;
        float p[100] = {};
        p[96] = vol_view_ >= 5 ? float(vol_view_) : 0.0f;
        // p[0]: tx, ty, tanx, tany
        p[0] = 1.0f / kVX;
        p[1] = 1.0f / kVY;
        p[2] = fog_tan_x_;
        p[3] = fog_tan_y_;
        // p[1..3]: view rows
        for (int i = 0; i < 12; i++)
            p[4 + i] = view_[i];
        // p[4]: s0, thick, wpm, zsign
        float end_m = fog_end_w_ / fog_wpm_frame_;
        p[16] = end_m;
        p[17] = fog_thick_;
        p[18] = fog_wpm_frame_;
        p[19] = fog_zsign_;
        // p[5]: sdir, sun_str
        std::copy_n(volume_sun_dir_, 3, p + 20);
        const float sun_profile = suspended ? 0.75f : (rain_forest_ ? 0.35f : 1.0f);
        p[23] = std::max(0.0f, fog_sun_) * vol_sun_gain_ * shadow_fade_ * sun_profile;
        // p[6]: scol, tint
        std::copy_n(volume_sun_color_, 3, p + 24);
        p[27] = VolTint();
        // p[7]: dk, dxk, volw, volh (set per-slice below)
        p[30] = kVX;
        p[31] = kVY;
        // p[8]: vold, time, near, far
        double game_time = fci_game_clock();
        float secs = std::isfinite(game_time) && game_time >= 0 ? float(game_time) : 0.0f;
        p[32] = float(kVZ);
        p[33] = prototype && !vol_medium_motion_ ? 0.0f : secs;
        p[34] = kNearM;
        p[35] = kFarM;
        // p[9]: shadow guest/host size
        if (shadow) {
            p[36] = float(shadow_target_->gw);
            p[37] = float(shadow_target_->gh);
            p[38] = float(shadow_target_->w);
            p[39] = float(shadow_target_->h);
            for (int i = 0; i < 16; i++)
                p[40 + i] = shadow_mtx_[i];
        }
        // p[14..17]: last view rows (for reprojection)
        for (int i = 0; i < 12; i++)
            p[56 + i] = last_view_[i];
        // p[18]: last_tanx, last_tany, last_zsign, have_history
        p[72] = last_tan_x_;
        p[73] = last_tan_y_;
        p[74] = last_zsign_;
        // Compare camera positions in world space before using history for this frame.
        float dx = cam_main_[0] - last_cam_[0], dy = cam_main_[1] - last_cam_[1];
        float dz = cam_main_[2] - last_cam_[2];
        float facing = view_[2] * last_view_[2] + view_[6] * last_view_[6] + view_[10] * last_view_[10];
        bool continuous
                = vol_built_frame_ + 1 == frame_ && dx * dx + dy * dy + dz * dz < 25.0f && facing > 0.90f;
        bool reproject = have_history_ && continuous && last_medium_profile_ == medium_profile
                         && (!prototype || vol_medium_motion_) && vol_view_ != 5;
        p[75] = reproject && !(vol_diag_ & kFogNoHistory) ? 1.0f : 0.0f;
        // p[19]: h0, H, floor, 0
        float hw = water_h_;
        float h0 = fog_base_ >= 0 ? fog_base_ : hw;
        p[76] = h0;
        p[77] = fog_height_;
        p[78] = fog_floor_;
        p[79] = h0 + fog_ceil_;
        // p[20]: layer_s, top, soft, 0
        float layer_s = fog_layer_ > 0 && fog_layer_vis_ > 0 ? 3.0f / fog_layer_vis_ : 0.0f;
        float soft = std::clamp(fog_layer_soft_, 0.1f, std::max(0.1f, fog_layer_));
        p[80] = layer_s;
        p[81] = h0 + fog_layer_;
        p[82] = soft;
        p[83] = VolLayerBudget();
        // p[21]: nscale, noise, height mix, missing shadow
        p[84] = std::max(1.0f, fog_noise_scale_);
        p[85] = fog_noise_;
        p[86] = vol_calibrate_ || prototype ? 0.0f : vol_height_mix_ * (rain_forest_ ? 0.25f : 1.0f);
        p[87] = !shadow && directional && shadow_decay_ ? 1.0f : 0.0f;
        // the jitter: Halton bases 2, 3, 5 over 16 frames
        auto halton = [](int i, int b) {
            float f = 1, r = 0;
            for (; i > 0; i /= b)
                f /= b, r += f * (i % b);
            return r;
        };
        int hi = int(vol_frame_ & 15) + 1;
        p[92] = float(medium_profile);
        bool jitter = reproject && !(vol_diag_ & kFogFixedJitter);
        p[93] = jitter ? halton(hi, 2) : 0.5f;
        p[94] = jitter ? halton(hi, 3) : 0.5f;
        p[95] = jitter ? halton(hi, 5) : 0.5f;
        // p[22]: fog colour and optional distance-layer optical depth
        float vista = suspended ? 0.0f : VistaOpacity(end_m, aerial);
        p[91] = -std::log1p(-vista);
        p[88] = fog_col_[0];
        p[89] = fog_col_[1];
        p[90] = fog_col_[2];
        if (vol_diag_ & kFogTrace) {
            LOGI("fci fogtrace: frame=%llu reg=%d end=%.2f thick=%.3f wpm=%.0f tan=%.3f,%.3f zsign=%.0f "
                 "color=%.3f,%.3f,%.3f h0=%.2f vista=%.3f history=%.0f jitter=%.3f,%.3f,%.3f "
                 "sun=%.3f,%.3f,%.3f gain=%.3f rgb=%.3f,%.3f,%.3f shadow=%08x age=%llu revision=%llu "
                 "matrix=%016llx medium=%.0f",
                 static_cast<unsigned long long>(frame_), fog_reg_, end_m, fog_thick_, fog_wpm_frame_,
                 fog_tan_x_, fog_tan_y_, fog_zsign_, fog_col_[0], fog_col_[1], fog_col_[2], h0, vista, p[75],
                 p[93], p[94], p[95], p[20], p[21], p[22], p[23], p[24], p[25], p[26],
                 paired ? shadow_target_->data : 0u,
                 paired ? static_cast<unsigned long long>(frame_ - shadow_frame_) : 0ull,
                 paired ? static_cast<unsigned long long>(shadow_revision_) : 0ull,
                 paired ? static_cast<unsigned long long>(gpu::Hash(shadow_mtx_, sizeof shadow_mtx_)) : 0ull,
                 p[92]);
        }
        // inject per slice
        c.Transition(hist.Get(), hist_st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        hist_st = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (shadow)
            c.Transition(shadow_target_->res.Get(), shadow_target_->state,
                         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        if (ring_)   // made by the first Fog(); until then FogCol reads a null view (no tint)
            c.Transition(ring_.Get(), ring_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        float ratio = kFarM / kNearM;
        float step = powf(ratio, 1.0f / kVZ);
        c.Transition(cur.Get(), cur_st, D3D12_RESOURCE_STATE_RENDER_TARGET);
        for (int k = 0; k < kVZ; k++) {
            float dk = kNearM * powf(ratio, float(k) / kVZ);
            float dxk = kNearM * powf(ratio, float(k + 1) / kVZ) - dk;
            p[28] = dk;
            p[29] = dxk;
            ID3D12Resource* is[4]
                    = {shadow ? shadow_target_->res.Get() : nullptr, hist.Get(), ring_.Get(), nullptr};
            DXGI_FORMAT ifm[4] = {shadow ? kDepthRead : DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                  kBgra, kBgra};
            if (!c.Pass(kVolHlsl, "inject", DXGI_FORMAT_R16G16B16A16_FLOAT, Rtv(6 + (use_a ? 0 : kVZ) + k),
                        kVX, kVY, is, ifm, p, 100, -1))
                return false;
        }
        float ip[4] = {0, kNearM, step, VolCap(vista)};
        if (vol_compute_) {
            c.Transition(cur.Get(), cur_st, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            c.Transition(vol_int_.Get(), vol_int_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            vol_compute_ = c.DispatchVolume(kVolHlsl, "integrate_columns", *cur.Get(), *vol_int_.Get(), ip);
        }
        c.Transition(cur.Get(), cur_st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        if (!vol_compute_) {
            // The slice integrator also works without typed UAV stores for this format.
            c.Transition(vol_int_.Get(), vol_int_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
            ID3D12Resource* its[4] = {nullptr, cur.Get(), nullptr, nullptr};
            DXGI_FORMAT itfm[4] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_UNKNOWN,
                                   DXGI_FORMAT_UNKNOWN};
            for (int k = 0; k < kVZ; k++) {
                ip[0] = float(k);
                if (!c.Pass(kVolHlsl, "integ", DXGI_FORMAT_R16G16B16A16_FLOAT, Rtv(6 + 2 * kVZ + k), kVX, kVY,
                            its, itfm, ip, 4, -1))
                    return false;
            }
        }
        c.Transition(vol_int_.Get(), vol_int_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        vol_frame_++;
        last_medium_profile_ = medium_profile;
        std::copy_n(view_, 12, last_view_);
        std::copy_n(cam_main_, 3, last_cam_);
        last_tan_x_ = fog_tan_x_;
        last_tan_y_ = fog_tan_y_;
        last_zsign_ = fog_zsign_;
        have_history_ = true;
        vol_built_frame_ = frame_;
        c.Unbind();
        if (!vol_logged_) {
            vol_logged_ = true;
            LOGI("fci volfog: %dx%dx%d, d %.1f-%.0f m, shadow %d, %s integration", kVX, kVY, kVZ, kNearM,
                 kFarM, int(shadow), vol_compute_ ? "column" : "slice");
        }
        return true;
    }

    bool BuildWideShaftMap(Context& c, Target& depth, float (&p)[64])
    {
        constexpr uint32_t kSide = 512;
        constexpr float kWidth = 110.0f;
        if (!shaft_wide_) {
            D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D,
                                     0,
                                     kSide,
                                     kSide,
                                     1,
                                     1,
                                     DXGI_FORMAT_R32_UINT,
                                     {1, 0},
                                     D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
            shaft_wide_state_ = D3D12_RESOURCE_STATE_COMMON;
            if (FAILED(c.Device()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                           shaft_wide_state_, nullptr,
                                                           IID_PPV_ARGS(&shaft_wide_))))
                return false;
        }
        // Match the title's light axes and snap the wider grid to its world-space texels.
        for (int axis = 0; axis < 2; ++axis) {
            const float* row = shadow_mtx_ + 4 * axis;
            const float center = row[0] * shaft_position_[0] + row[1] * shaft_position_[1]
                                 + row[2] * shaft_position_[2] + row[3];
            const float extent = std::hypot(row[0], row[1], row[2]) * kWidth;
            if (!(extent > 0) || !std::isfinite(extent) || !std::isfinite(center))
                return false;
            float snap = extent / kSide;
            p[56 + axis] = std::round(center / snap) * snap;
            p[58 + axis] = extent;
        }
        p[60] = float(kSide);
        p[61] = 0.55f * std::hypot(shadow_mtx_[8], shadow_mtx_[9], shadow_mtx_[10]);
        c.Transition(depth.res.Get(), depth.state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        c.Transition(shaft_wide_.Get(), shaft_wide_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        bool ready = c.DispatchFogShadow(kVolHlsl, *depth.res.Get(), kDepthRead, *shaft_wide_.Get(), p, 64);
        if (ready)
            c.Transition(shaft_wide_.Get(), shaft_wide_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        else
            p[60] = 0;
        return ready;
    }

    bool SunShafts(Context& c, Target& rt, Target& ds)
    {
        shaft_done_ = true;
        if (refl_captured_ && std::abs(shaft_position_[0] - cam_refl_[0]) < 1
            && std::abs(shaft_position_[1] - cam_refl_[1]) < 1) {
            shaft_water_height_ = (shaft_position_[2] + cam_refl_[2]) * 0.5f;
            shaft_water_seen_ = true;
        }
        if (shaft_water_seen_ && shaft_position_[2] < shaft_water_height_) {
            LOG_FIRST(1, "fci fogshaft: skipped below the reflected water plane");
            return false;
        }
        bool paired = ShadowCurrent() && shadow_target_ != &ds;
        if (paired && !shaft_logged_) {
            shaft_logged_ = true;
            LOGI("fci fogshaft: validated map in %s (%ux%u, main_pair=%d)", level_.c_str(), shadow_target_->w,
                 shadow_target_->h, int(shaft_main_shadow_));
        }
        if (vol_diag_ & kFogTrace) {
            LOGI("fci fogshaft: frame=%llu level=%s coverage_input=%d main_pair=%d age=%llu "
                 "depth_revision=%llu",
                 static_cast<unsigned long long>(frame_), level_.c_str(), int(paired),
                 int(shaft_main_shadow_),
                 paired ? static_cast<unsigned long long>(frame_ - shadow_frame_) : 0ull,
                 paired ? static_cast<unsigned long long>(shadow_revision_) : 0ull);
        }
        if (!paired && !shaft_view_) {
            LOG_FIRST(1, "fci fogshaft: no validated shadow map at the scene boundary");
            return false;
        }
        constexpr DXGI_FORMAT kShaftFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
        uint32_t w = uint32_t(std::ceil(rt.w * shaft_resolution_));
        uint32_t h = uint32_t(std::ceil(rt.h * shaft_resolution_));
        if (!EnsureTexture(c, shaft_light_, shaft_state_, w, h, kShaftFormat, kShaftSlot))
            return false;
        float p[64] = {};
        p[0] = float(rt.w);
        p[1] = float(rt.h);
        p[2] = shaft_lens_[0];
        p[3] = shaft_lens_[1];
        std::copy_n(shaft_view_matrix_, 12, p + 4);
        p[18] = shaft_lens_[3];
        p[19] = shaft_lens_[2];
        std::copy_n(volume_sun_dir_, 3, p + 20);
        p[23] = shaft_gain_;
        std::copy_n(shadow_sun_color_, 3, p + 24);
        p[27] = fog_base_ >= 0 ? fog_base_ : (shaft_water_seen_ ? shaft_water_height_ : shaft_position_[2]);
        p[28] = float(shaft_view_);
        p[32] = float(w);
        p[33] = float(h);
        if (paired) {
            p[36] = float(shadow_target_->gw);
            p[37] = float(shadow_target_->gh);
            p[38] = float(shadow_target_->w);
            p[39] = float(shadow_target_->h);
            std::copy_n(shadow_mtx_, 16, p + 40);
            c.Transition(shadow_target_->res.Get(), shadow_target_->state,
                         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        bool wide = paired && shaft_wide_enabled_ && BuildWideShaftMap(c, ds, p);
        if (paired && shaft_wide_enabled_ && !wide)
            LOG_FIRST(1, "fci fogshaft: wide caster map failed, using native coverage");
        c.Transition(ds.res.Get(), ds.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        c.Transition(shaft_light_.Get(), shaft_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12Resource* sources[4] = {ds.res.Get(), nullptr, wide ? shaft_wide_.Get() : nullptr,
                                      paired ? shadow_target_->res.Get() : nullptr};
        DXGI_FORMAT formats[4]
                = {kDepthRead, DXGI_FORMAT_UNKNOWN, wide ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_UNKNOWN,
                   paired ? kDepthRead : DXGI_FORMAT_UNKNOWN};
        if (!c.Pass(kVolHlsl, "shaft_march", kShaftFormat, Rtv(kShaftSlot), w, h, sources, formats, p, 64,
                    -1)) {
            LOG_FIRST(1, "fci fogshaft: shaft march failed");
            c.Unbind();
            return true;
        }
        c.CaptureRgba16f(*shaft_light_.Get(), shaft_state_, "shaft_raw");
        c.Capture(rt, "shaft_scene_before", rt.range, true);
        ID3D12Resource* scene = c.Feedback(rt);
        if (!scene)
            LOG_FIRST(1, "fci fogshaft: scene copy failed");
        else {
            c.Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            c.Transition(shaft_light_.Get(), shaft_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            sources[2] = scene;
            formats[2] = rt.fmt;
            sources[3] = shaft_light_.Get();
            formats[3] = kShaftFormat;
            if (c.Pass(kVolHlsl, "shaft_apply", rt.fmt, c.View(rt), rt.w, rt.h, sources, formats, p, 64,
                       -1)) {
                c.Capture(rt, "shaft_scene_after", rt.range, true);
                shaft_composite_ = true;
            } else
                LOG_FIRST(1, "fci fogshaft: shaft resolve failed");
        }
        if (c.Capturing()) {
            p[29] = 1.0f;
            sources[2] = wide ? shaft_wide_.Get() : nullptr;
            formats[2] = wide ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_UNKNOWN;
            sources[3] = paired ? shadow_target_->res.Get() : nullptr;
            formats[3] = paired ? kDepthRead : DXGI_FORMAT_UNKNOWN;
            c.Transition(shaft_light_.Get(), shaft_state_, D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (c.Pass(kVolHlsl, "shaft_march", kShaftFormat, Rtv(kShaftSlot), w, h, sources, formats, p, 64,
                       -1))
                c.CaptureRgba16f(*shaft_light_.Get(), shaft_state_, "shaft_maps");
            else
                LOG_FIRST(1, "fci fogshaft: map contribution capture failed");
        }
        c.Unbind();
        return true;
    }

    bool Volfog(Context& c, Target& rt, Target& ds, ID3D12Resource* scene)
    {
        float p[36] = {};
        p[0] = float(vol_view_);
        p[16] = fog_wpm_frame_;
        p[17] = fog_end_w_ / fog_wpm_frame_;
        p[28] = kNearM;
        p[29] = kFarM;
        p[30] = float(kVZ);
        p[35] = VolDesat();
        c.Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        bool raw = vol_view_ == 4 || vol_view_ == 5;
        ID3D12Resource* volume = raw ? ((vol_frame_ & 1) ? vol_a_.Get() : vol_b_.Get()) : vol_int_.Get();
        ID3D12Resource* fs[4] = {ds.res.Get(), volume, scene, nullptr};
        DXGI_FORMAT ff[4] = {kDepthRead, DXGI_FORMAT_R16G16B16A16_FLOAT, rt.fmt, DXGI_FORMAT_UNKNOWN};
        c.Pass(kVolHlsl, "volfog", rt.fmt, c.View(rt), rt.w, rt.h, fs, ff, p, 36, -1);
        c.Unbind();
        return true;
    }

    // the sun shadow map is looked up through c161-c164, which replays leave at the game frame's value: a blended
    // map slid away from it, and the shadows jumped back each game frame while the view turned
    bool Interpolated(const Target*, const Target* ds) override { return !ds || ds != replay_shadow_target_; }

    void Sampled(const gpu::TextureDesc& d, const Target* t, uint8_t, gpu::TexInfo& ti) override
    {
        if (!t)
            return;
        // the water reflection: a 2:1 colour target (512 x 256, or 256 x 128 at low quality); the shader
        // hook takes it only when it is bump-mapped at stage 1
        if (water_ && (water_ != 3 || pred_tried_) && !t->depth && t->gw == 2 * t->gh && t->gw >= 128
            && t->gw <= 1024)
            ti.flags |= FciShaderHooks::kTexWater | (water_debug_ ? FciShaderHooks::kTexWaterDebug : 0)
                        | (water_ >= 2 ? FciShaderHooks::kTexWaterModern : 0)
                        | (water_ == 3 && pred_ok_ ? FciShaderHooks::kTexWaterPredator : 0);
        if (t->w == t->h && t->w >= kShadowMin && (d.format == 0x2C || d.format == 0x30))
            replay_shadow_target_ = t;
    }

    uint32_t gen_ = 0;
    int ao_mode_ = 0, aa_mode_ = 0, shadow_filter_ = 0;
    int water_
            = 0;   // RECOMP_FCI_XBR_WATER: 0 stock, 1 enhanced, 2 modern, 3 Predator (FciShaderHooks::Fetched, Combined)
    std::string level_;
    bool rain_forest_ = false;
    bool water_debug_ = false;   // RECOMP_FCI_XBR_WATER_DEBUG: the 1 m grid on the water
    std::string pred_dir_;   // RECOMP_FCI_PREDATOR_DISC: the user's Predator disc (common.fat, common.dat)
    bool pred_tried_ = false, pred_ok_ = false;
    ComPtr<ID3D12Resource> pred_tex_[2];   // t7 the wave normal, t8 the foam
    bool ocean_tried_ = false;             // the generated ocean was attempted (modern water)
    ComPtr<ID3D12Resource> ocean_tex_;     // t9: the generated ocean, a Texture2DArray (F frames, full mips)
    // the generated ocean (modern): the frames are computed off the render thread (OceanGenerate), and the
    // first water draw after they are ready does the GPU upload (OceanUpload). The buffer and the texture
    // are kept across Reset; if the device is remade the texture is re-uploaded from the buffer, never
    // regenerated. The thread is joined in the destructor.
    std::thread ocean_thread_;             // generates the frames (CPU) off the render thread
    std::atomic<bool> ocean_cpu_{false};   // the frames are ready (the thread is done)
    std::vector<uint8_t> ocean_data_;   // the frames' half floats, all slices and mips, tight per subresource
    int ocean_n_ = 0, ocean_frames_ = 0, ocean_mips_ = 0;   // the texture's shape (for the upload)
    ComPtr<ID3D12Device> ocean_device_;                     // device on which the upload was attempted
    double ocean_hs_ = 0, ocean_slx_ = 0, ocean_sly_ = 0;   // the reported numbers (frame 0)
    int ocean_jless_ = 0;
    bool refl_world_draw_ = false;
    bool water_draw_ = false;   // this draw is the water and the scene behind it was copied this frame
    uint32_t refl_data_ = 0;    // the water reflection target (guest address), from its pass
    uint64_t behind_frame_ = ~0ull;
    bool behind_logged_ = false;
    ID3D12Resource* behind_colour_ = nullptr;   // the scene target's Feedback copy
    DXGI_FORMAT behind_fmt_ = DXGI_FORMAT_B8G8R8A8_UNORM;
    ComPtr<ID3D12Resource> water_depth_;
    D3D12_RESOURCE_STATES water_depth_state_{};
    int fog_mode_ = 0;           // 0 off, 1 the fog, 2 the debug, 3 the volume
    float fog_floor_ = 0.35f;    // a: the density floor
    float fog_height_ = 6.0f;    // H: the height scale, metres
    float fog_base_ = -1.0f;     // h0: the reference height, metres; -1 the water height
    float fog_sky_ = 0.2f;       // the sky fog's smoothstep knee
    float fog_wpm_ = 39475.0f;   // s: w-units per metre, when the projection is not found
    float fog_layer_ = 5.0f, fog_layer_vis_ = 40.0f, fog_layer_soft_ = 3.0f;   // the ground layer, metres
    float fog_noise_ = 0.8f, fog_noise_scale_ = 25.0f, fog_far_ = 500.0f;   // its noise; the sky ray's length
    float fog_wpm_frame_ = 39475.0f, fog_tan_x_ = 0.89f, fog_tan_y_ = 0.67f, fog_zsign_ = 1;   // this frame's
    float shadow_scale_ = 0;   // 0: the render scale
    static constexpr uint32_t kShadowMin = 512;
    static constexpr uint32_t kReflW = 512, kReflH = 256;   // the water reflection target
    float refl_scale_ = 1;   // RECOMP_FCI_XBR_WATER_REFLECT: its scale over the render scale
    FciShaderHooks hooks_;
    float ao_strength_ = 1, ao_radius_ = 1;
    float tan_x_ = 0.89f, tan_y_ = 0.67f;   // FCI's on foot view (Training: projection 1.122, 1.497)
    uint64_t frame_ = ~0ull;
    bool done_ = false, logged_ = false;
    uint32_t opaque_ = 0;
    Target* scene_rt_ = nullptr;
    Target* scene_ds_ = nullptr;
    ComPtr<ID3D12DescriptorHeap> rtv_heap_;
    UINT rtv_inc_ = 0;
    ComPtr<ID3D12Resource> ao_[2];
    D3D12_RESOURCE_STATES ao_state_[2]{};
    // the depth when the AO ran before the water; the late pass occludes only what was drawn over it since
    ComPtr<ID3D12Resource> ao_depth_;
    D3D12_RESOURCE_STATES ao_depth_state_{};
    bool ao_split_ = false;         // this frame's AO ran before the water
    uint32_t late_ = 0;             // depth-writing world draws since
    ComPtr<ID3D12Resource> post_;   // the anti-aliased picture
    D3D12_RESOURCE_STATES post_state_{};
    ComPtr<ID3D12Resource> notice_;   // the picture with the host notice over it
    D3D12_RESOURCE_STATES notice_state_{};
    float fog_gate_ = 0;           // the per-draw ext[1]: kill the game fog on this draw
    bool fog_captured_ = false;    // the fog register, colour and main view are set
    bool refl_captured_ = false;   // the reflection camera is set
    bool fog_done_ = false;        // the fog ran this frame
    bool fog_logged_ = false;
    int fog_reg_ = -1;
    float fog_end_w_ = 0;             // the fog register's end, w-units
    bool game_fog_ = false;           // fog_end_w_, fog_thick_, fog_col_ are this frame's
    float fog_thick_ = 0;             // the fog register's thickness
    float fog_col_[3] = {0, 0, 0};    // the game's fog colour
    float view_[12] = {};             // the main view rows 0..2 (world to view, metres)
    float cam_main_[3] = {0, 0, 0};   // the main camera, world metres
    float cam_refl_[3] = {0, 0, 0};   // the reflection camera, world metres
    float sun_dir_[3] = {0, 0, 1};    // toward the sun, world (Evolution's c186)
    float sun_col_[3] = {0, 0, 0};    // the sun's colour (c189)
    float water_h_ = 0;               // the fog's base: the last water height seen, metres
    bool water_seen_ = false, water_height_valid_ = false;
    bool sun_seen_ = false;                    // a sun was found in some frame
    float fog_sun_ = 0.6f, fog_tint_ = 1.0f;   // the glow's strength; how much the fog takes the sky's colour
    float vol_sun_gain_ = 1.8f, vol_layer_budget_ = 0;
    float vol_tint_ = 0, vol_desat_ = 0, vol_height_mix_ = 0;
    float fog_steps_ = 16, fog_march_ = 150;   // the layer's march: steps and metres (0 steps: closed form)
    float fog_cap_ = 0;                        // 1: thickness caps the opacity, as the game
    enum { kFogNoSun = 1, kFogFixedJitter = 2, kFogNoHistory = 4, kFogNoTint = 8, kFogTrace = 16 };
    bool vol_calibrate_ = false;
    int vol_medium_ = 1, last_medium_profile_ = 0;
    bool vol_medium_motion_ = false;
    float vol_vista_ = 0;
    int vol_diag_ = 0, vol_view_ = 0;
    bool fog_vol_cap_ = true;       // mode 3: the same cap (RECOMP_FCI_XBR_FOG_VOL_CAP=0: none)
    ComPtr<ID3D12Resource> ring_;   // the horizon colour per azimuth, 64 x 1, kept across frames
    D3D12_RESOURCE_STATES ring_state_ = D3D12_RESOURCE_STATE_RENDER_TARGET;
    ComPtr<ID3D12Resource> glow_[2];   // the scene's bright parts, blurred: the light in the fog
    D3D12_RESOURCE_STATES glow_state_[2]{};
    float fog_glow_ = 0.5f, fog_wisp_ = 0.6f, fog_wisp_size_ = 4.0f,
          fog_desat_ = 0.35f;   // the fog's additions
    float fog_ceil_ = 150.0f;
    const Target* refl_rt_ = nullptr;
    float refl_wpm_ = 0;
    bool refl_logged_
            = false;   // the reflection's w units per metre; 0: not found, the main view's   // the water reflection's target, fogged by its own path in mode 3   // metres above the base where the distance fog ends (mode 3)
    bool fog_lookup_ = true;   // true: in-shader lookup, false: post-pass
    static constexpr UINT kRtvSlots
            = 9 + 3 * 64;   // AO(2), post, ring, glow(2), volume slices, notice, shadow debug, shaft buffer
    static constexpr int kNoticeSlot = 6 + 3 * 64;
    static constexpr int kBoxSlot = 7 + 3 * 64;
    static constexpr int kShaftSlot = 8 + 3 * 64;
    ComPtr<ID3D12Resource> shaft_light_, shaft_wide_;
    D3D12_RESOURCE_STATES shaft_state_{}, shaft_wide_state_{};
    bool shaft_wide_enabled_ = true;
    float shaft_gain_ = 1.35f, shaft_glare_scale_ = 1.0f, shaft_resolution_ = 2.0f / 3;
    bool shaft_glare_draw_ = false, shaft_composite_ = false;
    std::unordered_set<uint32_t> shaft_glare_texture_;
    int shaft_view_ = 0;
    bool shaft_scene_ = false, shaft_done_ = false, shaft_main_shadow_ = false;
    bool shaft_logged_ = false, shaft_camera_ = false, shaft_water_seen_ = false;
    float shaft_view_matrix_[12] = {}, shaft_lens_[4] = {}, shaft_position_[3] = {};
    float shaft_water_height_ = 0;
    // the glow's two targets
    // volume fog (mode 3)
    ComPtr<ID3D12Resource> vol_a_, vol_b_, vol_int_;
    D3D12_RESOURCE_STATES vol_a_state_{}, vol_b_state_{}, vol_int_state_{};
    bool vol_compute_ = false;
    bool vols_ready_ = false;
    bool vol_ready_ = false;         // the volume was built this frame (for the in-shader lookup)
    bool vol_splitscreen_ = false;   // splitscreen detected: in-shader lookup off for the frame
    int vol_frame_ = -1;
    float last_view_[12] = {};
    float last_cam_[3] = {};
    float last_tan_x_ = 0.89f, last_tan_y_ = 0.67f, last_zsign_ = 1;
    bool have_history_ = false;
    uint64_t vol_built_frame_ = ~0ull - 1;   // the frame the volume was last built
    const Target* replay_shadow_target_ = nullptr;
    Target* shadow_target_ = nullptr;
    uint64_t shadow_frame_ = 0, shadow_revision_ = 0;
    float shadow_mtx_[16] = {};
    float volume_sun_dir_[3] = {}, shadow_sun_color_[3] = {}, volume_sun_color_[3] = {};
    float shadow_fade_ = 0;
    int shadow_decay_ = 0;
    // the debug shadow volume: the main view of frame box_frame_, its tangents and facing
    bool box_mode_ = false, box_logged_ = false;
    ComPtr<ID3D12Resource> box_;
    D3D12_RESOURCE_STATES box_state_{};
    float box_view_[16] = {};
    float box_tan_x_ = 1, box_tan_y_ = 1, box_zsign_ = 1;
    uint64_t box_frame_ = ~0ull - 4;
    bool vol_logged_ = false;
    bool vol_attempted_ = false;
    bool vol_missed_capture_ = false;
    static constexpr int kVX = 128, kVY = 72, kVZ = 64;
    static constexpr float kNearM = 0.5f, kFarM = 500.0f;
};

// before the backend is made (d3d8.cpp makes it at CreateDevice): g_extension is constant initialised
const bool g_registered = [] {
    gpu::SetExtension(std::make_unique<FciExtension>());
    return true;
}();
}   // namespace
