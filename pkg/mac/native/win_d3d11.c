// Native Direct3D 11 + HLSL GPU backend for Napkin Canvas on Windows.
// Implements the exact 22-function mac.metal contract + swap chain presentation for win_host.c.
// Compiled only on Windows; empty translation unit on macOS and Linux.
#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "d3dcompiler.lib")

// Match pkg/mac/gpu.blood constants.
#define NK_PX_COVERAGE 0
#define NK_PX_COLOR    1
#define NK_PX_SUMS     2

#define NK_DRAW_OVER    0
#define NK_DRAW_ADD     1
#define NK_DRAW_MAX     2
#define NK_DRAW_REPLACE 3

// Tagged handle types so nk_d3d_free works on any returned u64 handle.
enum NkObjTag {
    NK_OBJ_DEVICE   = 1,
    NK_OBJ_QUEUE    = 2,
    NK_OBJ_LIBRARY  = 3,
    NK_OBJ_PIPELINE = 4,
    NK_OBJ_BUFFER   = 5,
    NK_OBJ_TEXTURE  = 6,
    NK_OBJ_COMMANDS = 7,
    NK_OBJ_PASS     = 8,
};

typedef struct NkObj {
    uint32_t tag;
    volatile LONG refs;
} NkObj;

typedef struct NkDevice {
    NkObj hdr;
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    CRITICAL_SECTION lock;
    ID3D11RasterizerState *rs_none;
    ID3D11DepthStencilState *ds_none;
    ID3D11SamplerState *samp_clamp;
    ID3D11SamplerState *samp_wrap;
    ID3D11SamplerState *samp_mirror;
    ID3D11SamplerState *samp_border;
    ID3D11Buffer *cb_frame;
    ID3D11Buffer *cb_dots;
    ID3D11Buffer *cb_offsets;
    uint64_t allocated_bytes;
    int timing_active; // one timestamp-disjoint interval at a time, guarded by lock
    int warp_requested;
} NkDevice;

typedef struct NkQueue {
    NkObj hdr;
    NkDevice *dev;
} NkQueue;

typedef struct NkLibrary {
    NkObj hdr;
    NkDevice *dev;
    ID3DBlob *vs_shape, *ps_shape;
    ID3DBlob *vs_glyph, *ps_glyph;
    ID3DBlob *vs_dot,   *ps_dot;
    ID3DBlob *vs_pen,   *ps_pen;
    ID3DBlob *vs_edge,  *ps_edge;
} NkLibrary;

typedef struct NkPipeline {
    NkObj hdr;
    NkDevice *dev;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps;
    ID3D11BlendState *blend;
} NkPipeline;

typedef struct NkBuffer {
    NkObj hdr;
    NkDevice *dev;
    uint8_t *cpu_data;
    uint64_t size;
    uint64_t accounted_bytes;
    ID3D11Buffer *gpu_buf;
    ID3D11ShaderResourceView *srv;
    int dirty;
} NkBuffer;

typedef struct NkTexture {
    NkObj hdr;
    NkDevice *dev;
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    ID3D11RenderTargetView *rtv;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t mips;
    uint32_t is_target;
    uint32_t is_swapchain_back;
    uint64_t bytes;
} NkTexture;

typedef struct NkCommands {
    NkObj hdr;
    NkDevice *dev;
    uint32_t status; // 0 = recording/working, 1 = completed, 2 = failed
    int submitted;
    ID3D11Query *done;
    ID3D11Query *disjoint;
    ID3D11Query *start;
    ID3D11Query *finish;
    int timing_open;
    uint64_t gpu_ns;
} NkCommands;

typedef struct NkPass {
    NkObj hdr;
    NkCommands *cmds;
    NkTexture *target;
    NkPipeline *pipe;
    NkBuffer *bufs[6];
    uint32_t buf_offsets[6];
    NkTexture *texs[4];
    uint8_t frame_bytes[16];
    uint8_t dots_bytes[64];
    int frame_dirty;
    int dots_dirty;
} NkPass;

// Window swap chain state (owned by main thread, linked with win_host.c).
static NkDevice *g_win_dev = NULL;
static NkQueue *g_win_queue = NULL;
static IDXGISwapChain1 *g_swapchain = NULL;
static NkTexture *g_back_tex = NULL;
static uint32_t g_sc_w = 0;
static uint32_t g_sc_h = 0;
static int g_present_failed = 0;
static int g_software_cpu = 0;

extern uint64_t nk_win_now_ns(void);
extern uint64_t nk_win_hwnd(void);
extern void nk_win_metrics(uint32_t *out_w, uint32_t *out_h, double *out_scale);

static void nk_obj_retain(NkObj *o) {
    if (o) InterlockedIncrement(&o->refs);
}

void nk_d3d_free(uint64_t handle);

static void nk_obj_release(NkObj *o) {
    if (o) nk_d3d_free((uint64_t)(uintptr_t)o);
}

static DXGI_FORMAT dxgi_of(uint32_t fmt) {
    if (fmt == NK_PX_COVERAGE) return DXGI_FORMAT_R8_UNORM;
    if (fmt == NK_PX_SUMS)     return DXGI_FORMAT_R16_FLOAT;
    return DXGI_FORMAT_B8G8R8A8_UNORM;
}

static uint32_t bpp_of(uint32_t fmt) {
    if (fmt == NK_PX_COVERAGE) return 1;
    if (fmt == NK_PX_SUMS)     return 2;
    return 4;
}

