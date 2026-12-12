/* Frame generation for the D3D12 backend, at the game's own resolution (no upscaling): NVIDIA DLSS frame generation
 * through Streamline (rsx_sl.cpp) or AMD FSR frame generation (FSR API, swap chain proxy). One setting picks it:
 * FRAME_GEN=off|dlss|fsr (in-game Settings > Frame Generation; default off). See rsx_dlss.h.
 *
 * Both get the same inputs from here, per presented gameplay frame:
 *   1. the scene depth (copied right after the last scene draw) -> R32F,
 *   2. per-pixel motion vectors from the camera (camera reprojection, compute pass),
 *   3. the pre-HUD scene (copied right after the composite), so generation keeps the HUD undistorted,
 *   4. the camera (matrix, planes, axes, movement).
 * The back buffer itself is never changed. Frame generation is off for menus, loading screens and videos. */
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#ifdef PS3RECOMP_FFX
#include "api/include/ffx_api.h"
#include "api/include/dx12/ffx_api_dx12.h"
#include "framegeneration/include/ffx_framegeneration.h"
#include "framegeneration/include/dx12/ffx_api_framegeneration_dx12.h"
#include <dxgi1_6.h>
#endif
#include "rsx_dlss.h"
#ifdef PS3RECOMP_SL
#include "rsx_sl.h"
#endif
extern "C" int rsx_fglat_on(void);                       /* rsx_fgprobe.cpp (FG_LATENCY / FG_SHOT) */
extern "C" void rsx_fglat_next_is_generated(int gen);

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace {

/* ---------------------------------------------------------------- configuration */
struct Cfg {
    int mode = 0;            /* 1: a frame generation is on (its inputs are prepared) */
    int mv = 1, mvfix = 1, probe = 0;
    int fg = 0;              /* FRAME_GEN=fsr: AMD FSR frame generation */
    int sl_fg = 0;           /* FRAME_GEN=dlss: NVIDIA DLSS frame generation (rsx_sl.cpp) */
};
Cfg g;
int g_cfg_loaded = 0;
#define TAG (g.fg ? "[FSR]" : "[DLSS]")

void cfg_load()
{
    if (g_cfg_loaded) return;
    g_cfg_loaded = 1;
    const int c = rsx_fg_choice();
    g.sl_fg = c == 2; g.fg = c == 1;
    const char* e;
    if ((e = getenv("DLSS_MV")) && *e == '0') g.mv = 0;
    if ((e = getenv("DLSS_MVFIX")) && *e == '0') g.mvfix = 0;
    if ((e = getenv("DLSS_PROBE")) && *e) g.probe = atoi(e) > 0 ? atoi(e) : 1;
#ifndef PS3RECOMP_SL
    if (g.sl_fg) { g.sl_fg = 0; fprintf(stderr, "[DLSS] DLSS frame generation asked for, but this build has no Streamline (no sl-sdk folder at build time) -- off%c", 10); }
#endif
#ifndef PS3RECOMP_FFX
    if (g.fg) { g.fg = 0; fprintf(stderr, "[FSR] FSR frame generation asked for, but this build has no AMD FSR (no fsr-sdk folder at build time) -- off%c", 10); }
#endif
    g.mode = g.fg || g.sl_fg;
}

/* ---------------------------------------------------------------- state */
ID3D12Device* s_dev = nullptr;
int s_fgo_ok = 0, s_failed = 0;             /* s_fgo_ok: the frame generation inputs are ready to be made */
/* FSR frame generation: a copy of this frame's pre-HUD scene (AMD reads it after this frame's command list) */
ID3D12Resource* s_hudless = nullptr;
D3D12_RESOURCE_STATES s_hudless_st = D3D12_RESOURCE_STATE_COPY_DEST;
int s_hudless_ok = 0;                       /* s_hudless holds this frame's HUD-less image */
ID3D12Resource* s_hl_cur = nullptr;         /* this frame's HUD-less image for DLSS-G (s_in), or null */
float s_c2p[16]; int s_c2p_ok = 0;          /* this clip -> last frame's clip (camera motion), column vectors */
#ifdef PS3RECOMP_FFX
/* AMD FSR API (amd_fidelityfx_loader_dx12.dll, loaded at run time; it loads the frame generation DLLs) */
PfnFfxCreateContext p_ffxCreate = nullptr;
PfnFfxDestroyContext p_ffxDestroy = nullptr;
PfnFfxQuery p_ffxQuery = nullptr;
PfnFfxDispatch p_ffxDispatch = nullptr;
PfnFfxConfigure p_ffxConfigure = nullptr;
/* frame generation: AMD's swap chain proxy (wraps the port's swap chain) + the generation context */
ffxContext s_fg_sc = nullptr, s_fg = nullptr;
IDXGISwapChain4* s_fg_swap = nullptr;
uint64_t s_fg_frame = 0;
float s_cam_pos[3] = {0, 0, 0};             /* the camera's position, summed from its per-frame moves */
const char* s_fg_provider = "?";

/* amd_fidelityfx_loader_dx12.dll next to the exe, else in ..\\..\\fsr-sdk\\Kits\\FidelityFX\\signedbin (FSR_DLL_DIR overrides). That
 * folder also goes on the DLL search path: the loader loads the effect DLLs by name. */
int ffx_load()
{
    static int done = 0, ok = 0;
    if (done) return ok;
    done = 1;
    wchar_t exe_dir[MAX_PATH], dir[MAX_PATH], path[MAX_PATH + 64];
    GetModuleFileNameW(nullptr, exe_dir, MAX_PATH);
    if (wchar_t* sl = wcsrchr(exe_dir, L'\\')) *sl = 0;
    const char* fd = getenv("FSR_DLL_DIR");
    if (fd && *fd) MultiByteToWideChar(CP_ACP, 0, fd, -1, dir, MAX_PATH);
    else _snwprintf(dir, MAX_PATH, L"%ls\\..\\..\\fsr-sdk\\Kits\\FidelityFX\\signedbin", exe_dir);
    HMODULE h = nullptr;
    _snwprintf(path, MAX_PATH + 64, L"%ls\\amd_fidelityfx_loader_dx12.dll", exe_dir);
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) h = LoadLibraryW(path);
    if (!h) {
        SetDllDirectoryW(dir);
        _snwprintf(path, MAX_PATH + 64, L"%ls\\amd_fidelityfx_loader_dx12.dll", dir);
        h = LoadLibraryW(path);
    }
    if (h) {
        p_ffxCreate = (PfnFfxCreateContext)(void*)GetProcAddress(h, "ffxCreateContext");
        p_ffxDestroy = (PfnFfxDestroyContext)(void*)GetProcAddress(h, "ffxDestroyContext");
        p_ffxQuery = (PfnFfxQuery)(void*)GetProcAddress(h, "ffxQuery");
        p_ffxDispatch = (PfnFfxDispatch)(void*)GetProcAddress(h, "ffxDispatch");
        p_ffxConfigure = (PfnFfxConfigure)(void*)GetProcAddress(h, "ffxConfigure");
    }
    ok = h && p_ffxCreate && p_ffxDestroy && p_ffxQuery && p_ffxDispatch && p_ffxConfigure;
    if (!ok) fprintf(stderr, "[FSR] amd_fidelityfx_loader_dx12.dll not found or incomplete (next to the exe or in %ls)%c", dir, 10);
    return ok;
}
#endif
uint32_t s_render_w = 0, s_render_h = 0;   /* the size the game renders at (= the back buffer) */

void fail(const char* what, long long code)
{
    fprintf(stderr, "%s %s failed (0x%llX) -- frame generation off for this run%c", TAG, what, (unsigned long long)code, 10);
    s_failed = 1;
}