// Complete HLSL translation of pkg/gpu/program.blood.
static const char *NK_HLSL_SOURCE =
"cbuffer FrameCB : register(b0) { float2 f_size; float2 f_origin; };\n"
"cbuffer DotsCB  : register(b1) { float4 d_color; float4 d_m; float2 d_t; float d_half_size; uint d_round; uint d_clip; uint3 d_pad; };\n"
"cbuffer OffCB   : register(b2) { uint off_b1; uint off_b2; uint off_b3; uint off_b4; uint base_inst; uint3 off_pad; };\n"
"\n"
"ByteAddressBuffer buf1 : register(t0);\n"
"ByteAddressBuffer buf2 : register(t1);\n"
"ByteAddressBuffer buf3 : register(t2);\n"
"ByteAddressBuffer buf4 : register(t3);\n"
"Texture2D<float4> tex0 : register(t4);\n"
"Texture2D<float4> tex1 : register(t5);\n"
"Texture2D<float4> tex2 : register(t6);\n"
"\n"
"SamplerState s_clamp  : register(s0);\n"
"SamplerState s_wrap   : register(s1);\n"
"SamplerState s_mirror : register(s2);\n"
"SamplerState s_border : register(s3);\n"
"\n"
"static const uint PAINT = 7, MASKED = 8, EVEN_ODD = 16, HARD = 32, NEAREST = 64, ALPHA_LAST = 128, CENTERS = 1024;\n"
"static const float PI = 3.14159265358979323846;\n"
"\n"
"float4 ld4(ByteAddressBuffer b, uint o) { return asfloat(b.Load4(o)); }\n"
"float2 ld2(ByteAddressBuffer b, uint o) { return asfloat(b.Load2(o)); }\n"
"float  ld1(ByteAddressBuffer b, uint o) { return asfloat(b.Load(o)); }\n"
"\n"
"float4 on_screen(float2 at) {\n"
"    float2 q = (at - f_origin) / f_size * 2.0 - 1.0;\n"
"    return float4(q.x, -q.y, 0.0, 1.0);\n"
"}\n"
"float in_box(float2 p, float4 r) {\n"
"    float2 s = saturate(min(p + 0.5, r.zw) - max(p - 0.5, r.xy));\n"
"    return s.x * s.y;\n"
"}\n"
"float in_round_box(float2 p, float4 r, float4 radii) {\n"
"    float2 c = (r.xy + r.zw) * 0.5;\n"
"    float2 side = p.x < c.x ? radii.xw : radii.yz;\n"
"    float k = p.y < c.y ? side.x : side.y;\n"
"    if (k > 0.0) {\n"
"        float2 q = abs(p - c) - (r.zw - r.xy) * 0.5 + k;\n"
"        if (q.x > 0.0 && q.y > 0.0) return saturate(0.5 + k - length(q));\n"
"    }\n"
"    return in_box(p, r);\n"
"}\n"
"bool holds(float2 p, float4 r, float4 radii) {\n"
"    if (!(all(p >= r.xy) && all(p < r.zw))) return false;\n"
"    float2 c = (r.xy + r.zw) * 0.5;\n"
"    float2 side = p.x < c.x ? radii.xw : radii.yz;\n"
"    float k = p.y < c.y ? side.x : side.y;\n"
"    float2 q = abs(p - c) - (r.zw - r.xy) * 0.5 + k;\n"
"    return !(k > 0.0 && q.x > 0.0 && q.y > 0.0) || length(q) <= k;\n"
"}\n"
"float2 into_frame(float2 p, float4 turn) {\n"
"    float2 d = p - turn.zw;\n"
"    return float2(d.x * turn.x + d.y * turn.y, d.y * turn.x - d.x * turn.y);\n"
"}\n"
"float wound(float v, uint kind) {\n"
"    v = abs(v);\n"
"    if ((kind & EVEN_ODD) != 0) {\n"
"        v = fmod(v, 2.0);\n"
"        v = v > 1.0 ? 2.0 - v : v;\n"
"    }\n"
"    v = min(v, 1.0);\n"
"    return (kind & HARD) != 0 ? step(0.5, v) : v;\n"
"}\n"
"// Clip: rect(16), first(4), count(4), spare(8) => 32 bytes\n"
"// Hole: rect(16), radii(16), turn(16), mask(8), kind(4), spare(4) => 64 bytes\n"
"float let_through(uint id, float2 at) {\n"
"    uint co = off_b2 + id * 32;\n"
"    float4 crect = ld4(buf2, co);\n"
"    uint2 fc = buf2.Load2(co + 16);\n"
"    float k = in_box(at, crect);\n"
"    for (uint i = fc.x; i < fc.x + fc.y && k > 0.0; i++) {\n"
"        uint ho = off_b3 + i * 64;\n"
"        float4 hrect = ld4(buf3, ho);\n"
"        float4 hradii = ld4(buf3, ho + 16);\n"
"        float4 hturn = ld4(buf3, ho + 32);\n"
"        float2 hmask = ld2(buf3, ho + 48);\n"
"        uint hkind = buf3.Load(ho + 56);\n"
"        float a;\n"
"        if ((hkind & MASKED) != 0) {\n"
"            bool inside = all(at > hrect.xy) && all(at < hrect.zw);\n"
"            a = inside ? wound(tex1.Load(int3(int2(at + hmask), 0)).r, hkind) : 0.0;\n"
"        } else {\n"
"            a = in_round_box(into_frame(at, hturn), hrect, hradii);\n"
"        }\n"
"        k *= ((hkind & 1) != 0) ? (1.0 - a) : a;\n"
"    }\n"
"    return k;\n"
"}\n"
"\n"
"// Shape: 176 bytes\n"
"// 0:outer 16:inner 32:outer_r 48:inner_r 64:color 80:turn 96:to_paint\n"
"// 112:paint_at 120:mask 128:info 144:part 160:kind 164:clip 168:spare\n"
"struct ShapeOut { float4 pos : SV_Position; nointerpolation uint id : TEXCOORD0; };\n"
"ShapeOut shape_corner(uint v : SV_VertexID, uint inst : SV_InstanceID) {\n"
"    uint i = inst + base_inst;\n"
"    uint so = off_b1 + i * 176;\n"
"    float4 outer = ld4(buf1, so);\n"
"    float4 turn  = ld4(buf1, so + 80);\n"
"    uint clip_id = buf1.Load(so + 164);\n"
"    float2 k = float2(v & 1, v >> 1);\n"
"    float4 r = outer + float4(-1.0, -1.0, 1.0, 1.0);\n"
"    float2 p;\n"
"    if (turn.y == 0.0) {\n"
"        float4 c = ld4(buf2, off_b2 + clip_id * 32);\n"
"        float2 lo = max(r.xy + turn.zw, floor(c.xy));\n"
"        float2 hi = min(r.zw + turn.zw, ceil(c.zw));\n"
"        p = lerp(lo, max(lo, hi), k);\n"
"    } else {\n"
"        float2 q = lerp(r.xy, r.zw, k);\n"
"        p = float2(q.x * turn.x - q.y * turn.y, q.x * turn.y + q.y * turn.x) + turn.zw;\n"
"    }\n"
"    ShapeOut o; o.pos = on_screen(p); o.id = i; return o;\n"
"}\n"
"float4 gradient_eval(float2 q, uint skind, float4 sinfo, float4 spart) {\n"
"    uint paint = skind & PAINT;\n"
"    float t;\n"
"    if (paint == 2) t = q.x;\n"
"    else if (paint == 3) t = length(q) * spart.x + spart.y;\n"
"    else {\n"
"        float turn = atan2(q.y, q.x) / (2.0 * PI);\n"
"        t = (turn < 0.0 ? turn + 1.0 : turn) * spart.x + spart.y;\n"
"    }\n"
"    uint tile = (skind >> 8) & 3;\n"
"    if (tile == 3 && (t < 0.0 || t > 1.0)) return float4(0,0,0,0);\n"
"    if (tile == 1) t = frac(t);\n"
"    if (tile == 2) { t = fmod(abs(t), 2.0); t = t > 1.0 ? 2.0 - t : t; }\n"
"    uint first = (uint)sinfo.x;\n"
"    uint n = (uint)sinfo.y;\n"
"    uint i = 0;\n"
"    while (i < n && t >= ld1(buf4, off_b4 + (first + i) * 32 + 16)) i++;\n"
"    float4 c;\n"
"    if (i == 0) c = ld4(buf4, off_b4 + first * 32);\n"
"    else if (i == n) c = ld4(buf4, off_b4 + (first + n - 1) * 32);\n"
"    else {\n"
"        uint o0 = off_b4 + (first + i - 1) * 32;\n"
"        uint o1 = off_b4 + (first + i) * 32;\n"
"        float a0 = ld1(buf4, o0 + 16), a1 = ld1(buf4, o1 + 16);\n"
"        c = lerp(ld4(buf4, o0), ld4(buf4, o1), (t - a0) / (a1 - a0));\n"
"    }\n"
"    if ((skind & ALPHA_LAST) != 0) c.rgb *= c.a;\n"
"    return c;\n"
"}\n"
"float4 picture_eval(float2 q, uint skind, float4 sinfo, float4 spart) {\n"
"    q = clamp(q, spart.xy, spart.zw);\n"
"    if ((skind & NEAREST) != 0) q = floor(q) + 0.5;\n"
"    float2 uv = q * sinfo.xy;\n"
"    uint tile = (skind >> 8) & 3;\n"
"    [branch] if (tile == 0) return tex0.SampleLevel(s_clamp, uv, sinfo.z);\n"
"    if (tile == 1) return tex0.SampleLevel(s_wrap, uv, sinfo.z);\n"
"    if (tile == 2) return tex0.SampleLevel(s_mirror, uv, sinfo.z);\n"
"    return tex0.SampleLevel(s_border, uv, sinfo.z);\n"
"}\n"
"float4 shape_pixel(ShapeOut inp) : SV_Target {\n"
"    uint so = off_b1 + inp.id * 176;\n"
"    float4 outer   = ld4(buf1, so);\n"
"    float4 inner   = ld4(buf1, so + 16);\n"
"    float4 outer_r = ld4(buf1, so + 32);\n"
"    float4 inner_r = ld4(buf1, so + 48);\n"
"    float4 color   = ld4(buf1, so + 64);\n"
"    float4 turn    = ld4(buf1, so + 80);\n"
"    uint skind     = buf1.Load(so + 160);\n"
"    uint sclip     = buf1.Load(so + 164);\n"
"    float2 at = inp.pos.xy + f_origin;\n"
"    float k;\n"
"    if ((skind & MASKED) != 0) {\n"
"        float2 smask = ld2(buf1, so + 120);\n"
"        k = in_box(at, outer) * wound(tex1.Load(int3(int2(at + smask), 0)).r, skind);\n"
"    } else if ((skind & CENTERS) != 0) {\n"
"        float2 p = into_frame(at, turn);\n"
"        k = (all(p >= outer.xy) && all(p < outer.zw)) ? 1.0 : 0.0;\n"
"    } else {\n"
"        float2 p = into_frame(at, turn);\n"
"        k = in_round_box(p, outer, outer_r);\n"
"        if (inner.x < inner.z) k = max(0.0, k - in_round_box(p, inner, inner_r));\n"
"        if ((skind & HARD) != 0) k = (holds(p, outer, outer_r) && !(inner.x < inner.z && holds(p, inner, inner_r))) ? 1.0 : 0.0;\n"
"    }\n"
"    k *= let_through(sclip, at);\n"
"    uint paint = skind & PAINT;\n"
"    [branch] if (paint == 0) return color * k;\n"
"    float4 to_p = ld4(buf1, so + 96);\n"
"    float2 p_at = ld2(buf1, so + 112);\n"
"    float4 sinfo = ld4(buf1, so + 128);\n"
"    float4 spart = ld4(buf1, so + 144);\n"
"    float2 q = float2(dot(to_p.xz, at), dot(to_p.yw, at)) + p_at;\n"
"    [branch] if (paint == 1 || paint == 5) {\n"
"        float4 src = picture_eval(q, skind, sinfo, spart);\n"
"        return paint == 5 ? color * src.a * k : src * color.a * k;\n"
"    }\n"
"    return gradient_eval(q, skind, sinfo, spart) * color.a * k;\n"
"}\n"
"\n"
"// Glyph: 32 bytes (at:8, size:4, from:4, color:4, clip:4, kind:4, spare:4)\n"
"struct GlyphOut { float4 pos : SV_Position; float2 texel : TEXCOORD0; nointerpolation float4 color : TEXCOORD1; nointerpolation uint clip : TEXCOORD2; nointerpolation uint kind : TEXCOORD3; };\n"
"float4 unpack_rgba8(uint c) {\n"
"    return float4((c & 255) / 255.0, ((c >> 8) & 255) / 255.0, ((c >> 16) & 255) / 255.0, ((c >> 24) & 255) / 255.0);\n"
"}\n"
"GlyphOut glyph_corner(uint v : SV_VertexID, uint inst : SV_InstanceID) {\n"
"    uint go = off_b1 + (inst + base_inst) * 32;\n"
"    float2 at = ld2(buf1, go);\n"
"    uint gsize = buf1.Load(go + 8);\n"
"    uint gfrom = buf1.Load(go + 12);\n"
"    uint gcol  = buf1.Load(go + 16);\n"
"    uint gclip = buf1.Load(go + 20);\n"
"    uint gkind = buf1.Load(go + 24);\n"
"    float4 c = ld4(buf2, off_b2 + gclip * 32);\n"
"    float2 lo = max(at, floor(c.xy));\n"
"    float2 hi = min(at + float2(gsize & 0xffff, gsize >> 16), ceil(c.zw));\n"
"    float2 p = lerp(lo, max(lo, hi), float2(v & 1, v >> 1));\n"
"    GlyphOut o;\n"
"    o.pos = on_screen(p);\n"
"    o.texel = p - at + float2(gfrom & 0xffff, gfrom >> 16);\n"
"    o.color = unpack_rgba8(gcol);\n"
"    o.clip = gclip;\n"
"    o.kind = gkind;\n"
"    return o;\n"
"}\n"
"float4 glyph_pixel(GlyphOut inp) : SV_Target {\n"
"    float k = let_through(inp.clip, inp.pos.xy + f_origin);\n"
"    int3 t = int3(int2(inp.texel), 0);\n"
"    if (inp.kind == 1) return tex2.Load(t) * inp.color.a * k;\n"
"    return inp.color * tex0.Load(t).r * k;\n"
"}\n"
"\n"
"// Dots\n"
"struct DotOut { float4 pos : SV_Position; nointerpolation float2 at : TEXCOORD0; };\n"
"DotOut dot_corner(uint v : SV_VertexID, uint inst : SV_InstanceID) {\n"
"    float2 pt = ld2(buf1, off_b1 + (inst + base_inst) * 8);\n"
"    // d_m stored by columns: (m00, m10, m01, m11)\n"
"    float2 at = float2(d_m.x * pt.x + d_m.z * pt.y, d_m.y * pt.x + d_m.w * pt.y) + d_t;\n"
"    DotOut o;\n"
"    o.pos = on_screen(at + (float2(v & 1, v >> 1) * 2.0 - 1.0) * (d_half_size + 1.0));\n"
"    o.at = at;\n"
"    return o;\n"
"}\n"
"float4 dot_pixel(DotOut inp) : SV_Target {\n"
"    float2 at = inp.pos.xy + f_origin;\n"
"    float4 r = float4(inp.at - d_half_size, inp.at + d_half_size);\n"
"    float rad = d_round != 0 ? d_half_size : 0.0;\n"
"    float k = in_round_box(at, r, float4(rad, rad, rad, rad));\n"
"    return d_color * k * let_through(d_clip, at);\n"
"}\n"
"\n"
"// Piece: 64 bytes (a:8, b:8, box:16, shift:8, half_width:4, turns:4, next:8, spare:8)\n"
"struct PieceOut { float4 pos : SV_Position; nointerpolation uint id : TEXCOORD0; };\n"
"PieceOut piece_at(float2 lo, float2 hi, uint v, uint i, float2 shift) {\n"
"    float2 q = lerp(lo, max(lo, hi), float2(v & 1, v >> 1));\n"
"    PieceOut o; o.pos = on_screen(q + shift); o.id = i; return o;\n"
"}\n"
"float pen_reach(float2 at, float2 a, float2 b, float hw, out float t) {\n"
"    float2 d = b - a, q = at - a;\n"
"    float len = dot(d, d);\n"
"    t = len > 0.0 ? saturate(dot(q, d) / len) : 0.0;\n"
"    float away = length(q - d * t);\n"
"    return saturate(min(away + 0.5, hw) - max(away - 0.5, -hw));\n"
"}\n"
"PieceOut pen_corner(uint v : SV_VertexID, uint inst : SV_InstanceID) {\n"
"    uint i = inst + base_inst;\n"
"    uint po = off_b1 + i * 64;\n"
"    float2 a = ld2(buf1, po), b = ld2(buf1, po + 8);\n"
"    float4 box = ld4(buf1, po + 16);\n"
"    float2 shift = ld2(buf1, po + 32);\n"
"    float w = ld1(buf1, po + 40) + 1.0;\n"
"    return piece_at(max(min(a, b) - w, box.xy), min(max(a, b) + w, box.zw), v, i, shift);\n"
"}\n"
"float4 pen_pixel(PieceOut inp) : SV_Target {\n"
"    uint po = off_b1 + inp.id * 64;\n"
"    float2 a = ld2(buf1, po), b = ld2(buf1, po + 8);\n"
"    float2 shift = ld2(buf1, po + 32);\n"
"    float hw = ld1(buf1, po + 40), turns = ld1(buf1, po + 44);\n"
"    float2 nxt = ld2(buf1, po + 48);\n"
"    float2 at = inp.pos.xy - shift;\n"
"    float t; float k = pen_reach(at, a, b, hw, t);\n"
"    if (turns > 0.0 && t < 1.0) {\n"
"        float u; float j = pen_reach(at, b, nxt, hw, u);\n"
"        if (u > 0.0) k += j - k * j;\n"
"    }\n"
"    return float4(k, k, k, k);\n"
"}\n"
"PieceOut edge_corner(uint v : SV_VertexID, uint inst : SV_InstanceID) {\n"
"    uint i = inst + base_inst;\n"
"    uint po = off_b1 + i * 64;\n"
"    float2 a = ld2(buf1, po), b = ld2(buf1, po + 8);\n"
"    float4 box = ld4(buf1, po + 16);\n"
"    float2 shift = ld2(buf1, po + 32);\n"
"    float2 lo = max(floor(min(a, b)), box.xy);\n"
"    return piece_at(lo, float2(box.z, min(ceil(max(a.y, b.y)), box.w)), v, i, shift);\n"
"}\n"
"float half_square(float v) { return v <= 0.0 ? 0.0 : (v >= 1.0 ? v - 0.5 : v * v * 0.5); }\n"
"float4 edge_pixel(PieceOut inp) : SV_Target {\n"
"    uint po = off_b1 + inp.id * 64;\n"
"    float2 a = ld2(buf1, po), b = ld2(buf1, po + 8);\n"
"    float2 shift = ld2(buf1, po + 32);\n"
"    float2 at = inp.pos.xy - shift - 0.5;\n"
"    float y0 = clamp(a.y, at.y, at.y + 1.0), y1 = clamp(b.y, at.y, at.y + 1.0);\n"
"    float slope = (b.x - a.x) / (b.y - a.y);\n"
"    float v0 = at.x + 1.0 - (a.x + (y0 - a.y) * slope);\n"
"    float v1 = at.x + 1.0 - (a.x + (y1 - a.y) * slope);\n"
"    float share = abs(v1 - v0) < 1e-3 ? saturate((v0 + v1) * 0.5) : (half_square(v1) - half_square(v0)) / (v1 - v0);\n"
"    float val = (y1 - y0) * share;\n"
"    return float4(val, val, val, val);\n"
"}\n";

static ID3D11SamplerState *make_sampler(ID3D11Device *dev, D3D11_TEXTURE_ADDRESS_MODE mode) {
    D3D11_SAMPLER_DESC sd;
    memset(&sd, 0, sizeof sd);
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = mode;
    sd.AddressV = mode;
    sd.AddressW = mode;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ID3D11SamplerState *s = NULL;
    ID3D11Device_CreateSamplerState(dev, &sd, &s);
    return s;
}

static ID3D11Buffer *make_cbuffer(ID3D11Device *dev, UINT bytes) {
    D3D11_BUFFER_DESC bd;
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = bytes;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer *b = NULL;
    ID3D11Device_CreateBuffer(dev, &bd, NULL, &b);
    return b;
}

uint64_t nk_d3d_new_device(void) {
    D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
    ID3D11Device *dev = NULL;
    ID3D11DeviceContext *ctx = NULL;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 2, D3D11_SDK_VERSION, &dev, &got, &ctx);
    int warp_requested = FAILED(hr) || !dev || !ctx;
    if (warp_requested) {
        // Software WARP fallback if no hardware adapter is available (e.g. headless CI VM).
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 2, D3D11_SDK_VERSION, &dev, &got, &ctx);
        if (FAILED(hr) || !dev || !ctx) return 0;
    }
    NkDevice *d = (NkDevice *)calloc(1, sizeof(NkDevice));
    if (!d) {
        ID3D11DeviceContext_Release(ctx);
        ID3D11Device_Release(dev);
        return 0;
    }
    d->hdr.tag = NK_OBJ_DEVICE;
    d->hdr.refs = 1;
    d->dev = dev;
    d->ctx = ctx;
    d->warp_requested = warp_requested;
    InitializeCriticalSection(&d->lock);

    D3D11_RASTERIZER_DESC rd;
    memset(&rd, 0, sizeof rd);
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;
    ID3D11Device_CreateRasterizerState(dev, &rd, &d->rs_none);

    D3D11_DEPTH_STENCIL_DESC dsd;
    memset(&dsd, 0, sizeof dsd);
    dsd.DepthEnable = FALSE;
    dsd.StencilEnable = FALSE;
    ID3D11Device_CreateDepthStencilState(dev, &dsd, &d->ds_none);

    d->samp_clamp  = make_sampler(dev, D3D11_TEXTURE_ADDRESS_CLAMP);
    d->samp_wrap   = make_sampler(dev, D3D11_TEXTURE_ADDRESS_WRAP);
    d->samp_mirror = make_sampler(dev, D3D11_TEXTURE_ADDRESS_MIRROR);
    d->samp_border = make_sampler(dev, D3D11_TEXTURE_ADDRESS_BORDER);
    d->cb_frame    = make_cbuffer(dev, 16);
    d->cb_dots     = make_cbuffer(dev, 64);
    d->cb_offsets  = make_cbuffer(dev, 32);
    if (!d->rs_none || !d->ds_none || !d->samp_clamp || !d->samp_wrap ||
        !d->samp_mirror || !d->samp_border || !d->cb_frame || !d->cb_dots ||
        !d->cb_offsets) {
        nk_d3d_free((uint64_t)(uintptr_t)d);
        return 0;
    }
    return (uint64_t)(uintptr_t)d;
}