/* ---------------------------------------------------------------- per-batch state (record -> exec) */
struct Batch {
    uint32_t qualifying = 0;             /* main-scene draws in the frame */
    uint32_t last_q = 0xFFFFFFFFu;       /* record index of the batch's last main-scene draw */
    uint32_t composite = 0xFFFFFFFFu;    /* record index of the full-screen draw that puts the finished scene on the
                                          * display buffer (after it: only the HUD) */
    uint32_t zeta = 0;                   /* main depth surface (guest offset) */
    int cam_valid = 0; float cam[16] = {0};   /* camera-relative world -> D3D clip, row-major */
    int delta_valid = 0; float delta[3] = {0}; /* camera movement since the previous presented frame */
};
Batch s_rec, s_exec;
float s_prev_cam[16]; int s_prev_cam_valid = 0;
std::map<uint32_t, uint32_t> s_zeta_votes;

/* ---------------------------------------------------------------- camera (record side)
 * inFamous renders camera-relative. Its scene vertex programs compute
 *     r   = c256 * v.x + c257 * v.y + c258 * v.z + c259      object -> camera-relative world (columns)
 *     pos = c263 * r.x + c264 * r.y + c265 * r.z + c266 * r.w   projection x camera rotation (columns)
 * so the camera matrix is the most common c263..c266 of the frame's scene draws, and the camera's movement between
 * two frames is how far every STATIC object's c259 (its position relative to the camera) shifted: t_prev - t_cur.
 * Objects are matched across frames by program, material, vertex count and orientation (c256..c258); the shift
 * most of them agree on wins, so moving cars and people do not disturb it. */
struct CamVote { uint32_t n; float m[16]; float zs, zo; };
std::map<uint64_t, CamVote> s_cam_votes;
struct ObjT { float t[3]; uint32_t n; };
std::map<uint64_t, ObjT> s_obj_cur, s_obj_prev;
int s_obj_prev_valid = 0;

uint64_t fnv(const void* p, size_t n, uint64_t h = 1469598103934665603ull)
{
    const unsigned char* b = (const unsigned char*)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    return h;
}
inline int uses(const uint32_t* cu, int i) { return (cu[i >> 5] >> (i & 31)) & 1u; }

void cam_note(const rsx_dlss_draw_info* di)
{
    if (!di->cuse || !di->consts) return;
    const float* c = di->consts;
    if (uses(di->cuse, 263) && uses(di->cuse, 264) && uses(di->cuse, 265) && uses(di->cuse, 266)) {
        const uint64_t h = fnv(c + 263 * 4, 64);
        CamVote& v = s_cam_votes[h];
        if (!v.n) {   /* columns c263..c266 -> row-major rows; z lane through the draw's viewport epilogue */
            for (int r = 0; r < 4; r++) for (int k = 0; k < 4; k++) v.m[r * 4 + k] = c[(263 + k) * 4 + r];
            v.zs = di->posscale[2]; v.zo = di->posoffset[2];
        }
        v.n++;
    }
    if (uses(di->cuse, 256) && uses(di->cuse, 257) && uses(di->cuse, 258) && uses(di->cuse, 259) && c[259 * 4 + 3] == 1.0f) {
        uint64_t h = fnv(c + 256 * 4, 48);                 /* orientation/scale columns */
        h = fnv(&di->vs_hash, 4, h); h = fnv(&di->fp_addr, 4, h); h = fnv(&di->vcount, 4, h);
        ObjT& o = s_obj_cur[h];
        if (!o.n) { o.t[0] = c[259 * 4 + 0]; o.t[1] = c[259 * 4 + 1]; o.t[2] = c[259 * 4 + 2]; }
        o.n++;
    }
}

/* The frame's camera and its movement since the previous presented frame. */
void cam_finish(Batch& b)
{
    b.cam_valid = 0; b.delta_valid = 0;
    const CamVote* best = nullptr; uint32_t total = 0;
    for (const auto& kv : s_cam_votes) { total += kv.second.n; if (!best || kv.second.n > best->n) best = &kv.second; }
    if (best && best->n >= 20 && best->n * 4 >= total) {
        memcpy(b.cam, best->m, sizeof b.cam);
        for (int k = 0; k < 4; k++) b.cam[8 + k] = best->zs * best->m[8 + k] + best->zo * best->m[12 + k];   /* GL z -> D3D z */
        b.cam_valid = 1;
    }
    if (s_obj_prev_valid) {
        std::vector<std::array<float, 3>> d;
        for (const auto& kv : s_obj_cur) {
            if (kv.second.n != 1) continue;                    /* instanced copies are ambiguous */
            auto it = s_obj_prev.find(kv.first);
            if (it == s_obj_prev.end() || it->second.n != 1) continue;
            d.push_back({ it->second.t[0] - kv.second.t[0], it->second.t[1] - kv.second.t[1], it->second.t[2] - kv.second.t[2] });
        }
        if (d.size() >= 8) {   /* the shift most matched objects agree on (within 0.5 cm) */
            size_t bi = 0, bn = 0;
            for (size_t i = 0; i < d.size(); i += (d.size() > 400 ? d.size() / 400 : 1)) {
                size_t n = 0;
                for (const auto& e : d)
                    if (fabsf(e[0] - d[i][0]) < 0.5f && fabsf(e[1] - d[i][1]) < 0.5f && fabsf(e[2] - d[i][2]) < 0.5f) n++;
                if (n > bn) { bn = n; bi = i; }
            }
            if (bn >= 6 && bn * 3 >= d.size()) {
                double s[3] = {0, 0, 0}; size_t n = 0;
                for (const auto& e : d)
                    if (fabsf(e[0] - d[bi][0]) < 0.5f && fabsf(e[1] - d[bi][1]) < 0.5f && fabsf(e[2] - d[bi][2]) < 0.5f) {
                        s[0] += e[0]; s[1] += e[1]; s[2] += e[2]; n++; }
                for (int k = 0; k < 3; k++) b.delta[k] = (float)(s[k] / (double)n);
                b.delta_valid = 1;
            }
            static int nlog = 0;
            if (nlog < 12 || (nlog % 600) == 0)
                fprintf(stderr, "[DLSS] camera: %s, moved %s (%.2f %.2f %.2f cm; %zu of %zu matched objects agree)%c",
                        b.cam_valid ? "found" : "NOT found", b.delta_valid ? "ok" : "UNKNOWN",
                        b.delta[0], b.delta[1], b.delta[2], bn, d.size(), 10);
            nlog++;
        }
    }
    s_obj_prev.swap(s_obj_cur); s_obj_cur.clear();
    s_obj_prev_valid = 1;
    s_cam_votes.clear();
}

/* ---------------------------------------------------------------- probe (one gameplay frame's constants) */
struct ProbeDraw { rsx_dlss_draw_info di; int q; std::vector<std::pair<int, std::vector<float>>> c; };
std::vector<ProbeDraw> s_pd;
std::map<int, std::string> s_pvs;
uint32_t s_pframe = 0xFFFFFFFFu; uint32_t s_pq = 0; int s_pstate = 0, s_pskip = 0;