uint64_t nk_d3d_new_queue(uint64_t device) {
    NkDevice *d = (NkDevice *)(uintptr_t)device;
    if (!d || d->hdr.tag != NK_OBJ_DEVICE) return 0;
    NkQueue *q = (NkQueue *)calloc(1, sizeof(NkQueue));
    if (!q) return 0;
    q->hdr.tag = NK_OBJ_QUEUE;
    q->hdr.refs = 1;
    q->dev = d;
    nk_obj_retain(&d->hdr);
    return (uint64_t)(uintptr_t)q;
}

static ID3DBlob *compile_hlsl(const char *entry, const char *target, char *err_buf, int err_cap) {
    ID3DBlob *code = NULL;
    ID3DBlob *err = NULL;
    HRESULT hr = D3DCompile(NK_HLSL_SOURCE, strlen(NK_HLSL_SOURCE), "napkin.hlsl", NULL, NULL, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr) || !code) {
        if (err && err_buf && err_cap > 0) {
            const char *msg = (const char *)ID3D10Blob_GetBufferPointer(err);
            SIZE_T len = ID3D10Blob_GetBufferSize(err);
            if ((int)len >= err_cap) len = (SIZE_T)(err_cap - 1);
            memcpy(err_buf, msg, len);
            err_buf[len] = 0;
        }
        if (err) ID3D10Blob_Release(err);
        if (code) ID3D10Blob_Release(code);
        return NULL;
    }
    if (err) ID3D10Blob_Release(err);
    return code;
}

uint64_t nk_d3d_new_library(uint64_t device, char *err_buf, int err_cap) {
    NkDevice *d = (NkDevice *)(uintptr_t)device;
    if (!d || d->hdr.tag != NK_OBJ_DEVICE) return 0;
    NkLibrary *l = (NkLibrary *)calloc(1, sizeof(NkLibrary));
    if (!l) return 0;
    l->hdr.tag = NK_OBJ_LIBRARY;
    l->hdr.refs = 1;
    l->dev = d;
    nk_obj_retain(&d->hdr);

    l->vs_shape = compile_hlsl("shape_corner", "vs_5_0", err_buf, err_cap);
    l->ps_shape = compile_hlsl("shape_pixel",  "ps_5_0", err_buf, err_cap);
    l->vs_glyph = compile_hlsl("glyph_corner", "vs_5_0", err_buf, err_cap);
    l->ps_glyph = compile_hlsl("glyph_pixel",  "ps_5_0", err_buf, err_cap);
    l->vs_dot   = compile_hlsl("dot_corner",   "vs_5_0", err_buf, err_cap);
    l->ps_dot   = compile_hlsl("dot_pixel",    "ps_5_0", err_buf, err_cap);
    l->vs_pen   = compile_hlsl("pen_corner",   "vs_5_0", err_buf, err_cap);
    l->ps_pen   = compile_hlsl("pen_pixel",    "ps_5_0", err_buf, err_cap);
    l->vs_edge  = compile_hlsl("edge_corner",  "vs_5_0", err_buf, err_cap);
    l->ps_edge  = compile_hlsl("edge_pixel",   "ps_5_0", err_buf, err_cap);

    if (!l->vs_shape || !l->ps_shape || !l->vs_glyph || !l->ps_glyph || !l->vs_dot || !l->ps_dot || !l->vs_pen || !l->ps_pen || !l->vs_edge || !l->ps_edge) {
        nk_d3d_free((uint64_t)(uintptr_t)l);
        return 0;
    }
    return (uint64_t)(uintptr_t)l;
}

static ID3DBlob *pick_blob(NkLibrary *l, const char *name) {
    if (strcmp(name, "shape_corner") == 0) return l->vs_shape;
    if (strcmp(name, "shape_pixel")  == 0) return l->ps_shape;
    if (strcmp(name, "glyph_corner") == 0) return l->vs_glyph;
    if (strcmp(name, "glyph_pixel")  == 0) return l->ps_glyph;
    if (strcmp(name, "dot_corner")   == 0) return l->vs_dot;
    if (strcmp(name, "dot_pixel")    == 0) return l->ps_dot;
    if (strcmp(name, "pen_corner")   == 0) return l->vs_pen;
    if (strcmp(name, "pen_pixel")    == 0) return l->ps_pen;
    if (strcmp(name, "edge_corner")  == 0) return l->vs_edge;
    if (strcmp(name, "edge_pixel")   == 0) return l->ps_edge;
    return NULL;
}

uint64_t nk_d3d_new_pipeline(uint64_t library, const char *vertex, const char *fragment, uint32_t format, uint32_t blend) {
    (void)format;
    NkLibrary *l = (NkLibrary *)(uintptr_t)library;
    if (!l || l->hdr.tag != NK_OBJ_LIBRARY || !vertex || !fragment) return 0;
    ID3DBlob *vb = pick_blob(l, vertex);
    ID3DBlob *pb = pick_blob(l, fragment);
    if (!vb || !pb) return 0;

    NkPipeline *p = (NkPipeline *)calloc(1, sizeof(NkPipeline));
    if (!p) return 0;
    p->hdr.tag = NK_OBJ_PIPELINE;
    p->hdr.refs = 1;
    p->dev = l->dev;
    nk_obj_retain(&l->dev->hdr);

    HRESULT hr1 = ID3D11Device_CreateVertexShader(l->dev->dev, ID3D10Blob_GetBufferPointer(vb), ID3D10Blob_GetBufferSize(vb), NULL, &p->vs);
    HRESULT hr2 = ID3D11Device_CreatePixelShader(l->dev->dev, ID3D10Blob_GetBufferPointer(pb), ID3D10Blob_GetBufferSize(pb), NULL, &p->ps);

    D3D11_BLEND_DESC bd;
    memset(&bd, 0, sizeof bd);
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    bd.RenderTarget[0].BlendEnable = (blend != NK_DRAW_REPLACE) ? TRUE : FALSE;
    D3D11_BLEND_OP op = (blend == NK_DRAW_MAX) ? D3D11_BLEND_OP_MAX : D3D11_BLEND_OP_ADD;
    D3D11_BLEND dst = (blend == NK_DRAW_OVER) ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_ONE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlend = dst;
    bd.RenderTarget[0].BlendOp = op;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = dst;
    bd.RenderTarget[0].BlendOpAlpha = op;
    HRESULT hr3 = ID3D11Device_CreateBlendState(l->dev->dev, &bd, &p->blend);

    if (FAILED(hr1) || FAILED(hr2) || FAILED(hr3)) {
        nk_d3d_free((uint64_t)(uintptr_t)p);
        return 0;
    }
    return (uint64_t)(uintptr_t)p;
}

uint64_t nk_d3d_new_buffer(uint64_t device, uint64_t bytes) {
    NkDevice *d = (NkDevice *)(uintptr_t)device;
    // ByteWidth is UINT; reject rather than wrap or allocate an oversized CPU mirror.
    if (!d || d->hdr.tag != NK_OBJ_DEVICE || bytes == 0 || bytes > UINT32_MAX - 15ULL) return 0;
    uint64_t aligned = (bytes + 15ULL) & ~15ULL;
    NkBuffer *b = (NkBuffer *)calloc(1, sizeof(NkBuffer));
    if (!b) return 0;
    b->hdr.tag = NK_OBJ_BUFFER;
    b->hdr.refs = 1;
    b->dev = d;
    nk_obj_retain(&d->hdr);
    b->size = aligned;
    b->cpu_data = (uint8_t *)calloc(1, (size_t)aligned);
    if (!b->cpu_data) {
        nk_d3d_free((uint64_t)(uintptr_t)b);
        return 0;
    }
    D3D11_BUFFER_DESC bd;
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = (UINT)aligned;
    // CPUAccessFlags and RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS are mutually
    // exclusive. Keep our existing CPU mirror and upload via UpdateSubresource.
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    bd.CPUAccessFlags = 0;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    if (FAILED(ID3D11Device_CreateBuffer(d->dev, &bd, NULL, &b->gpu_buf))) {
        nk_d3d_free((uint64_t)(uintptr_t)b);
        return 0;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC sd;
    memset(&sd, 0, sizeof sd);
    sd.Format = DXGI_FORMAT_R32_TYPELESS;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    sd.BufferEx.FirstElement = 0;
    sd.BufferEx.NumElements = (UINT)(aligned / 4);
    sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
    if (FAILED(ID3D11Device_CreateShaderResourceView(d->dev, (ID3D11Resource *)b->gpu_buf, &sd, &b->srv))) {
        nk_d3d_free((uint64_t)(uintptr_t)b);
        return 0;
    }
    b->dirty = 1;
    InterlockedAdd64((volatile LONG64 *)&d->allocated_bytes, (LONG64)aligned);
    b->accounted_bytes = aligned;
    return (uint64_t)(uintptr_t)b;
}

uint64_t nk_d3d_buffer_ptr(uint64_t buffer, uint64_t *out_len) {
    NkBuffer *b = (NkBuffer *)(uintptr_t)buffer;
    if (!b || b->hdr.tag != NK_OBJ_BUFFER) {
        if (out_len) *out_len = 0;
        return 0;
    }
    b->dirty = 1;
    if (out_len) *out_len = b->size;
    return (uint64_t)(uintptr_t)b->cpu_data;
}

uint32_t nk_d3d_max_size(uint64_t device) {
    NkDevice *d = (NkDevice *)(uintptr_t)device;
    if (!d || d->hdr.tag != NK_OBJ_DEVICE) return 0;
    return 16384;
}

uint64_t nk_d3d_memory(uint64_t device) {
    NkDevice *d = (NkDevice *)(uintptr_t)device;
    if (!d || d->hdr.tag != NK_OBJ_DEVICE) return 0;
    return (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)&d->allocated_bytes, 0, 0);
}

uint64_t nk_d3d_new_texture(uint64_t device, uint32_t format, uint32_t w, uint32_t h, uint32_t mips, uint32_t target) {
    NkDevice *d = (NkDevice *)(uintptr_t)device;
    if (!d || d->hdr.tag != NK_OBJ_DEVICE || w == 0 || h == 0 || w > 16384 || h > 16384) return 0;
    NkTexture *t = (NkTexture *)calloc(1, sizeof(NkTexture));
    if (!t) return 0;
    t->hdr.tag = NK_OBJ_TEXTURE;
    t->hdr.refs = 1;
    t->dev = d;
    nk_obj_retain(&d->hdr);
    t->width = w;
    t->height = h;
    t->format = format;
    t->mips = mips ? 1 : 0;
    t->is_target = target ? 1 : 0;

    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof td);
    td.Width = w;
    td.Height = h;
    td.MipLevels = mips ? 0 : 1;
    td.ArraySize = 1;
    td.Format = dxgi_of(format);
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (target || mips) td.BindFlags |= D3D11_BIND_RENDER_TARGET;
    if (mips) td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;

    if (FAILED(ID3D11Device_CreateTexture2D(d->dev, &td, NULL, &t->tex))) {
        nk_d3d_free((uint64_t)(uintptr_t)t);
        return 0;
    }
    if (FAILED(ID3D11Device_CreateShaderResourceView(d->dev, (ID3D11Resource *)t->tex, NULL, &t->srv))) {
        nk_d3d_free((uint64_t)(uintptr_t)t);
        return 0;
    }
    if (target) {
        if (FAILED(ID3D11Device_CreateRenderTargetView(d->dev, (ID3D11Resource *)t->tex, NULL, &t->rtv))) {
            nk_d3d_free((uint64_t)(uintptr_t)t);
            return 0;
        }
    }
    // Count the full chain, including narrow levels where one side stays 1.
    for (;;) {
        t->bytes += (uint64_t)w * h * bpp_of(format);
        if (!mips || (w == 1 && h == 1)) break;
        if (w > 1) w /= 2;
        if (h > 1) h /= 2;
    }
    InterlockedAdd64((volatile LONG64 *)&d->allocated_bytes, (LONG64)t->bytes);
    return (uint64_t)(uintptr_t)t;
}

uint32_t nk_d3d_write_texture(uint64_t texture, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t *bytes, uint64_t len) {
    NkTexture *t = (NkTexture *)(uintptr_t)texture;
    if (!t || t->hdr.tag != NK_OBJ_TEXTURE || !bytes) return 0;
    uint64_t each = bpp_of(t->format);
    if (w == 0 || h == 0 || x > t->width || y > t->height || w > t->width - x || h > t->height - y || len < (uint64_t)w * (uint64_t)h * each) return 0;
    D3D11_BOX box = { x, y, 0, x + w, y + h, 1 };
    EnterCriticalSection(&t->dev->lock);
    ID3D11DeviceContext_UpdateSubresource(t->dev->ctx, (ID3D11Resource *)t->tex, 0, &box, bytes, (UINT)(w * each), 0);
    LeaveCriticalSection(&t->dev->lock);
    return 1;
}

uint32_t nk_d3d_read_texture(uint64_t texture, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *out, uint64_t len) {
    NkTexture *t = (NkTexture *)(uintptr_t)texture;
    if (!t || t->hdr.tag != NK_OBJ_TEXTURE || !out) return 0;
    uint64_t each = bpp_of(t->format);
    if (w == 0 || h == 0 || x > t->width || y > t->height || w > t->width - x || h > t->height - y || len < (uint64_t)w * (uint64_t)h * each) return 0;

    D3D11_TEXTURE2D_DESC sd;
    memset(&sd, 0, sizeof sd);
    sd.Width = w;
    sd.Height = h;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = dxgi_of(t->format);
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = NULL;
    if (FAILED(ID3D11Device_CreateTexture2D(t->dev->dev, &sd, NULL, &staging)) || !staging) return 0;

    D3D11_BOX box = { x, y, 0, x + w, y + h, 1 };
    D3D11_MAPPED_SUBRESOURCE map;
    memset(&map, 0, sizeof map);
    EnterCriticalSection(&t->dev->lock);
    ID3D11DeviceContext_CopySubresourceRegion(t->dev->ctx, (ID3D11Resource *)staging, 0, 0, 0, 0, (ID3D11Resource *)t->tex, 0, &box);
    HRESULT hr = ID3D11DeviceContext_Map(t->dev->ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &map);
    if (SUCCEEDED(hr)) {
        uint64_t line = (uint64_t)w * each;
        for (uint32_t row = 0; row < h; row++) {
            memcpy(out + (uint64_t)row * line, (const uint8_t *)map.pData + (uint64_t)row * map.RowPitch, (size_t)line);
        }
        ID3D11DeviceContext_Unmap(t->dev->ctx, (ID3D11Resource *)staging, 0);
    }
    LeaveCriticalSection(&t->dev->lock);
    ID3D11Texture2D_Release(staging);
    return SUCCEEDED(hr) ? 1 : 0;
}

uint64_t nk_d3d_new_commands(uint64_t queue) {
    NkQueue *q = (NkQueue *)(uintptr_t)queue;
    if (!q || q->hdr.tag != NK_OBJ_QUEUE) return 0;
    NkCommands *c = (NkCommands *)calloc(1, sizeof(NkCommands));
    if (!c) return 0;
    c->hdr.tag = NK_OBJ_COMMANDS;
    c->hdr.refs = 1;
    c->dev = q->dev;
    nk_obj_retain(&q->dev->hdr);
    D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0 };
    if (FAILED(ID3D11Device_CreateQuery(q->dev->dev, &qd, &c->done)) || !c->done) {
        nk_d3d_free((uint64_t)(uintptr_t)c);
        return 0;
    }
    // Optional hardware timing. One interval per device avoids nested disjoint queries
    // when a worker generates mipmaps while the UI records a frame.
    EnterCriticalSection(&c->dev->lock);
    if (!c->dev->timing_active) {
        D3D11_QUERY_DESC timestamp = { D3D11_QUERY_TIMESTAMP, 0 };
        D3D11_QUERY_DESC disjoint = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
        if (SUCCEEDED(ID3D11Device_CreateQuery(c->dev->dev, &disjoint, &c->disjoint)) && c->disjoint &&
            SUCCEEDED(ID3D11Device_CreateQuery(c->dev->dev, &timestamp, &c->start)) && c->start &&
            SUCCEEDED(ID3D11Device_CreateQuery(c->dev->dev, &timestamp, &c->finish)) && c->finish) {
            c->timing_open = 1;
            c->dev->timing_active = 1;
            ID3D11DeviceContext_Begin(c->dev->ctx, (ID3D11Asynchronous *)c->disjoint);
            ID3D11DeviceContext_End(c->dev->ctx, (ID3D11Asynchronous *)c->start);
        }
    }
    LeaveCriticalSection(&c->dev->lock);
    return (uint64_t)(uintptr_t)c;
}