void probe_write()
{
    FILE* f = fopen("dlss_probe.txt", "w");
    if (!f) return;
    fprintf(f, "# DLSS probe: frame %u, %zu draws (q = main-scene draw)\n", s_pframe, s_pd.size());
    for (size_t i = 0; i < s_pd.size(); i++) {
        const ProbeDraw& p = s_pd[i]; const rsx_dlss_draw_info& d = p.di;
        fprintf(f, "d %zu vs=%d h=%08X q=%d rt=%X %ux%u z=%X %ux%u vp=%u,%u,%u,%u dt=%d dm=%d ct=%X mrt=%u bl=%d fp=%X vc=%u ps=%g,%g,%g po=%g,%g,%g\n",
                i, d.vs_idx, d.vs_hash, p.q, d.rt_off, d.rt_w, d.rt_h, d.zeta_off, d.zw, d.zh, d.vp_x, d.vp_y, d.vp_w, d.vp_h,
                d.depth_test, d.depth_mask, d.color_target, d.mrt, d.blend, d.fp_addr, d.vcount,
                d.posscale[0], d.posscale[1], d.posscale[2], d.posoffset[0], d.posoffset[1], d.posoffset[2]);
        for (const auto& c : p.c)
            fprintf(f, " c%d=%.9g,%.9g,%.9g,%.9g\n", c.first, c.second[0], c.second[1], c.second[2], c.second[3]);
    }
    fclose(f);
    for (const auto& v : s_pvs) {
        char name[64]; snprintf(name, sizeof name, "dlss_probe_vs_%d.hlsl", v.first);
        FILE* h = fopen(name, "w");
        if (h) { fwrite(v.second.data(), 1, v.second.size(), h); fclose(h); }
    }
    fprintf(stderr, "[DLSS] probe: wrote dlss_probe.txt (%zu draws) and %zu vertex programs%c", s_pd.size(), s_pvs.size(), 10);
}

void probe_draw(const rsx_dlss_draw_info* di, int q)
{
    if (di->frame != s_pframe) {
        if (s_pstate == 1 && !s_pd.empty()) { probe_write(); s_pstate = 2; s_pd.clear(); }
        else if (s_pstate == 0 && s_pq >= 300) { if (--s_pskip <= 0) s_pstate = 1; }
        s_pframe = di->frame; s_pq = 0;
    }
    s_pq += (uint32_t)q;
    if (s_pstate != 1 || s_pd.size() >= 60000) return;
    ProbeDraw p; p.di = *di; p.q = q;
    p.di.vs_src = nullptr; p.di.cuse = nullptr; p.di.consts = nullptr;
    if (di->cuse && di->consts)
        for (int i = 0; i < 512; i++)
            if ((di->cuse[i >> 5] >> (i & 31)) & 1u)
                p.c.push_back({ i, std::vector<float>(di->consts + i * 4, di->consts + i * 4 + 4) });
    s_pd.push_back(std::move(p));
    if (di->vs_src && di->vs_idx >= 0 && !s_pvs.count(di->vs_idx)) s_pvs[di->vs_idx] = di->vs_src;
}

/* ---------------------------------------------------------------- GPU resources */
/* s_in = the pre-HUD scene (taken right after the composite), or failing that the finished frame (HUD included). */
ID3D12Resource *s_in = nullptr, *s_mv = nullptr, *s_dz = nullptr;
D3D12_RESOURCE_STATES s_in_st, s_mv_st, s_dz_st;
ID3D12Resource* s_pdz = nullptr;           /* last frame's s_dz: checks the camera's motion vectors */
D3D12_RESOURCE_STATES s_pdz_st;
ID3D12Resource* s_zcopy = nullptr;       /* the scene depth, copied right after the last scene draw */
D3D12_RESOURCE_STATES s_zcopy_st;
uint32_t s_zc_w = 0, s_zc_h = 0;
int s_zsnap = 0;                          /* scene depth taken since the last frame-generation frame */
int s_csnap = 0;                          /* pre-HUD scene colour taken (into s_in) since the last one */
uint32_t s_res_w = 0, s_res_h = 0;
ID3D12DescriptorHeap* s_heap = nullptr;   /* 0 depth SRV, 1-2 UAV mv/dz, 3 unused UAV, 4-6 unused SRVs, 7 last frame's depth */
UINT s_heap_inc = 0;
ID3D12RootSignature* s_rs = nullptr;
ID3D12PipelineState* s_pso_mv = nullptr;

void release(ID3D12Resource*& r) { if (r) { r->Release(); r = nullptr; } }

ID3D12Resource* make_tex(DXGI_FORMAT fmt, uint32_t w, uint32_t h, D3D12_RESOURCE_FLAGS fl, D3D12_RESOURCE_STATES st)
{
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; rd.Width = w; rd.Height = h;
    rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.Format = fmt; rd.SampleDesc.Count = 1; rd.Flags = fl;
    ID3D12Resource* r = nullptr;
    if (FAILED(s_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, st, nullptr, IID_PPV_ARGS(&r)))) return nullptr;
    return r;
}

/* Constants: ic = inverse of this frame's camera, pv = last frame's camera x the camera move; dims.xy = render size
 * (dims.zw, opt.zw: jitter, always 0 here); opt.x = 0 no vectors, 1 camera only, 2 camera + fallback. pz = last
 * frame's depth. */
#define DLSS_HLSL_COMMON \
    "cbuffer K : register(b0) { float4 ic0, ic1, ic2, ic3; float4 pv0, pv1, pv2, pv3; float4 dims; float4 opt; float4 outd; };\n" \
    "Texture2D<float> pz : register(t4);\n" \
    /* relative distance error of a predicted last-frame depth zq against last frame's depth at pixel position pos, \
       best of the 2x2 texels around it (1 - z is proportional to 1 / distance here): .x its size (-1 = off-screen  \
       last frame), .y signed: > 0 = last frame had something nearer there (this point was hidden behind it) */ \
    "float2 zerr(float2 pos, float zq) {\n" \
    "  if (pos.x < 0 || pos.y < 0 || pos.x >= dims.x || pos.y >= dims.y) return float2(-1, 0);\n" \
    "  int2 i = (int2)floor(pos - 0.5); float2 b = float2(1e9, 0);\n" \
    "  [unroll] for (int k = 0; k < 4; k++) {\n" \
    "    float zp = pz.Load(int3(clamp(i + int2(k & 1, k >> 1), int2(0, 0), int2(dims.xy) - 1), 0));\n" \
    "    float s = (zq - zp) / max(1.0 - zp, 1e-7);\n" \
    "    if (abs(s) < b.x) b = float2(abs(s), s);\n" \
    "  }\n" \
    "  return b;\n" \
    "}\n" \
    /* camera reprojection of the pixel id (depth z): .xy motion (px, last frame - this frame, unjittered), .z the  \
       depth it had last frame, .w 0 if it was behind the camera. The sample at a pixel centre was rasterized with  \
       the jitter added, so its unjittered position is centre - jitter. */ \
    "float4 reproj(uint2 id, float z) {\n" \
    "  float2 pc = (float2(id) + 0.5) - dims.zw;\n" \
    "  float4 p = float4(pc.x / dims.x * 2.0 - 1.0, 1.0 - pc.y / dims.y * 2.0, z, 1.0);\n" \
    "  float4 w = float4(dot(ic0, p), dot(ic1, p), dot(ic2, p), dot(ic3, p));\n" \
    "  float4 q = float4(dot(pv0, w), dot(pv1, w), dot(pv2, w), dot(pv3, w));\n" \
    "  if (q.w <= 1e-6) return float4(0, 0, z, 0);\n" \
    "  float2 n = q.xy / q.w;\n" \
    "  return float4(float2((n.x * 0.5 + 0.5) * dims.x, (0.5 - n.y * 0.5) * dims.y) - pc, q.z / q.w, 1);\n" \
    "}\n" \
    /* the vector to use: the camera's, unless this point would have been in front of what last frame shows there  \
       (so it moved) while 'moved with the camera' (zero motion, same depth) fits -- the player character the camera \
       follows. Where last frame had something nearer in front, the point is newly visible and the camera's vector \
       is right. .z: 0 camera (fits), 1 zero motion, 2 camera (nothing fits: animated/moving), 3 camera (newly visible) */ \
    "float3 pick(uint2 id, float z) {\n" \
    "  float4 r = reproj(id, z);\n" \
    "  if (r.w == 0) return float3(0, 0, 2);\n" \
    "  if (z >= 1.0 || opt.x < 1.5) return float3(r.xy, 0);\n" \
    "  float2 pc = (float2(id) + 0.5) - dims.zw;\n" \
    "  float2 ec = zerr(pc + r.xy + opt.zw, r.z);\n" \
    "  if (ec.x < 0.02) return float3(r.xy, 0);\n" \
    "  if (ec.y > 0.0) return float3(r.xy, 3);\n" \
    "  float2 e0 = zerr(pc + opt.zw, z);\n" \
    "  if (e0.x >= 0.0 && e0.x < 0.005 && e0.x * 4.0 < ec.x) return float3(0, 0, 1);\n" \
    "  return float3(r.xy, 2);\n" \
    "}\n"

const char* kCS =
    DLSS_HLSL_COMMON
    "Texture2D<float> zt : register(t0);\n"
    "RWTexture2D<float2> mv : register(u0);\n"
    "RWTexture2D<float> dz : register(u1);\n"
    "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
    "  if (id.x >= (uint)dims.x || id.y >= (uint)dims.y) return;\n"
    "  float z = zt.Load(int3(id.xy, 0));\n"
    "  dz[id.xy] = z;\n"
    "  mv[id.xy] = opt.x > 0.5 ? pick(id.xy, z).xy : float2(0, 0);\n"
    "}\n";

int build_pipeline()
{
    if (s_pso_mv) return 1;
    /* root: [0] 44 constants b0, [1] SRV t0, [2] UAVs u0..u2, [3] SRVs t1..t4 */
    D3D12_DESCRIPTOR_RANGE r0 = {}; r0.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r0.NumDescriptors = 1;
    D3D12_DESCRIPTOR_RANGE r1 = {}; r1.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r1.NumDescriptors = 3;
    D3D12_DESCRIPTOR_RANGE r2 = {}; r2.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; r2.NumDescriptors = 4; r2.BaseShaderRegister = 1;
    D3D12_ROOT_PARAMETER p[4] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; p[0].Constants.Num32BitValues = 44;
    p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[1].DescriptorTable.NumDescriptorRanges = 1;
    p[1].DescriptorTable.pDescriptorRanges = &r0; p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[2].DescriptorTable.NumDescriptorRanges = 1;
    p[2].DescriptorTable.pDescriptorRanges = &r1; p[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[3].DescriptorTable.NumDescriptorRanges = 1;
    p[3].DescriptorTable.pDescriptorRanges = &r2; p[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rsd = {}; rsd.NumParameters = 4; rsd.pParameters = p;
    ID3DBlob *sig = nullptr, *err = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) {
        if (err) { fprintf(stderr, "[DLSS] root signature: %s%c", (const char*)err->GetBufferPointer(), 10); err->Release(); }
        return 0;
    }
    HRESULT hr = s_dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&s_rs));
    sig->Release();
    if (FAILED(hr)) return 0;
    const char* srcs[1] = { kCS };
    const char* names[1] = { "fg_mv" };
    ID3D12PipelineState** outs[1] = { &s_pso_mv };
    for (int k = 0; k < 1; k++) {
        ID3DBlob *cs = nullptr; err = nullptr;
        if (FAILED(D3DCompile(srcs[k], strlen(srcs[k]), names[k], nullptr, nullptr, "main", "cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &err))) {
            if (err) { fprintf(stderr, "[DLSS] shader: %s%c", (const char*)err->GetBufferPointer(), 10); err->Release(); }
            return 0;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
        pd.pRootSignature = s_rs; pd.CS.pShaderBytecode = cs->GetBufferPointer(); pd.CS.BytecodeLength = cs->GetBufferSize();
        hr = s_dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(outs[k]));
        cs->Release();
        if (FAILED(hr)) return 0;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd = {}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 8;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(s_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s_heap)))) return 0;
    s_heap_inc = s_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return 1;
}

/* The frame generation inputs, all at the render size: depth, motion vectors, the pre-HUD scene, last frame's depth. */
int ensure_resources()
{
    const uint32_t w = s_render_w, h = s_render_h;
    if (!w || !h) return 0;
    if (s_in && s_res_w == w && s_res_h == h) return 1;
    release(s_in); release(s_mv); release(s_dz); release(s_pdz);
    s_csnap = 0;
    s_pdz = make_tex(DXGI_FORMAT_R32_FLOAT, w, h, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    s_in  = make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, w, h, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    s_mv  = make_tex(DXGI_FORMAT_R16G16_FLOAT, w, h, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    s_dz  = make_tex(DXGI_FORMAT_R32_FLOAT, w, h, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!s_in || !s_mv || !s_dz || !s_pdz) return 0;
    s_pdz_st = s_in_st = D3D12_RESOURCE_STATE_COPY_DEST; s_mv_st = s_dz_st = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    s_res_w = w; s_res_h = h;
    {   /* slots 4-6: unused by the motion vector pass (null views); slot 7: last frame's depth (t4) */
        D3D12_CPU_DESCRIPTOR_HANDLE c = s_heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
        sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sv.Texture2D.MipLevels = 1;
        c.ptr += 4 * (SIZE_T)s_heap_inc; s_dev->CreateShaderResourceView(nullptr, &sv, c);
        c.ptr += s_heap_inc;             s_dev->CreateShaderResourceView(nullptr, &sv, c);
        c.ptr += s_heap_inc;             s_dev->CreateShaderResourceView(nullptr, &sv, c);
        sv.Format = DXGI_FORMAT_R32_FLOAT;
        c.ptr += s_heap_inc;             s_dev->CreateShaderResourceView(s_pdz, &sv, c);
    }
    /* fixed UAV descriptors: slots 1, 2 = mv, dz; 3 unused (null) (slot 0 = the scene depth SRV, rewritten per frame) */
    D3D12_CPU_DESCRIPTOR_HANDLE c = s_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_UNORDERED_ACCESS_VIEW_DESC u = {}; u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    u.Format = DXGI_FORMAT_R16G16_FLOAT; c.ptr += s_heap_inc; s_dev->CreateUnorderedAccessView(s_mv, nullptr, &u, c);
    u.Format = DXGI_FORMAT_R32_FLOAT;    c.ptr += s_heap_inc; s_dev->CreateUnorderedAccessView(s_dz, nullptr, &u, c);
    u.Format = DXGI_FORMAT_R8G8B8A8_UNORM; c.ptr += s_heap_inc; s_dev->CreateUnorderedAccessView(nullptr, nullptr, &u, c);
    fprintf(stderr, "%s frame generation buffers ready: %ux%u%c", TAG, w, h, 10);
    return 1;
}

void barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES to)
{
    if (cur == to) return;
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = cur; b.Transition.StateAfter = to;
    cl->ResourceBarrier(1, &b);
    cur = to;
}
void uav_barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r)
{
    D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; b.UAV.pResource = r;
    cl->ResourceBarrier(1, &b);
}