uint64_t nk_d3d_new_pass(uint64_t commands, uint64_t target, uint32_t clear, double r, double g, double b, double a) {
    NkCommands *c = (NkCommands *)(uintptr_t)commands;
    NkTexture *t = (NkTexture *)(uintptr_t)target;
    if (!c || c->hdr.tag != NK_OBJ_COMMANDS || !t || t->hdr.tag != NK_OBJ_TEXTURE || !t->rtv) return 0;
    NkPass *p = (NkPass *)calloc(1, sizeof(NkPass));
    if (!p) return 0;
    p->hdr.tag = NK_OBJ_PASS;
    p->hdr.refs = 1;
    p->cmds = c;
    p->target = t;
    nk_obj_retain(&c->hdr);
    nk_obj_retain(&t->hdr);

    EnterCriticalSection(&c->dev->lock);
    ID3D11DeviceContext *ctx = c->dev->ctx;
    // Unbind SRVs first so rendering to a texture previously bound as SRV never triggers hazard warnings.
    ID3D11ShaderResourceView *null_srvs[8] = {0};
    ID3D11DeviceContext_VSSetShaderResources(ctx, 0, 8, null_srvs);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 8, null_srvs);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &t->rtv, NULL);
    D3D11_VIEWPORT vp = { 0.0f, 0.0f, (float)t->width, (float)t->height, 0.0f, 1.0f };
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(ctx, c->dev->rs_none);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, c->dev->ds_none, 0);
    ID3D11DeviceContext_IASetInputLayout(ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11SamplerState *samps[4] = { c->dev->samp_clamp, c->dev->samp_wrap, c->dev->samp_mirror, c->dev->samp_border };
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 4, samps);
    ID3D11Buffer *cbs[3] = { c->dev->cb_frame, c->dev->cb_dots, c->dev->cb_offsets };
    ID3D11DeviceContext_VSSetConstantBuffers(ctx, 0, 3, cbs);
    ID3D11DeviceContext_PSSetConstantBuffers(ctx, 0, 3, cbs);
    if (clear) {
        float col[4] = { (float)r, (float)g, (float)b, (float)a };
        ID3D11DeviceContext_ClearRenderTargetView(ctx, t->rtv, col);
    }
    LeaveCriticalSection(&c->dev->lock);
    return (uint64_t)(uintptr_t)p;
}

void nk_d3d_pipeline(uint64_t pass, uint64_t pipe) {
    NkPass *p = (NkPass *)(uintptr_t)pass;
    NkPipeline *pl = (NkPipeline *)(uintptr_t)pipe;
    if (!p || p->hdr.tag != NK_OBJ_PASS || !pl || pl->hdr.tag != NK_OBJ_PIPELINE) return;
    p->pipe = pl;
    EnterCriticalSection(&p->cmds->dev->lock);
    ID3D11DeviceContext *ctx = p->cmds->dev->ctx;
    ID3D11DeviceContext_VSSetShader(ctx, pl->vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, pl->ps, NULL, 0);
    float bf[4] = { 0, 0, 0, 0 };
    ID3D11DeviceContext_OMSetBlendState(ctx, pl->blend, bf, 0xFFFFFFFF);
    LeaveCriticalSection(&p->cmds->dev->lock);
}

void nk_d3d_buffer(uint64_t pass, uint64_t buffer, uint64_t at, uint32_t slot) {
    NkPass *p = (NkPass *)(uintptr_t)pass;
    NkBuffer *b = (NkBuffer *)(uintptr_t)buffer;
    if (!p || p->hdr.tag != NK_OBJ_PASS || !b || b->hdr.tag != NK_OBJ_BUFFER || slot < 1 || slot > 4) return;
    p->bufs[slot] = b;
    p->buf_offsets[slot] = (uint32_t)at;
    EnterCriticalSection(&p->cmds->dev->lock);
    ID3D11DeviceContext *ctx = p->cmds->dev->ctx;
    if (b->dirty) {
        ID3D11DeviceContext_UpdateSubresource(ctx, (ID3D11Resource *)b->gpu_buf, 0, NULL, b->cpu_data, 0, 0);
        b->dirty = 0;
    }
    UINT srv_slot = slot - 1; // buffer(1..4) -> t0..t3
    ID3D11DeviceContext_VSSetShaderResources(ctx, srv_slot, 1, &b->srv);
    ID3D11DeviceContext_PSSetShaderResources(ctx, srv_slot, 1, &b->srv);
    LeaveCriticalSection(&p->cmds->dev->lock);
}

void nk_d3d_small(uint64_t pass, const uint8_t *bytes, uint64_t len, uint32_t slot) {
    NkPass *p = (NkPass *)(uintptr_t)pass;
    if (!p || p->hdr.tag != NK_OBJ_PASS || !bytes) return;
    if (slot == 0 && len >= 16) {
        memcpy(p->frame_bytes, bytes, 16);
        p->frame_dirty = 1;
    } else if (slot == 5 && len >= 48) {
        memset(p->dots_bytes, 0, 64);
        memcpy(p->dots_bytes, bytes, len > 64 ? 64 : (size_t)len);
        p->dots_dirty = 1;
    }
}

void nk_d3d_texture(uint64_t pass, uint64_t texture, uint32_t slot) {
    NkPass *p = (NkPass *)(uintptr_t)pass;
    NkTexture *t = (NkTexture *)(uintptr_t)texture;
    if (!p || p->hdr.tag != NK_OBJ_PASS || !t || t->hdr.tag != NK_OBJ_TEXTURE || slot > 2) return;
    p->texs[slot] = t;
    EnterCriticalSection(&p->cmds->dev->lock);
    UINT srv_slot = 4 + slot; // texture(0..2) -> t4..t6
    ID3D11DeviceContext_PSSetShaderResources(p->cmds->dev->ctx, srv_slot, 1, &t->srv);
    LeaveCriticalSection(&p->cmds->dev->lock);
}

static void upload_cb(ID3D11DeviceContext *ctx, ID3D11Buffer *cb, const void *data, size_t size) {
    D3D11_MAPPED_SUBRESOURCE map;
    if (SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
        memcpy(map.pData, data, size);
        ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)cb, 0);
    }
}

void nk_d3d_quads(uint64_t pass, uint32_t first, uint32_t count) {
    NkPass *p = (NkPass *)(uintptr_t)pass;
    if (!p || p->hdr.tag != NK_OBJ_PASS || count == 0) return;
    EnterCriticalSection(&p->cmds->dev->lock);
    ID3D11DeviceContext *ctx = p->cmds->dev->ctx;
    if (p->frame_dirty) {
        upload_cb(ctx, p->cmds->dev->cb_frame, p->frame_bytes, 16);
        p->frame_dirty = 0;
    }
    if (p->dots_dirty) {
        upload_cb(ctx, p->cmds->dev->cb_dots, p->dots_bytes, 64);
        p->dots_dirty = 0;
    }
    uint32_t offs[8] = { p->buf_offsets[1], p->buf_offsets[2], p->buf_offsets[3], p->buf_offsets[4], first, 0, 0, 0 };
    upload_cb(ctx, p->cmds->dev->cb_offsets, offs, sizeof offs);
    ID3D11DeviceContext_DrawInstanced(ctx, 4, count, 0, 0);
    LeaveCriticalSection(&p->cmds->dev->lock);
}

void nk_d3d_end_pass(uint64_t pass) {
    NkPass *p = (NkPass *)(uintptr_t)pass;
    if (!p || p->hdr.tag != NK_OBJ_PASS) return;
    EnterCriticalSection(&p->cmds->dev->lock);
    ID3D11RenderTargetView *null_rtv = NULL;
    ID3D11DeviceContext_OMSetRenderTargets(p->cmds->dev->ctx, 1, &null_rtv, NULL);
    LeaveCriticalSection(&p->cmds->dev->lock);
    nk_d3d_free(pass);
}

void nk_d3d_make_mips(uint64_t commands, uint64_t texture) {
    NkCommands *c = (NkCommands *)(uintptr_t)commands;
    NkTexture *t = (NkTexture *)(uintptr_t)texture;
    if (!c || c->hdr.tag != NK_OBJ_COMMANDS || !t || t->hdr.tag != NK_OBJ_TEXTURE || !t->mips || !t->srv) return;
    EnterCriticalSection(&c->dev->lock);
    ID3D11DeviceContext_GenerateMips(c->dev->ctx, t->srv);
    LeaveCriticalSection(&c->dev->lock);
}

uint32_t nk_d3d_copy_whole(uint64_t commands, uint64_t from, uint64_t to) {
    NkCommands *c = (NkCommands *)(uintptr_t)commands;
    NkTexture *a = (NkTexture *)(uintptr_t)from;
    NkTexture *b = (NkTexture *)(uintptr_t)to;
    if (!c || c->hdr.tag != NK_OBJ_COMMANDS || !a || a->hdr.tag != NK_OBJ_TEXTURE || !b || b->hdr.tag != NK_OBJ_TEXTURE) return 0;
    if (a->width != b->width || a->height != b->height || a->format != b->format) return 0;
    EnterCriticalSection(&c->dev->lock);
    ID3D11DeviceContext_CopySubresourceRegion(c->dev->ctx, (ID3D11Resource *)b->tex, 0, 0, 0, 0, (ID3D11Resource *)a->tex, 0, NULL);
    LeaveCriticalSection(&c->dev->lock);
    return 1;
}

void nk_d3d_commit(uint64_t commands) {
    NkCommands *c = (NkCommands *)(uintptr_t)commands;
    if (!c || c->hdr.tag != NK_OBJ_COMMANDS || c->submitted || c->status != 0) return;
    EnterCriticalSection(&c->dev->lock);
    HRESULT hr = ID3D11Device_GetDeviceRemovedReason(c->dev->dev);
    if (c->timing_open) {
        if (SUCCEEDED(hr)) {
            ID3D11DeviceContext_End(c->dev->ctx, (ID3D11Asynchronous *)c->finish);
            ID3D11DeviceContext_End(c->dev->ctx, (ID3D11Asynchronous *)c->disjoint);
        }
        c->timing_open = 0;
        c->dev->timing_active = 0;
    }
    if (SUCCEEDED(hr)) {
        // Flush only submits; completion must be observed through the event query.
        ID3D11DeviceContext_End(c->dev->ctx, (ID3D11Asynchronous *)c->done);
        c->submitted = 1;
    } else {
        c->status = 2;
    }
    LeaveCriticalSection(&c->dev->lock);
}

void nk_d3d_wait(uint64_t commands) {
    NkCommands *c = (NkCommands *)(uintptr_t)commands;
    if (!c || c->hdr.tag != NK_OBJ_COMMANDS || c->status != 0) return;
    if (!c->submitted) nk_d3d_commit(commands);
    const uint64_t begin = GetTickCount64();
    while (c->status == 0) {
        BOOL done = FALSE;
        EnterCriticalSection(&c->dev->lock);
        HRESULT hr = ID3D11DeviceContext_GetData(c->dev->ctx, (ID3D11Asynchronous *)c->done, &done, sizeof done, 0);
        HRESULT removed = ID3D11Device_GetDeviceRemovedReason(c->dev->dev);
        LeaveCriticalSection(&c->dev->lock);
        if (FAILED(hr) || FAILED(removed) || GetTickCount64() - begin >= 5000ULL) {
            c->status = 2;
        } else if (hr == S_OK && done) {
            c->status = 1;
        } else {
            Sleep(1);
        }
    }
    if (c->status == 1 && c->disjoint && c->start && c->finish) {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint;
        UINT64 start = 0, finish = 0;
        EnterCriticalSection(&c->dev->lock);
        HRESULT hd = ID3D11DeviceContext_GetData(c->dev->ctx, (ID3D11Asynchronous *)c->disjoint, &disjoint, sizeof disjoint, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        HRESULT hs = ID3D11DeviceContext_GetData(c->dev->ctx, (ID3D11Asynchronous *)c->start, &start, sizeof start, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        HRESULT hf = ID3D11DeviceContext_GetData(c->dev->ctx, (ID3D11Asynchronous *)c->finish, &finish, sizeof finish, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        LeaveCriticalSection(&c->dev->lock);
        if (hd == S_OK && hs == S_OK && hf == S_OK && !disjoint.Disjoint && disjoint.Frequency && finish >= start) {
            double ns = (double)(finish - start) * 1e9 / (double)disjoint.Frequency;
            if (ns >= 0.0 && ns < 1e12) c->gpu_ns = (uint64_t)ns;
        }
    }
}

uint32_t nk_d3d_state(uint64_t commands) {
    NkCommands *c = (NkCommands *)(uintptr_t)commands;
    if (!c || c->hdr.tag != NK_OBJ_COMMANDS) return 2;
    return c->status;
}

uint64_t nk_d3d_time_ns(uint64_t commands) {
    NkCommands *c = (NkCommands *)(uintptr_t)commands;
    // 0 = not timed or disjoint. Never report the CPU submission duration as GPU time.
    if (!c || c->hdr.tag != NK_OBJ_COMMANDS || c->status != 1) return 0;
    return c->gpu_ns;
}

void nk_d3d_free(uint64_t handle) {
    NkObj *o = (NkObj *)(uintptr_t)handle;
    if (!o) return;
    if (InterlockedDecrement(&o->refs) > 0) return;
    switch (o->tag) {
    case NK_OBJ_DEVICE: {
        NkDevice *d = (NkDevice *)o;
        if (d->cb_offsets) ID3D11Buffer_Release(d->cb_offsets);
        if (d->cb_dots)    ID3D11Buffer_Release(d->cb_dots);
        if (d->cb_frame)   ID3D11Buffer_Release(d->cb_frame);
        if (d->samp_border) ID3D11SamplerState_Release(d->samp_border);
        if (d->samp_mirror) ID3D11SamplerState_Release(d->samp_mirror);
        if (d->samp_wrap)   ID3D11SamplerState_Release(d->samp_wrap);
        if (d->samp_clamp)  ID3D11SamplerState_Release(d->samp_clamp);
        if (d->ds_none)    ID3D11DepthStencilState_Release(d->ds_none);
        if (d->rs_none)    ID3D11RasterizerState_Release(d->rs_none);
        if (d->ctx)        ID3D11DeviceContext_Release(d->ctx);
        if (d->dev)        ID3D11Device_Release(d->dev);
        DeleteCriticalSection(&d->lock);
        free(d);
        break;
    }
    case NK_OBJ_QUEUE: {
        NkQueue *q = (NkQueue *)o;
        nk_obj_release(&q->dev->hdr);
        free(q);
        break;
    }
    case NK_OBJ_LIBRARY: {
        NkLibrary *l = (NkLibrary *)o;
        if (l->vs_shape) ID3D10Blob_Release(l->vs_shape);
        if (l->ps_shape) ID3D10Blob_Release(l->ps_shape);
        if (l->vs_glyph) ID3D10Blob_Release(l->vs_glyph);
        if (l->ps_glyph) ID3D10Blob_Release(l->ps_glyph);
        if (l->vs_dot)   ID3D10Blob_Release(l->vs_dot);
        if (l->ps_dot)   ID3D10Blob_Release(l->ps_dot);
        if (l->vs_pen)   ID3D10Blob_Release(l->vs_pen);
        if (l->ps_pen)   ID3D10Blob_Release(l->ps_pen);
        if (l->vs_edge)  ID3D10Blob_Release(l->vs_edge);
        if (l->ps_edge)  ID3D10Blob_Release(l->ps_edge);
        nk_obj_release(&l->dev->hdr);
        free(l);
        break;
    }
    case NK_OBJ_PIPELINE: {
        NkPipeline *p = (NkPipeline *)o;
        if (p->blend) ID3D11BlendState_Release(p->blend);
        if (p->ps)    ID3D11PixelShader_Release(p->ps);
        if (p->vs)    ID3D11VertexShader_Release(p->vs);
        nk_obj_release(&p->dev->hdr);
        free(p);
        break;
    }
    case NK_OBJ_BUFFER: {
        NkBuffer *b = (NkBuffer *)o;
        InterlockedAdd64((volatile LONG64 *)&b->dev->allocated_bytes, -(LONG64)b->accounted_bytes);
        if (b->srv)     ID3D11ShaderResourceView_Release(b->srv);
        if (b->gpu_buf) ID3D11Buffer_Release(b->gpu_buf);
        free(b->cpu_data);
        nk_obj_release(&b->dev->hdr);
        free(b);
        break;
    }
    case NK_OBJ_TEXTURE: {
        NkTexture *t = (NkTexture *)o;
        if (!t->is_swapchain_back) {
            InterlockedAdd64((volatile LONG64 *)&t->dev->allocated_bytes, -(LONG64)t->bytes);
        }
        if (t->rtv) ID3D11RenderTargetView_Release(t->rtv);
        if (t->srv) ID3D11ShaderResourceView_Release(t->srv);
        if (t->tex) ID3D11Texture2D_Release(t->tex);
        nk_obj_release(&t->dev->hdr);
        free(t);
        break;
    }
    case NK_OBJ_COMMANDS: {
        NkCommands *c = (NkCommands *)o;
        // A failed encoding path can free without commit. Close the optional
        // interval so the next command may record its own timestamps.
        if (c->timing_open) {
            EnterCriticalSection(&c->dev->lock);
            ID3D11DeviceContext_End(c->dev->ctx, (ID3D11Asynchronous *)c->disjoint);
            c->dev->timing_active = 0;
            LeaveCriticalSection(&c->dev->lock);
        }
        if (c->finish) ID3D11Query_Release(c->finish);
        if (c->start) ID3D11Query_Release(c->start);
        if (c->disjoint) ID3D11Query_Release(c->disjoint);
        if (c->done) ID3D11Query_Release(c->done);
        nk_obj_release(&c->dev->hdr);
        free(c);
        break;
    }
    case NK_OBJ_PASS: {
        NkPass *p = (NkPass *)o;
        nk_obj_release(&p->target->hdr);
        nk_obj_release(&p->cmds->hdr);
        free(p);
        break;
    }
    default:
        break;
    }
}

// ---- Window swap chain integration for P6 ----

static void release_backbuffer(void) {
    if (g_back_tex) {
        nk_d3d_free((uint64_t)(uintptr_t)g_back_tex);
        g_back_tex = NULL;
    }
}

static int adapter_description(ID3D11Device *dev, DXGI_ADAPTER_DESC1 *desc) {
    IDXGIDevice *dxgi = NULL;
    IDXGIAdapter *base = NULL;
    IDXGIAdapter1 *adapter = NULL;
    int ok = SUCCEEDED(ID3D11Device_QueryInterface(dev, &IID_IDXGIDevice, (void **)&dxgi)) &&
             SUCCEEDED(IDXGIDevice_GetAdapter(dxgi, &base)) &&
             SUCCEEDED(IDXGIAdapter_QueryInterface(base, &IID_IDXGIAdapter1, (void **)&adapter)) &&
             SUCCEEDED(IDXGIAdapter1_GetDesc1(adapter, desc));
    if (adapter) IDXGIAdapter1_Release(adapter);
    if (base) IDXGIAdapter_Release(base);
    if (dxgi) IDXGIDevice_Release(dxgi);
    return ok;
}

// DXGI's primary Microsoft Basic adapter can have display outputs and no
// SOFTWARE flag. A successful HARDWARE request alone does not identify a GPU.
static int prefer_window_cpu(NkDevice *d) {
    DXGI_ADAPTER_DESC1 a = {0};
    int known = adapter_description(d->dev, &a);
    if (!known) memset(&a, 0, sizeof a);
    int warp = d->warp_requested || (known && a.VendorId == 0x1414 && a.DeviceId == 0x8c);
    int software = warp || (known && (a.Flags & DXGI_ADAPTER_FLAG_SOFTWARE));
    WCHAR mode[16] = {0};
    DWORD n = GetEnvironmentVariableW(L"NAPKIN_GPU", mode, 16);
    int force = n > 0 && n < 16 && (!wcscmp(mode, L"d3d") || !wcscmp(mode, L"refuse"));
    int cpu = software && !force;
    if (GetEnvironmentVariableW(L"NAPKIN_QA_SOCK", NULL, 0)) {
        char name[512] = {0}, escaped[1024];
        a.Description[127] = 0;
        WideCharToMultiByte(CP_UTF8, 0, a.Description, -1, name, sizeof name, NULL, NULL);
        size_t to = 0;
        for (size_t i = 0; name[i]; ++i) {
            if (name[i] == '"' || name[i] == '\\') escaped[to++] = '\\';
            escaped[to++] = (unsigned char)name[i] < 32 ? '?' : name[i];
        }
        escaped[to] = 0;
        fprintf(stderr, "NAPKIN_D3D {\"driver\":\"%s\",\"kind\":\"%s\",\"description\":\"%s\","
                "\"vendor_id\":%u,\"device_id\":%u,\"flags\":%u,\"feature_level\":%u,\"policy\":\"%s\"}\n",
                d->warp_requested ? "warp" : "hardware",
                warp ? "warp" : software ? "software" : known ? "non_software" : "unknown",
                escaped, a.VendorId, a.DeviceId, a.Flags, (UINT)ID3D11Device_GetFeatureLevel(d->dev),
                cpu ? "cpu" : "d3d");
        fflush(stderr);
    }
    return cpu;
}

int nk_d3d_win_software_cpu(void) {
    return g_software_cpu;
}

static int ensure_swapchain(uint32_t w, uint32_t h) {
    HWND hwnd = (HWND)(uintptr_t)nk_win_hwnd();
    if (!hwnd || w == 0 || h == 0 || g_present_failed || g_software_cpu) return 0;
    if (g_win_dev && FAILED(ID3D11Device_GetDeviceRemovedReason(g_win_dev->dev))) return 0;
    if (!g_win_dev) {
        uint64_t dh = nk_d3d_new_device();
        if (!dh) return 0;
        if (prefer_window_cpu((NkDevice *)(uintptr_t)dh)) {
            g_software_cpu = 1;
            nk_d3d_free(dh);
            return 0;
        }
        g_win_dev = (NkDevice *)(uintptr_t)dh;
        g_win_queue = (NkQueue *)(uintptr_t)nk_d3d_new_queue(dh);
    }
    if (!g_swapchain) {
        IDXGIDevice *dxgi_dev = NULL;
        IDXGIAdapter *adapter = NULL;
        IDXGIFactory2 *factory = NULL;
        if (FAILED(ID3D11Device_QueryInterface(g_win_dev->dev, &IID_IDXGIDevice, (void **)&dxgi_dev))) return 0;
        if (FAILED(IDXGIDevice_GetAdapter(dxgi_dev, &adapter))) { IDXGIDevice_Release(dxgi_dev); return 0; }
        if (FAILED(IDXGIAdapter_GetParent(adapter, &IID_IDXGIFactory2, (void **)&factory))) {
            IDXGIAdapter_Release(adapter); IDXGIDevice_Release(dxgi_dev); return 0;
        }
        DXGI_SWAP_CHAIN_DESC1 scd;
        memset(&scd, 0, sizeof scd);
        scd.Width = w;
        scd.Height = h;
        scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.SampleDesc.Count = 1;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.BufferCount = 2;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        HRESULT hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)g_win_dev->dev, hwnd, &scd, NULL, NULL, &g_swapchain);
        if (FAILED(hr)) {
            scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)g_win_dev->dev, hwnd, &scd, NULL, NULL, &g_swapchain);
        }
        IDXGIFactory2_Release(factory);
        IDXGIAdapter_Release(adapter);
        IDXGIDevice_Release(dxgi_dev);
        if (FAILED(hr) || !g_swapchain) return 0;
        g_sc_w = w;
        g_sc_h = h;
    } else if (g_sc_w != w || g_sc_h != h) {
        release_backbuffer();
        EnterCriticalSection(&g_win_dev->lock);
        ID3D11DeviceContext_ClearState(g_win_dev->ctx);
        ID3D11DeviceContext_Flush(g_win_dev->ctx);
        HRESULT hr = IDXGISwapChain1_ResizeBuffers(g_swapchain, 0, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
        LeaveCriticalSection(&g_win_dev->lock);
        if (FAILED(hr)) return 0;
        g_sc_w = w;
        g_sc_h = h;
    }
    if (!g_back_tex) {
        ID3D11Texture2D *bb = NULL;
        if (FAILED(IDXGISwapChain1_GetBuffer(g_swapchain, 0, &IID_ID3D11Texture2D, (void **)&bb)) || !bb) return 0;
        ID3D11RenderTargetView *rtv = NULL;
        if (FAILED(ID3D11Device_CreateRenderTargetView(g_win_dev->dev, (ID3D11Resource *)bb, NULL, &rtv))) {
            ID3D11Texture2D_Release(bb);
            return 0;
        }
        NkTexture *t = (NkTexture *)calloc(1, sizeof(NkTexture));
        if (!t) {
            ID3D11RenderTargetView_Release(rtv);
            ID3D11Texture2D_Release(bb);
            return 0;
        }
        t->hdr.tag = NK_OBJ_TEXTURE;
        t->hdr.refs = 1;
        t->dev = g_win_dev;
        nk_obj_retain(&g_win_dev->hdr);
        t->tex = bb;
        t->rtv = rtv;
        t->width = w;
        t->height = h;
        t->format = NK_PX_COLOR;
        t->is_target = 1;
        t->is_swapchain_back = 1;
        g_back_tex = t;
    }
    return 1;
}