/* 4x4 inverse (row-major, general) */
int invert4(const float* m, float* o)
{
    float inv[16];
    inv[0] = m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4] = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8] = m[4]*m[9]*m[15] - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14] + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    inv[1] = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5] = m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9] = -m[0]*m[9]*m[15] + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] = m[0]*m[9]*m[14] - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    inv[2] = m[1]*m[6]*m[15] - m[1]*m[7]*m[14] - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7] - m[13]*m[3]*m[6];
    inv[6] = -m[0]*m[6]*m[15] + m[0]*m[7]*m[14] + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7] + m[12]*m[3]*m[6];
    inv[10] = m[0]*m[5]*m[15] - m[0]*m[7]*m[13] - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7] - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14] + m[0]*m[6]*m[13] + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6] + m[12]*m[2]*m[5];
    inv[3] = -m[1]*m[6]*m[11] + m[1]*m[7]*m[10] + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7] + m[9]*m[3]*m[6];
    inv[7] = m[0]*m[6]*m[11] - m[0]*m[7]*m[10] - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7] - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11] + m[0]*m[7]*m[9] + m[4]*m[1]*m[11] - m[4]*m[3]*m[9] - m[8]*m[1]*m[7] + m[8]*m[3]*m[5];
    inv[15] = m[0]*m[5]*m[10] - m[0]*m[6]*m[9] - m[4]*m[1]*m[10] + m[4]*m[2]*m[9] + m[8]*m[1]*m[6] - m[8]*m[2]*m[5];
    double det = (double)m[0]*inv[0] + (double)m[1]*inv[4] + (double)m[2]*inv[8] + (double)m[3]*inv[12];
    if (!(fabs(det) > 1e-30)) return 0;
    const float id = (float)(1.0 / det);
    for (int i = 0; i < 16; i++) o[i] = inv[i] * id;
    return 1;
}

/* Frame generation also wants the camera's near / far planes and vertical field of view. The camera matrix (camera-relative world
 * -> D3D clip, row-major) is projection x rotation: its w row is the unit view direction (times w's scale), its z row
 * a * w-direction + b, its y row the vertical focal length. depth = (a d + b) / (lw d) -> 0 at near, 1 at far. */
void cam_planes(const float* m, float* nearp, float* farp, float* fov)
{
    const float lw = sqrtf(m[12] * m[12] + m[13] * m[13] + m[14] * m[14]);
    const float ly = sqrtf(m[4] * m[4] + m[5] * m[5] + m[6] * m[6]);
    if (lw < 1e-6f || ly < 1e-6f) return;
    const float a = (m[8] * m[12] + m[9] * m[13] + m[10] * m[14]) / lw, b = m[11];
    if (fabsf(a) > 1e-9f && fabsf(lw - a) > 1e-9f) {
        const float n = -b / a, f = b / (lw - a);
        if (n > 0.0f && f > n) { *nearp = n; *farp = f; }
    }
    *fov = 2.0f * atanf(lw / ly);
}

} // namespace

/* ======================================================================= C API */
extern "C" {

/* FRAME_GEN=off|dlss|fsr (settings.ini, written by the in-game menu): 0 off, 1 AMD FSR, 2 NVIDIA DLSS. */
int rsx_fg_choice(void)
{
    const char* e = getenv("FRAME_GEN");
    if (!e || !*e) return 0;
    if (!_stricmp(e, "dlss")) return 2;
    if (!_stricmp(e, "fsr")) return 1;
    return 0;
}

void rsx_dlss_device_init(ID3D12Device* dev, uint32_t w, uint32_t h)
{
    cfg_load();
    s_render_w = w; s_render_h = h;
    if (g.probe) { s_pskip = g.probe; fprintf(stderr, "[DLSS] probe armed: frame after %d gameplay frames%c", g.probe, 10); }
    if (!g.mode || !dev || s_fgo_ok || s_failed) return;
    s_dev = dev;
    if (g.sl_fg) {
#ifdef PS3RECOMP_SL
        if (!rsx_sl_dlssg_supported()) { fprintf(stderr, "[DLSS] DLSS frame generation unavailable -- off%c", 10); s_failed = 1; return; }
#endif
    } else {
#ifdef PS3RECOMP_FFX
        if (!ffx_load()) { fprintf(stderr, "[FSR] -- frame generation off%c", 10); s_failed = 1; return; }
#endif
    }
    s_fgo_ok = 1;
    fprintf(stderr, "%s frame generation at %ux%u (no upscaling)%c", TAG, s_render_w, s_render_h, 10);
}

int rsx_dlss_active(void) { return s_fgo_ok && !s_failed; }
int rsx_dlss_probe_on(void) { cfg_load(); return g.probe && s_pstate < 2; }

int rsx_dlss_draw_qualifies(int depth_test, uint32_t zeta_off, uint32_t zw, uint32_t zh, uint32_t rt_off,
                            uint32_t rt_w, uint32_t rt_h, uint32_t vp_w, uint32_t vp_h, uint32_t guest_w, uint32_t guest_h)
{
    if (!depth_test || !zeta_off) return 0;
    if (zw != guest_w || zh != guest_h) return 0;                         /* the full-size scene depth only */
    if (!rt_off) return 0;                  /* inFamous draws its scene off-screen; display-buffer draws are the HUD */
    if (rt_w != guest_w || rt_h != guest_h) return 0;                      /* no reduced-size passes */
    if (vp_w && vp_h && (vp_w != guest_w || vp_h != guest_h)) return 0;   /* no sub-viewport passes */
    return 1;
}

void rsx_dlss_note_draw(const rsx_dlss_draw_info* di, int qualifies)
{
    if (!di) return;
    if (g.probe && s_pstate < 2) probe_draw(di, qualifies);
    if (!qualifies) {
        /* The composite: after the frame's scene, the first opaque full-screen triangle/quad on the display buffer
         * without depth test. In inFamous it applies the post-processing; everything after it is the HUD. */
        if (s_rec.qualifying && s_rec.composite == 0xFFFFFFFFu && di->rt_off == 0 && !di->blend && !di->depth_test &&
            di->vcount >= 3 && di->vcount <= 6 && di->vp_w == di->guest_w && di->vp_h == di->guest_h)
            s_rec.composite = di->rec_index;
        return;
    }
    s_rec.qualifying++;
    s_rec.last_q = di->rec_index;
    s_rec.composite = 0xFFFFFFFFu;   /* the scene went on after a candidate */
    s_zeta_votes[di->zeta_off]++;
    if (rsx_dlss_active() && g.mv) cam_note(di);
}

/* 1 when frame generation or the probe is configured; the backend skips all per-draw hooks otherwise. */
int rsx_dlss_hooks_on(void) { cfg_load(); return (g.mode || g.probe) ? 1 : 0; }

void rsx_dlss_handoff(int present)
{
    if (!rsx_dlss_hooks_on()) return;   /* nothing was recorded */
    if (present && rsx_dlss_active() && g.mv) cam_finish(s_rec);
    s_exec = s_rec;
    uint32_t best = 0, bz = 0;
    for (const auto& v : s_zeta_votes) if (v.second > best) { best = v.second; bz = v.first; }
    s_exec.zeta = bz;
    s_rec.last_q = 0xFFFFFFFFu;          /* record indices restart with the next batch */
    s_rec.composite = 0xFFFFFFFFu;
    if (present) {
        s_rec = Batch();
        s_zeta_votes.clear();
    }
}

uint32_t rsx_dlss_exec_zeta(void) { return s_exec.zeta; }
uint32_t rsx_dlss_exec_last_scene_draw(void) { return rsx_dlss_active() ? s_exec.last_q : 0xFFFFFFFFu; }
uint32_t rsx_dlss_exec_composite_draw(void) { return rsx_dlss_active() ? s_exec.composite : 0xFFFFFFFFu; }

/* The colour snapshot must be the render size frame generation was set up for. */
static int capture_ok(ID3D12Resource* src, const char* what)
{
    const D3D12_RESOURCE_DESC d = src->GetDesc();
    if (d.Format != DXGI_FORMAT_R8G8B8A8_UNORM) {
        static int n = 0; if (n++ < 2) fprintf(stderr, "[DLSS] %s format %d is not RGBA8 -- not used%c", what, (int)d.Format, 10);
        return 0;
    }
    if ((uint32_t)d.Width != s_render_w || d.Height != s_render_h) {
        static int n = 0; if (n++ < 2) fprintf(stderr, "[DLSS] %s is %ux%u, not the render size %ux%u -- not used%c", what,
                                               (uint32_t)d.Width, d.Height, s_render_w, s_render_h, 10);
        return 0;
    }
    return build_pipeline() && ensure_resources();
}

void rsx_dlss_capture_color(ID3D12GraphicsCommandList* cl, ID3D12Resource* src, uint32_t* state)
{
    if (!rsx_dlss_active() || !cl || !src || !state) return;
    if (!capture_ok(src, "display buffer")) return;
    D3D12_RESOURCE_STATES st = (D3D12_RESOURCE_STATES)*state;
    const D3D12_RESOURCE_STATES orig = st;
    barrier(cl, src, st, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(cl, s_in, s_in_st, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(s_in, src);
    barrier(cl, src, st, orig);
    *state = (uint32_t)st;
    s_csnap = 1;
}

void rsx_dlss_capture_depth(ID3D12GraphicsCommandList* cl, ID3D12Resource* z, uint32_t* zstate)
{
    if (!rsx_dlss_active() || !cl || !z || !zstate) return;
    const D3D12_RESOURCE_DESC d = z->GetDesc();
    if (!s_zcopy || s_zc_w != (uint32_t)d.Width || s_zc_h != d.Height) {
        release(s_zcopy);
        s_zcopy = make_tex(DXGI_FORMAT_R24G8_TYPELESS, (uint32_t)d.Width, d.Height, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                           D3D12_RESOURCE_STATE_DEPTH_WRITE);
        if (!s_zcopy) { fail("depth snapshot buffer", 0); return; }
        s_zcopy_st = D3D12_RESOURCE_STATE_DEPTH_WRITE; s_zc_w = (uint32_t)d.Width; s_zc_h = d.Height;
    }
    D3D12_RESOURCE_STATES st = (D3D12_RESOURCE_STATES)*zstate;
    const D3D12_RESOURCE_STATES orig = st;
    barrier(cl, z, st, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(cl, s_zcopy, s_zcopy_st, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(s_zcopy, z);
    barrier(cl, z, st, orig);
    *zstate = (uint32_t)st;
    s_zsnap = 1;
}

} // extern "C"

namespace {
int s_hist_ok = 0;   /* the inputs belong to an unbroken run of gameplay frames */
int s_last_reset = 1; float s_last_dt = 16.6f;   /* this frame's reset flag and frame time, for frame generation */

void bind_compute(ID3D12GraphicsCommandList* cl, const float* k)
{
    ID3D12DescriptorHeap* heaps[] = { s_heap };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(s_rs);
    cl->SetComputeRoot32BitConstants(0, 44, k, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE g0 = s_heap->GetGPUDescriptorHandleForHeapStart(), g1 = g0, g4 = g0;
    g1.ptr += s_heap_inc; g4.ptr += 4 * (UINT64)s_heap_inc;
    cl->SetComputeRootDescriptorTable(1, g0);
    cl->SetComputeRootDescriptorTable(2, g1);
    cl->SetComputeRootDescriptorTable(3, g4);
}

/* One frame's frame generation inputs (depth, motion vectors, pre-HUD scene, camera). The back buffer is not changed.
 * Returns 0 when there are none this frame (menus, loading screens, videos). */
int fg_inputs(ID3D12GraphicsCommandList* cl, ID3D12Resource* bb)
{
    const uint32_t w = s_render_w, h = s_render_h;
    if (s_exec.qualifying < 50) { s_hist_ok = 0; s_zsnap = 0; return 0; }   /* menus, loading screens, video */
    if (!s_zsnap || !s_zcopy) {
        static int n = 0; if (n++ < 3) fprintf(stderr, "%s no scene depth snapshot this frame -- skipped%c", TAG, 10);
        s_hist_ok = 0; return 0;
    }
    s_zsnap = 0;
    ID3D12Resource* const zs = s_zcopy;
    if (!build_pipeline() || !ensure_resources()) { fail("frame generation resources", 0); return 0; }

    /* 1. colour: the pre-HUD scene (taken right after the composite); without it, the finished frame (HUD included) */
    const int merge = s_csnap;
    s_csnap = 0;
    if (!merge) {
        D3D12_RESOURCE_STATES bb_st = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier(cl, bb, bb_st, D3D12_RESOURCE_STATE_COPY_SOURCE);
        barrier(cl, s_in, s_in_st, D3D12_RESOURCE_STATE_COPY_DEST);
        cl->CopyResource(s_in, bb);
        barrier(cl, bb, bb_st, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    barrier(cl, s_in, s_in_st, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    /* 2. depth copy + motion vectors (render size) */
    barrier(cl, zs, s_zcopy_st, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(cl, s_mv, s_mv_st, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(cl, s_dz, s_dz_st, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    {   /* the previous frame's command list may still read this descriptor: rewrite it only for a new surface */
        static ID3D12Resource* s_srv_for = nullptr;
        if (s_srv_for != zs) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
            sv.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sv.Texture2D.MipLevels = 1;
            s_dev->CreateShaderResourceView(zs, &sv, s_heap->GetCPUDescriptorHandleForHeapStart());
            s_srv_for = zs;
        }
    }
    float k[44] = {0};
    int mv_on = 0, cut = 0;
    if (g.mv) {
        const float* d = s_exec.delta;
        if (!s_exec.cam_valid || !s_exec.delta_valid || d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 1000.0f * 1000.0f) cut = 1;
        float inv[16];
        if (!cut && s_prev_cam_valid && s_hist_ok && invert4(s_exec.cam, inv)) {
            /* previous camera x translate(delta): camera-relative position now -> camera-relative position then */
            float pv[16]; memcpy(pv, s_prev_cam, 64);
            for (int r = 0; r < 4; r++) pv[r * 4 + 3] += s_prev_cam[r * 4 + 0] * d[0] + s_prev_cam[r * 4 + 1] * d[1] + s_prev_cam[r * 4 + 2] * d[2];
            memcpy(k, inv, 64); memcpy(k + 16, pv, 64); mv_on = 1;
        }
    }
    s_c2p_ok = mv_on;   /* clip -> last clip = pv * inverse(camera) */
    if (mv_on) for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++)
        s_c2p[r * 4 + c] = k[16 + r * 4 + 0] * k[0 * 4 + c] + k[16 + r * 4 + 1] * k[1 * 4 + c] + k[16 + r * 4 + 2] * k[2 * 4 + c] + k[16 + r * 4 + 3] * k[3 * 4 + c];
    k[32] = (float)w; k[33] = (float)h;   /* k[34], k[35], k[38], k[39]: jitter, none */
    k[36] = mv_on ? (g.mvfix ? 2.0f : 1.0f) : 0.0f;
    k[40] = (float)w; k[41] = (float)h;
    barrier(cl, s_pdz, s_pdz_st, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);   /* last frame's depth */
    bind_compute(cl, k);
    cl->SetPipelineState(s_pso_mv);
    cl->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    uav_barrier(cl, s_mv); uav_barrier(cl, s_dz);
    barrier(cl, s_mv, s_mv_st, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(cl, s_dz, s_dz_st, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    float dt;
    {   static LARGE_INTEGER f, t0; LARGE_INTEGER t; QueryPerformanceCounter(&t);
        if (!f.QuadPart) QueryPerformanceFrequency(&f);
        dt = t0.QuadPart ? (float)((double)(t.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart) : 16.6f;
        t0 = t; }
    /* 3. the HUD-less image: DLSS-G takes s_in as it is (NON_PIXEL_SHADER_RESOURCE until the next frame); AMD reads it
     *    after this frame, so FSR gets a copy */
    s_hudless_ok = 0;
    s_hl_cur = merge ? s_in : nullptr;
    if (g.fg && merge) {
        if (!s_hudless) {
            s_hudless = make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, w, h, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
            s_hudless_st = D3D12_RESOURCE_STATE_COPY_DEST;
        }
        if (s_hudless) {
            barrier(cl, s_in, s_in_st, D3D12_RESOURCE_STATE_COPY_SOURCE);
            barrier(cl, s_hudless, s_hudless_st, D3D12_RESOURCE_STATE_COPY_DEST);
            cl->CopyResource(s_hudless, s_in);
            barrier(cl, s_hudless, s_hudless_st, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            barrier(cl, s_in, s_in_st, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            s_hudless_ok = 1;
        }
    }
    /* this frame's depth becomes the next one's "last frame" */
    barrier(cl, s_pdz, s_pdz_st, D3D12_RESOURCE_STATE_COPY_DEST);
    barrier(cl, s_dz, s_dz_st, D3D12_RESOURCE_STATE_COPY_SOURCE);
    cl->CopyResource(s_pdz, s_dz);
    s_last_reset = (s_hist_ok && !cut) ? 0 : 1; s_last_dt = dt;
    if (s_exec.cam_valid) { memcpy(s_prev_cam, s_exec.cam, 64); s_prev_cam_valid = 1; } else s_prev_cam_valid = 0;
    s_hist_ok = 1;
    { static int n = 0; if (n++ == 0) fprintf(stderr, "%s first frame generation frame (%u scene draws, depth 0x%X, %ux%u)%c", TAG, s_exec.qualifying, s_exec.zeta, w, h, 10); }
    return 1;
}
} // namespace

#ifdef PS3RECOMP_FFX
namespace {
int s_fsr_fg_on = 0;   /* FSR generated a frame before this one goes out (fg_frame) */
ffxReturnCode_t fg_dispatch(ffxDispatchDescFrameGeneration* params, void* ctx)
{
    return p_ffxDispatch((ffxContext*)ctx, &params->header);
}

D3D12_RESOURCE_STATES dx_state(uint32_t s)
{
    switch (s) {
    case FFX_API_RESOURCE_STATE_GENERIC_READ: return D3D12_RESOURCE_STATE_GENERIC_READ;
    case FFX_API_RESOURCE_STATE_UNORDERED_ACCESS: return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    case FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ: return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    case FFX_API_RESOURCE_STATE_COMPUTE_READ: return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    case FFX_API_RESOURCE_STATE_PIXEL_READ: return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    case FFX_API_RESOURCE_STATE_COPY_SRC: return D3D12_RESOURCE_STATE_COPY_SOURCE;
    case FFX_API_RESOURCE_STATE_COPY_DEST: return D3D12_RESOURCE_STATE_COPY_DEST;
    case FFX_API_RESOURCE_STATE_RENDER_TARGET: return D3D12_RESOURCE_STATE_RENDER_TARGET;
    case FFX_API_RESOURCE_STATE_COMMON: return D3D12_RESOURCE_STATE_COMMON;
    default: return D3D12_RESOURCE_STATE_PRESENT;
    }
}
/* FG_LATENCY / FG_SHOT: AMD's present callback, doing what its default one does without a UI texture (copy the frame
 * to the output) and telling rsx_fgprobe.cpp whether the present that follows is a generated frame */
ffxReturnCode_t fg_present_probe(ffxCallbackDescFrameGenerationPresent* p, void*)
{
    rsx_fglat_next_is_generated(p->isGeneratedFrame ? 1 : 0);
    ID3D12GraphicsCommandList* cl = (ID3D12GraphicsCommandList*)p->commandList;
    ID3D12Resource* bb = (ID3D12Resource*)p->currentBackBuffer.resource;
    ID3D12Resource* out = (ID3D12Resource*)p->outputSwapChainBuffer.resource;
    if (!cl || !out || !bb || bb == out) return FFX_API_RETURN_OK;
    D3D12_RESOURCE_STATES bs = dx_state(p->currentBackBuffer.state), os = dx_state(p->outputSwapChainBuffer.state);
    const D3D12_RESOURCE_STATES bs0 = bs, os0 = os;
    barrier(cl, bb, bs, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(cl, out, os, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(out, bb);
    barrier(cl, bb, bs, bs0);
    barrier(cl, out, os, os0);
    return FFX_API_RETURN_OK;
}

/* Once per presented frame, before Present: frame generation runs for gameplay frames that have its inputs (depth and
 * motion vectors), and is off for menus, loading screens and videos. */
void fg_frame(ID3D12GraphicsCommandList* cl, int ran)
{
    if (!s_fg || !s_fg_swap) return;
    s_fg_frame++;
    const int on = ran && s_dz && s_mv;
    ffxConfigureDescFrameGeneration c = {};
    c.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    c.swapChain = s_fg_swap;
    c.frameGenerationCallback = fg_dispatch; c.frameGenerationCallbackUserContext = &s_fg;
    c.frameGenerationEnabled = on != 0;
    c.allowAsyncWorkloads = false;
    if (on && s_hudless_ok) c.HUDLessColor = ffxApiGetResourceDX12(s_hudless, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    c.generationRect.left = 0; c.generationRect.top = 0; c.generationRect.width = (int32_t)s_render_w; c.generationRect.height = (int32_t)s_render_h;
    c.frameID = s_fg_frame;
    if (rsx_fglat_on()) { c.presentCallback = fg_present_probe; c.presentCallbackUserContext = nullptr; }
    s_fsr_fg_on = on;
    ffxReturnCode_t r = p_ffxConfigure(&s_fg, &c.header);
    if (r != FFX_API_RETURN_OK) { static int n = 0; if (n++ < 5) fprintf(stderr, "[FSR] frame generation configure failed (%u)%c", (unsigned)r, 10); return; }
    if (!on) return;

    /* the generation inputs: this frame's depth and motion vectors and the camera (no jitter) */
    barrier(cl, s_dz, s_dz_st, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(cl, s_mv, s_mv_st, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    float nearp = 10.0f, farp = 100000.0f, fov = 1.0f;
    if (s_exec.cam_valid) cam_planes(s_exec.cam, &nearp, &farp, &fov);
    if (s_exec.delta_valid) for (int i = 0; i < 3; i++) s_cam_pos[i] += s_exec.delta[i];
    ffxDispatchDescFrameGenerationPrepareV2 d = {};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    d.frameID = s_fg_frame; d.flags = 0; d.commandList = cl;
    d.renderSize.width = s_render_w; d.renderSize.height = s_render_h;
    d.motionVectorScale.x = 1.0f; d.motionVectorScale.y = 1.0f;
    d.frameTimeDelta = s_last_dt; d.reset = s_last_reset != 0;
    d.cameraNear = nearp; d.cameraFar = farp; d.cameraFovAngleVertical = fov; d.viewSpaceToMetersFactor = 0.01f;
    d.depth = ffxApiGetResourceDX12(s_dz, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    d.motionVectors = ffxApiGetResourceDX12(s_mv, FFX_API_RESOURCE_STATE_COMPUTE_READ);
    if (s_exec.cam_valid) {   /* camera axes from the camera matrix rows (right, up, forward), position from its moves */
        const float* m = s_exec.cam;
        const float* rows[3] = { m, m + 4, m + 12 };
        float* outs[3] = { d.cameraRight, d.cameraUp, d.cameraForward };
        for (int k = 0; k < 3; k++) {
            const float l = sqrtf(rows[k][0] * rows[k][0] + rows[k][1] * rows[k][1] + rows[k][2] * rows[k][2]);
            for (int i = 0; i < 3; i++) outs[k][i] = l > 1e-9f ? rows[k][i] / l : 0.0f;
        }
        for (int i = 0; i < 3; i++) d.cameraPosition[i] = s_cam_pos[i];
    }
    r = p_ffxDispatch(&s_fg, &d.header);
    if (r != FFX_API_RETURN_OK) { static int n = 0; if (n++ < 5) fprintf(stderr, "[FSR] frame generation prepare failed (%u)%c", (unsigned)r, 10); }
    { static int n = 0; if (n++ == 0) fprintf(stderr, "[FSR] frame generation running (%s, HUD-less image %s)%c", s_fg_provider, s_hudless_ok ? "yes" : "no", 10); }
}
} // namespace
#endif

#ifdef PS3RECOMP_SL
namespace {
float s_sl_cam_pos[3] = {0, 0, 0};
/* DLSS-G (rsx_sl.cpp): this frame's depth, motion vectors, HUD-less image and camera, valid until Present */
void sl_frame(ID3D12GraphicsCommandList* cl, int ran)
{
    if (!rsx_sl_fg_active()) return;
    rsx_sl_frame_in in = {};
    in.on = ran && s_dz && s_mv && s_exec.cam_valid;
    if (in.on) {
        barrier(cl, s_dz, s_dz_st, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barrier(cl, s_mv, s_mv_st, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        in.depth = s_dz; in.mvec = s_mv; in.hudless = s_hl_cur;
        in.depth_state = in.mvec_state = in.hudless_state = (uint32_t)D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        in.render_w = s_render_w; in.render_h = s_render_h; in.out_w = s_render_w; in.out_h = s_render_h;
        memcpy(in.cam, s_exec.cam, 64);
        static const float id[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
        memcpy(in.clip_to_prev, s_c2p_ok ? s_c2p : id, 64);
        in.near_p = 10.0f; in.far_p = 100000.0f; in.fov_v = 1.0f;
        cam_planes(s_exec.cam, &in.near_p, &in.far_p, &in.fov_v);
        if (s_exec.delta_valid) for (int i = 0; i < 3; i++) s_sl_cam_pos[i] += s_exec.delta[i];
        for (int i = 0; i < 3; i++) in.cam_pos[i] = s_sl_cam_pos[i];
        const float* m = s_exec.cam;   /* camera axes from the camera matrix rows (right, up, forward), as for FSR */
        const float* rows[3] = { m, m + 4, m + 12 };
        float* outs[3] = { in.cam_right, in.cam_up, in.cam_fwd };
        for (int k = 0; k < 3; k++) {
            const float l = sqrtf(rows[k][0] * rows[k][0] + rows[k][1] * rows[k][1] + rows[k][2] * rows[k][2]);
            for (int i = 0; i < 3; i++) outs[k][i] = l > 1e-9f ? rows[k][i] / l : 0.0f;
        }
        in.reset = (s_last_reset ? 1 : 0) | (s_c2p_ok ? 0 : 2);   /* 1 = cut / new run of frames, 2 = no camera motion this frame */
    }
    rsx_sl_frame_inputs(cl, &in);
}
} // namespace
#endif

/* FRAME_GEN=fsr: right after the port created its swap chain (before it takes the back buffers), replace it with AMD's
 * frame generation swap chain and create the generation context. *swap3 is the port's IDXGISwapChain3 and must be
 * its only reference: AMD's proxy releases it and makes a new swap chain on the same window. Returns 1 when the
 * swap chain was replaced (*swap3 is then the proxy). */
extern "C" int rsx_dlss_wrap_swapchain(void** swap3, ID3D12CommandQueue* queue)
{
    cfg_load();
#ifdef PS3RECOMP_FFX
    if (!g.fg) return 0;
    if (!rsx_dlss_active()) return 0;   /* device_init said no (logged there) */
    if (!swap3 || !*swap3 || !queue || !ffx_load()) return 0;
    IDXGISwapChain3* sc3 = (IDXGISwapChain3*)*swap3;
    IDXGISwapChain4* sc4 = nullptr;
    if (FAILED(sc3->QueryInterface(IID_PPV_ARGS(&sc4))) || !sc4) return 0;
    sc3->Release();   /* sc4 now holds the only reference */
    *swap3 = nullptr;
    ffxCreateContextDescFrameGenerationSwapChainVersionDX12 v = {};
    v.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
    v.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
    ffxCreateContextDescFrameGenerationSwapChainWrapDX12 w = {};
    w.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12; w.header.pNext = &v.header;
    w.swapchain = &sc4; w.gameQueue = queue;
    ffxReturnCode_t r = p_ffxCreate(&s_fg_sc, &w.header, nullptr);
    int wrapped = r == FFX_API_RETURN_OK && sc4;
    if (!wrapped) fprintf(stderr, "[FSR] frame generation swap chain failed (%u) -- frame generation off%c", (unsigned)r, 10);
    if (!sc4) return -1;   /* no swap chain left at all */
    IDXGISwapChain3* out = nullptr;
    if (FAILED(sc4->QueryInterface(IID_PPV_ARGS(&out))) || !out) { sc4->Release(); return -1; }
    *swap3 = out;
    if (!wrapped) { sc4->Release(); s_fg_sc = nullptr; return 0; }
    s_fg_swap = sc4;   /* kept for ffxConfigure (one reference) */

    ffxCreateBackendDX12Desc be = {};
    be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12; be.device = s_dev;
    ffxCreateContextDescFrameGenerationVersion fv = {};
    fv.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION; fv.version = FFX_FRAMEGENERATION_VERSION;
    fv.header.pNext = &be.header;
    ffxCreateContextDescFrameGenerationHudless hl = {};
    hl.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS; hl.hudlessBackBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    hl.header.pNext = &fv.header;
    ffxCreateContextDescFrameGeneration fd = {};
    fd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION; fd.header.pNext = &hl.header;
    fd.flags = 0;
    fd.displaySize.width = s_render_w; fd.displaySize.height = s_render_h;
    fd.maxRenderSize.width = s_render_w; fd.maxRenderSize.height = s_render_h;
    fd.backBufferFormat = FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    r = p_ffxCreate(&s_fg, &fd.header, nullptr);
    if (r != FFX_API_RETURN_OK || !s_fg) {
        fprintf(stderr, "[FSR] frame generation context failed (%u) -- the swap chain stays, generation off%c", (unsigned)r, 10);
        s_fg = nullptr;
        return 1;
    }
    ffxQueryGetProviderVersion pv = {};
    pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (p_ffxQuery(&s_fg, &pv.header) == FFX_API_RETURN_OK && pv.versionName) s_fg_provider = pv.versionName;
    fprintf(stderr, "[FSR] frame generation ready: provider %s, %ux%u%c", s_fg_provider, s_render_w, s_render_h, 10);
    return 1;
#else
    (void)swap3; (void)queue;
    return 0;
#endif
}

extern "C" void rsx_dlss_frame_end(ID3D12GraphicsCommandList* cl, ID3D12Resource* bb, uint32_t w, uint32_t h,
                                   ID3D12Resource* zeta, uint32_t zeta_state)
{
    if (!rsx_dlss_active() || !cl || !bb || !w || !h) return;
    (void)zeta; (void)zeta_state;   /* the frame-end depth is the HUD's; the snapshot holds the scene */
    if (w != s_render_w || h != s_render_h) {
        static int n = 0; if (n++ < 3) fprintf(stderr, "%s backbuffer %ux%u is not the render size %ux%u -- skipped%c", TAG, w, h, s_render_w, s_render_h, 10);
        return;
    }
    const int ran = fg_inputs(cl, bb);
#ifdef PS3RECOMP_FFX
    fg_frame(cl, ran);
#endif
#ifdef PS3RECOMP_SL
    sl_frame(cl, ran);
#endif
}

extern "C" int rsx_dlss_fsr_fg_on(void)
{
#ifdef PS3RECOMP_FFX
    return s_fsr_fg_on;
#else
    return 0;
#endif
}