uint64_t nk_d3d_win_device(void) {
    if (!g_win_dev) {
        uint32_t w = 0, h = 0; double s = 1.0;
        nk_win_metrics(&w, &h, &s);
        if (w == 0 || h == 0) { w = 1440; h = 900; }
        ensure_swapchain(w, h);
    }
    return (uint64_t)(uintptr_t)g_win_dev;
}

uint64_t nk_d3d_win_queue(void) {
    if (!g_win_queue) nk_d3d_win_device();
    return (uint64_t)(uintptr_t)g_win_queue;
}

uint64_t nk_d3d_win_next_drawable(uint32_t *out_w, uint32_t *out_h) {
    uint32_t w = 0, h = 0; double s = 1.0;
    nk_win_metrics(&w, &h, &s);
    if (w == 0 || h == 0) return 0;
    if (!ensure_swapchain(w, h) || !g_back_tex) return 0;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return (uint64_t)(uintptr_t)g_back_tex;
}

int nk_d3d_win_present(void) {
    if (!g_swapchain) return 0;
    HRESULT hr = IDXGISwapChain1_Present(g_swapchain, 1, 0);
    if (hr == S_OK) return 1;
    if (SUCCEEDED(hr) || hr == DXGI_ERROR_WAS_STILL_DRAWING) return 2; // occluded/not displayed
    // Keep borrowed device/queue handles valid until Frames releases its GPU.
    // Refuse subsequent drawables so the Blood failure counter selects the DIB.
    g_present_failed = 1;
    return 0;
}

int nk_d3d_win_has_swapchain(void) {
    return g_swapchain != NULL;
}

void nk_d3d_win_shutdown(void) {
    release_backbuffer();
    if (g_win_dev && g_swapchain) {
        EnterCriticalSection(&g_win_dev->lock);
        ID3D11DeviceContext_ClearState(g_win_dev->ctx);
        ID3D11DeviceContext_Flush(g_win_dev->ctx);
        LeaveCriticalSection(&g_win_dev->lock);
    }
    if (g_swapchain) {
        IDXGISwapChain1_Release(g_swapchain);
        g_swapchain = NULL;
    }
    if (g_win_queue) {
        nk_d3d_free((uint64_t)(uintptr_t)g_win_queue);
        g_win_queue = NULL;
    }
    if (g_win_dev) {
        nk_d3d_free((uint64_t)(uintptr_t)g_win_dev);
        g_win_dev = NULL;
    }
    g_sc_w = 0;
    g_sc_h = 0;
    g_present_failed = 0;
    g_software_cpu = 0;
}
#endif
