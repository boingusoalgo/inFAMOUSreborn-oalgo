/* NVIDIA DLSS Frame Generation (DLSS-G) through NVIDIA Streamline, manual hooking. See rsx_sl.h. */
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "sl.h"
#include "sl_consts.h"
#include "sl_dlss_g.h"
#include "sl_reflex.h"
#include "sl_pcl.h"
#include "sl_security.h"   /* sl::security::verifyEmbeddedSignature (header only; WinTrust) */
#include "rsx_sl.h"
#include "rsx_dlss.h"   /* rsx_fg_choice (FRAME_GEN) */

#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")

namespace {

/* ---------------------------------------------------------------- config */
int s_want = -1;
int s_uirecomp = 1, s_stats = 0, s_verbose = 0, s_trace = 0;
long s_opt_calls = 0, s_on_flips = 0, s_recomp_flips = 0;   /* slDLSSGSetOptions calls since the last stats line */
int s_trace_left = 0, s_last_nfp = -1; uint32_t s_last_pframe = 0;
int s_tr_reset = -1; long s_tr_resets = 0, s_tr_frames = 0;   /* reset flag sent with the last frame (1 cut, 2 no camera motion) */
void cfg()
{
    if (s_want >= 0) return;
    s_want = 0;
    if (rsx_fg_choice() == 2) s_want = 1;   /* FRAME_GEN=dlss (rsx_dlss.cpp) */
    const char* e;
    if ((e = getenv("DLSS_FG_UIRECOMP")) && *e == '0') s_uirecomp = 0;
    if ((e = getenv("DLSS_FG_STATS")) && *e && *e != '0') s_stats = 1;
    if ((e = getenv("DLSS_FG_TRACE")) && *e && *e != '0') s_trace = s_stats = 1;   /* per-frame DLSS-G state around changes */
    if ((e = getenv("SL_LOG")) && !_stricmp(e, "verbose")) s_verbose = 1;
}

/* ---------------------------------------------------------------- Streamline entry points (loaded at run time) */
HMODULE s_mod = nullptr;
PFun_slInit* p_slInit = nullptr;
PFun_slShutdown* p_slShutdown = nullptr;
PFun_slSetD3DDevice* p_slSetD3DDevice = nullptr;
PFun_slUpgradeInterface* p_slUpgradeInterface = nullptr;
PFun_slGetNativeInterface* p_slGetNativeInterface = nullptr;
PFun_slGetFeatureFunction* p_slGetFeatureFunction = nullptr;
PFun_slGetNewFrameToken* p_slGetNewFrameToken = nullptr;
PFun_slSetTagForFrame* p_slSetTagForFrame = nullptr;
PFun_slSetConstants* p_slSetConstants = nullptr;
PFun_slIsFeatureSupported* p_slIsFeatureSupported = nullptr;
PFun_slIsFeatureLoaded* p_slIsFeatureLoaded = nullptr;
PFun_slDLSSGSetOptions* p_slDLSSGSetOptions = nullptr;
PFun_slDLSSGGetState* p_slDLSSGGetState = nullptr;
PFun_slReflexSetOptions* p_slReflexSetOptions = nullptr;
PFun_slReflexSleep* p_slReflexSleep = nullptr;
PFun_slReflexGetState* p_slReflexGetState = nullptr;
PFun_slPCLSetMarker* p_slPCLSetMarker = nullptr;
PFun_slPCLGetState* p_slPCLGetState = nullptr;

int s_up = 0;            /* slInit succeeded */
int s_feat = 0;          /* device set, feature functions found, Reflex + PCL usable */
int s_dlssg = 0;         /* DLSS-G supported and loaded */
int s_proxied = 0;       /* the swap chain came from Streamline's factory proxy */
int s_dead = 0;          /* gave up for this run */
ID3D12Device* s_dev = nullptr;
volatile LONG s_pcl_msg = 0;
volatile LONG s_sim_frame = 0;   /* the frame the guest is simulating now (for the latency ping) */

const char* res_name(sl::Result r)
{
    switch (r) {
    case sl::Result::eOk: return "ok";
    case sl::Result::eErrorNotInitialized: return "not initialized";
    case sl::Result::eErrorFeatureMissing: return "feature missing";
    case sl::Result::eErrorFeatureMissingHooks: return "feature missing hooks";
    case sl::Result::eErrorFeatureMissingDependency: return "feature missing dependency";
    default: return "error";
    }
}

void log_cb(sl::LogType type, const char* msg)
{
    if (!msg) return;
    if (type == sl::LogType::eInfo && !s_verbose) return;
    size_t n = strlen(msg);
    while (n && (msg[n - 1] == '\n' || msg[n - 1] == '\r')) n--;
    fprintf(stderr, "[SL] %s%.*s%c", type == sl::LogType::eError ? "error: " : type == sl::LogType::eWarn ? "warning: " : "",
            (int)n, msg, 10);
}

template <typename T> int sym(T*& p, const char* name)
{
    p = (T*)(void*)GetProcAddress(s_mod, name);
    if (!p) fprintf(stderr, "[SL] sl.interposer.dll has no %s%c", name, 10);
    return p != nullptr;
}
template <typename T> int feat_fn(sl::Feature f, T*& p, const char* name)
{
    void* v = nullptr;
    const sl::Result r = p_slGetFeatureFunction(f, name, v);
    p = (T*)v;
    if (r != sl::Result::eOk || !p) { fprintf(stderr, "[SL] %s unavailable (%s)%c", name, res_name(r), 10); return 0; }
    return 1;
}

wchar_t s_dll_dir[MAX_PATH];

/* sl.interposer.dll next to the exe, else ..\..\sl-sdk\bin\x64 (SL_DLL_DIR overrides); only a genuine NVIDIA-signed one. */
int load_interposer()
{
    wchar_t exe_dir[MAX_PATH], path[MAX_PATH + 64];
    GetModuleFileNameW(nullptr, exe_dir, MAX_PATH);
    if (wchar_t* s = wcsrchr(exe_dir, L'\\')) *s = 0;
    const char* d = getenv("SL_DLL_DIR");
    wchar_t dirs[2][MAX_PATH];
    int nd = 0;
    if (d && *d) { MultiByteToWideChar(CP_ACP, 0, d, -1, dirs[nd++], MAX_PATH); }
    else {
        wcsncpy(dirs[nd++], exe_dir, MAX_PATH);
        _snwprintf(dirs[nd++], MAX_PATH, L"%ls\\..\\..\\sl-sdk\\bin\\x64", exe_dir);
    }
    for (int i = 0; i < nd; i++) {
        wchar_t full[MAX_PATH];
        _snwprintf(path, MAX_PATH + 64, L"%ls\\sl.interposer.dll", dirs[i]);
        if (!GetFullPathNameW(path, MAX_PATH, full, nullptr)) continue;
        if (GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES) continue;
        if (!sl::security::verifyEmbeddedSignature(full)) {
            fprintf(stderr, "[SL] %ls is not signed by NVIDIA -- not loaded%c", full, 10);
            continue;
        }
        s_mod = LoadLibraryW(full);
        if (s_mod) {
            wcsncpy(s_dll_dir, full, MAX_PATH);
            if (wchar_t* s = wcsrchr(s_dll_dir, L'\\')) *s = 0;
            fprintf(stderr, "[SL] loaded %ls%c", full, 10);
            break;
        }
    }
    if (!s_mod) { fprintf(stderr, "[SL] sl.interposer.dll not found (next to the exe or in ..\\..\\sl-sdk\\bin\\x64) -- DLSS frame generation off%c", 10); return 0; }
    int ok = 1;
    ok &= sym(p_slInit, "slInit");
    ok &= sym(p_slShutdown, "slShutdown");
    ok &= sym(p_slSetD3DDevice, "slSetD3DDevice");
    ok &= sym(p_slUpgradeInterface, "slUpgradeInterface");
    ok &= sym(p_slGetNativeInterface, "slGetNativeInterface");
    ok &= sym(p_slGetFeatureFunction, "slGetFeatureFunction");
    ok &= sym(p_slGetNewFrameToken, "slGetNewFrameToken");
    ok &= sym(p_slSetTagForFrame, "slSetTagForFrame");
    ok &= sym(p_slSetConstants, "slSetConstants");
    ok &= sym(p_slIsFeatureSupported, "slIsFeatureSupported");
    ok &= sym(p_slIsFeatureLoaded, "slIsFeatureLoaded");
    return ok;
}

sl::FrameToken* token(uint32_t frame)
{
    sl::FrameToken* t = nullptr;
    if (p_slGetNewFrameToken(t, &frame) != sl::Result::eOk) return nullptr;
    return t;
}
void marker(sl::PCLMarker m, uint32_t frame)
{
    if (!s_feat) return;
    if (sl::FrameToken* t = token(frame)) p_slPCLSetMarker(m, *t);
}

/* ---------------------------------------------------------------- per-frame state (render thread) */
uint32_t s_exec_frame = 0;
int s_in_ok = 0;                  /* rsx_sl_frame_inputs tagged this frame's inputs */
ID3D12Resource* s_hudless = nullptr;
uint32_t s_out_w = 0, s_out_h = 0;
int s_mode_set = -1, s_recomp_set = -1;
volatile LONG s_api_errors = 0;
void api_error(const sl::APIError& e) { (void)e; InterlockedIncrement(&s_api_errors); }

/* UI alpha: |presented frame - HUD-less image| (compute, output size) */
ID3D12RootSignature* s_rs = nullptr;
ID3D12PipelineState* s_pso = nullptr;
ID3D12DescriptorHeap* s_heap = nullptr;
UINT s_inc = 0;
ID3D12Resource *s_fin = nullptr, *s_ua = nullptr;
D3D12_RESOURCE_STATES s_fin_st = D3D12_RESOURCE_STATE_COPY_DEST, s_ua_st = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
ID3D12Resource* s_desc_for = nullptr;   /* the HUD-less image the descriptors were written for */
int s_ua_failed = 0;

const char* kUiAlphaHlsl =
    "Texture2D<float4> fin : register(t0);\n"
    "Texture2D<float4> hl : register(t1);\n"
    "RWTexture2D<float> ua : register(u0);\n"
    "cbuffer K : register(b0) { uint2 size; uint2 pad; };\n"
    "[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) {\n"
    "  if (p.x >= size.x || p.y >= size.y) return;\n"
    "  float3 d = abs(fin[p].rgb - hl[p].rgb);\n"
    "  float m = max(d.r, max(d.g, d.b));\n"
    "  ua[p] = saturate((m - 1.5 / 255.0) * 32.0);\n"   /* identical pixels: no UI; a clear difference: UI */
    "}\n";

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

int ui_alpha_pipeline()
{
    if (s_pso) return 1;
    if (s_ua_failed) return 0;
    s_ua_failed = 1;
    D3D12_DESCRIPTOR_RANGE rg[2] = {};
    rg[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rg[0].NumDescriptors = 2; rg[0].BaseShaderRegister = 0;
    rg[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; rg[1].NumDescriptors = 1; rg[1].BaseShaderRegister = 0;
    rg[1].OffsetInDescriptorsFromTableStart = 2;
    D3D12_ROOT_PARAMETER rp[2] = {};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[0].Constants.Num32BitValues = 4;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; rp[1].DescriptorTable.NumDescriptorRanges = 2;
    rp[1].DescriptorTable.pDescriptorRanges = rg; rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rd = {}; rd.NumParameters = 2; rd.pParameters = rp;
    ID3DBlob *sig = nullptr, *err = nullptr, *cs = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err))) return 0;
    HRESULT hr = s_dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&s_rs));
    sig->Release(); if (err) err->Release();
    if (FAILED(hr)) return 0;
    if (FAILED(D3DCompile(kUiAlphaHlsl, strlen(kUiAlphaHlsl), "sl_ui_alpha", nullptr, nullptr, "main", "cs_5_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &err))) {
        if (err) { fprintf(stderr, "[SL] UI alpha shader: %s%c", (const char*)err->GetBufferPointer(), 10); err->Release(); }
        return 0;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {}; pd.pRootSignature = s_rs;
    pd.CS.pShaderBytecode = cs->GetBufferPointer(); pd.CS.BytecodeLength = cs->GetBufferSize();
    hr = s_dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&s_pso));
    cs->Release();
    if (FAILED(hr)) return 0;
    D3D12_DESCRIPTOR_HEAP_DESC hd = {}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 3;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(s_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s_heap)))) { s_pso->Release(); s_pso = nullptr; return 0; }
    s_inc = s_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    s_ua_failed = 0;
    return 1;
}

/* 1 when s_ua holds this frame's UI alpha (NON_PIXEL_SHADER_RESOURCE) */
int ui_alpha(ID3D12GraphicsCommandList* cl, ID3D12Resource* bb)
{
    if (!s_hudless || !ui_alpha_pipeline()) return 0;
    const D3D12_RESOURCE_DESC hd = s_hudless->GetDesc();
    if ((uint32_t)hd.Width != s_out_w || hd.Height != s_out_h || hd.Format != DXGI_FORMAT_R8G8B8A8_UNORM) {
        static int n = 0; if (n++ < 2) fprintf(stderr, "[SL] HUD-less image %ux%u is not the output size %ux%u -- no UI alpha%c",
                                               (uint32_t)hd.Width, hd.Height, s_out_w, s_out_h, 10);
        return 0;
    }
    if (!s_fin) {
        s_fin = make_tex(DXGI_FORMAT_R8G8B8A8_UNORM, s_out_w, s_out_h, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        s_ua = make_tex(DXGI_FORMAT_R8_UNORM, s_out_w, s_out_h, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        s_fin_st = D3D12_RESOURCE_STATE_COPY_DEST; s_ua_st = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        if (!s_fin || !s_ua) { s_ua_failed = 1; return 0; }
    }
    if (s_desc_for != s_hudless) {   /* the previous frame may still read these: rewritten only for a new HUD-less image */
        D3D12_CPU_DESCRIPTOR_HANDLE c = s_heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
        sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sv.Texture2D.MipLevels = 1;
        s_dev->CreateShaderResourceView(s_fin, &sv, c);
        c.ptr += s_inc; s_dev->CreateShaderResourceView(s_hudless, &sv, c);
        D3D12_UNORDERED_ACCESS_VIEW_DESC u = {}; u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D; u.Format = DXGI_FORMAT_R8_UNORM;
        c.ptr += s_inc; s_dev->CreateUnorderedAccessView(s_ua, nullptr, &u, c);
        s_desc_for = s_hudless;
    }
    D3D12_RESOURCE_STATES bb_st = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier(cl, bb, bb_st, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(cl, s_fin, s_fin_st, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(s_fin, bb);
    barrier(cl, bb, bb_st, D3D12_RESOURCE_STATE_RENDER_TARGET);
    barrier(cl, s_fin, s_fin_st, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(cl, s_ua, s_ua_st, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    /* the HUD-less image is in NON_PIXEL_SHADER_RESOURCE (rsx_dlss.cpp leaves it there for Present) */
    ID3D12DescriptorHeap* heaps[] = { s_heap };
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(s_rs);
    const uint32_t k[4] = { s_out_w, s_out_h, 0, 0 };
    cl->SetComputeRoot32BitConstants(0, 4, k, 0);
    cl->SetComputeRootDescriptorTable(1, s_heap->GetGPUDescriptorHandleForHeapStart());
    cl->SetPipelineState(s_pso);
    cl->Dispatch((s_out_w + 7) / 8, (s_out_h + 7) / 8, 1);
    barrier(cl, s_ua, s_ua_st, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    return 1;
}

/* column-vector row-major (clip = M * v) -> Streamline's row-vector row-major: the transpose */
void to_sl(sl::float4x4& o, const float* m)
{
    float t[16];
    for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) t[c * 4 + r] = m[r * 4 + c];
    memcpy(&o, t, 64);
}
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
    const float det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (fabsf(det) < 1e-30f) return 0;
    for (int i = 0; i < 16; i++) o[i] = inv[i] / det;
    return 1;
}

/* ---------------------------------------------------------------- stats (DLSS_FG_STATS=1) */
/* whose window has the focus: DLSS-G may present without generating when the game window is not in front */
const char* fg_ours()
{
    HWND f = GetForegroundWindow(); DWORD pid = 0;
    if (!f) return "none";
    GetWindowThreadProcessId(f, &pid);
    return pid == GetCurrentProcessId() ? (IsIconic(f) ? "game (minimized)" : "game") : "other process";
}
uint64_t s_st_real = 0, s_st_shown = 0;
LARGE_INTEGER s_st_t0 = {};
void stats_tick(uint32_t pframe)
{
    if (!s_stats || !s_dlssg) return;
    sl::DLSSGState st{};
    if (p_slDLSSGGetState(sl::ViewportHandle(0), st, nullptr) == sl::Result::eOk) s_st_shown += st.numFramesActuallyPresented;
    if (s_trace) {
        const int nfp = (int)st.numFramesActuallyPresented;
        const int jump = s_last_pframe && pframe != s_last_pframe + 1;
        if (s_trace_left > 0 || nfp != s_last_nfp || jump) {
            if (s_trace_left > 0) s_trace_left--;
            fprintf(stderr, "[DLSSG-T] present frame %u (prev %u%s), sim frame %ld, exec frame %u, mode %d, recomp %d, shown %d, status 0x%X, reset %d (%ld of last %ld frames)%c",
                    pframe, s_last_pframe, jump ? " JUMP" : "", (long)s_sim_frame, s_exec_frame, s_mode_set, s_recomp_set, nfp, (unsigned)st.status,
                    s_tr_reset, s_tr_resets, s_tr_frames, 10);
            s_tr_resets = s_tr_frames = 0;
        }
        s_last_nfp = nfp;
    }
    s_last_pframe = pframe;
    s_st_real++;
    LARGE_INTEGER f, t; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t);
    if (!s_st_t0.QuadPart) { s_st_t0 = t; return; }
    const double sec = (double)(t.QuadPart - s_st_t0.QuadPart) / (double)f.QuadPart;
    if (sec < 5.0) return;
    double lat_gpu = 0, lat_pres = 0; int n = 0;
    sl::ReflexState rs{};
    if (p_slReflexGetState && p_slReflexGetState(rs) == sl::Result::eOk && rs.latencyReportAvailable) {
        for (uint32_t i = 0; i < sl::kReflexFrameReportCount; i++) {
            const sl::ReflexReport& r = rs.frameReport[i];
            if (!r.simStartTime || r.gpuRenderEndTime <= r.simStartTime || r.presentEndTime <= r.simStartTime) continue;
            lat_gpu += (double)(r.gpuRenderEndTime - r.simStartTime);
            lat_pres += (double)(r.presentEndTime - r.simStartTime);
            n++;
        }
    }
    fprintf(stderr, "[DLSSG] %.1f s: real %.1f fps, presented %.1f fps, status 0x%X, API errors %ld; Reflex report (%d frames): sim start -> present end %.2f ms, -> GPU render end %.2f ms; options set %ld times (on/off %ld, recomposition %ld); foreground window %s%c",
            sec, s_st_real / sec, s_st_shown / sec, (unsigned)st.status, s_api_errors, n,
            n ? lat_pres / n / 1000.0 : 0.0, n ? lat_gpu / n / 1000.0 : 0.0, s_opt_calls, s_on_flips, s_recomp_flips, fg_ours(), 10);
    s_opt_calls = s_on_flips = s_recomp_flips = 0;
    s_st_real = s_st_shown = 0; s_st_t0 = t;
}

} // namespace

/* ======================================================================= C API */
extern "C" {

int rsx_sl_wanted(void) { cfg(); return s_want; }
int rsx_sl_up(void) { return s_up && !s_dead; }
int rsx_sl_fg_active(void) { return s_up && s_dlssg && s_proxied && !s_dead; }
int rsx_sl_dlssg_supported(void) { return s_up && s_dlssg && !s_dead; }
void* rsx_sl_native(void* proxy)
{
    void* n = nullptr;
    if (rsx_sl_up() && proxy && p_slGetNativeInterface(proxy, &n) == sl::Result::eOk && n) return n;
    return proxy;
}

int rsx_sl_init(void)
{
    cfg();
    if (!s_want || s_up || s_dead) return s_up;
    if (!load_interposer()) { s_dead = 1; return 0; }
    static const sl::Feature feats[] = { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL };
    static const wchar_t* plugin_dirs[1];
    plugin_dirs[0] = s_dll_dir;
    sl::Preferences pref{};
    pref.showConsole = false;
    pref.logLevel = s_verbose ? sl::LogLevel::eVerbose : sl::LogLevel::eDefault;
    pref.logMessageCallback = log_cb;
    pref.pathsToPlugins = plugin_dirs; pref.numPathsToPlugins = 1;
    /* manual hooking; no over-the-air plugin downloads (the plugins next to sl.interposer.dll are the ones used) */
    pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking
               | sl::PreferenceFlags::eUseFrameBasedResourceTagging;   /* tags go with their frame token (slSetTagForFrame) */
    pref.featuresToLoad = feats; pref.numFeaturesToLoad = 3;
    pref.engine = sl::EngineType::eCustom; pref.engineVersion = "1.0";
    pref.projectId = "7c3a1e52-2f4b-4d6e-9a8c-1b5d0f2e6a93";   /* the same id the port gives NGX */
    pref.renderAPI = sl::RenderAPI::eD3D12;
    const sl::Result r = p_slInit(pref, sl::kSDKVersion);
    if (r != sl::Result::eOk) {
        fprintf(stderr, "[SL] slInit failed (%s, %d) -- DLSS frame generation off%c", res_name(r), (int)r, 10);
        s_dead = 1; return 0;
    }
    s_up = 1;
    fprintf(stderr, "[SL] Streamline %d.%d.%d up (manual hooking; DLSS-G, Reflex, PCL)%c",
            (int)SL_VERSION_MAJOR, (int)SL_VERSION_MINOR, (int)SL_VERSION_PATCH, 10);
    return 1;
}

long rsx_sl_create_queue(ID3D12Device* dev, const D3D12_COMMAND_QUEUE_DESC* desc, void** queue)
{
    if (!rsx_sl_up() || !dev) return -1;
    s_dev = dev;
    sl::Result r = p_slSetD3DDevice(dev);
    if (r != sl::Result::eOk) { fprintf(stderr, "[SL] slSetD3DDevice failed (%s)%c", res_name(r), 10); s_dead = 1; return -1; }
    /* feature functions: Reflex + PCL (DLSS-G needs both), DLSS-G */
    int fok = feat_fn(sl::kFeatureReflex, p_slReflexSetOptions, "slReflexSetOptions")
            & feat_fn(sl::kFeatureReflex, p_slReflexSleep, "slReflexSleep")
            & feat_fn(sl::kFeaturePCL, p_slPCLSetMarker, "slPCLSetMarker");
    feat_fn(sl::kFeatureReflex, p_slReflexGetState, "slReflexGetState");
    feat_fn(sl::kFeaturePCL, p_slPCLGetState, "slPCLGetState");
    if (!fok) { s_dead = 1; return -1; }
    sl::ReflexOptions ro{};
    /* DLSS-G will not generate frames with Reflex off (sl.dlss_g: eDLSSGStatusFailReflexNotDetectedAtRuntime;
     * sl.reflex only publishes the frame index DLSS-G checks while its mode is not eOff), so with DLSS-G Reflex
     * runs in its plain low-latency mode, as games with DLSS-G do. No boost. SL_REFLEX=0/1/2 overrides it
     * (0 = off: DLSS-G then shows no generated frames) -- for measurement only. */
    {
        int m = 1;
        if (const char* e = getenv("SL_REFLEX")) m = atoi(e);
        ro.mode = m <= 0 ? sl::ReflexMode::eOff : m == 1 ? sl::ReflexMode::eLowLatency : sl::ReflexMode::eLowLatencyWithBoost;
        r = p_slReflexSetOptions(ro);
        if (r != sl::Result::eOk) fprintf(stderr, "[SL] slReflexSetOptions failed (%s)%c", res_name(r), 10);
        else fprintf(stderr, "[SL] Reflex low-latency mode %s (DLSS-G needs it on)%c", m <= 0 ? "off" : m == 1 ? "on" : "on + boost", 10);
    }
    if (p_slPCLGetState) { sl::PCLState ps{}; if (p_slPCLGetState(ps) == sl::Result::eOk) s_pcl_msg = (LONG)ps.statsWindowMessage; }
    s_feat = 1;
    {
        LUID luid = dev->GetAdapterLuid();
        sl::AdapterInfo ai{}; ai.deviceLUID = (uint8_t*)&luid; ai.deviceLUIDSizeInBytes = sizeof luid;
        r = p_slIsFeatureSupported(sl::kFeatureDLSS_G, ai);
        bool loaded = false; p_slIsFeatureLoaded(sl::kFeatureDLSS_G, loaded);
        if (r == sl::Result::eOk && loaded
            && feat_fn(sl::kFeatureDLSS_G, p_slDLSSGSetOptions, "slDLSSGSetOptions")
            && feat_fn(sl::kFeatureDLSS_G, p_slDLSSGGetState, "slDLSSGGetState")) s_dlssg = 1;
        else fprintf(stderr, "[SL] DLSS frame generation not supported here (%s, %s) -- off (Reflex markers stay)%c", res_name(r),
                     loaded ? "loaded" : "not loaded", 10);
    }
    ID3D12Device* proxy = dev;
    r = p_slUpgradeInterface((void**)&proxy);
    if (r != sl::Result::eOk || !proxy) { fprintf(stderr, "[SL] device proxy failed (%s)%c", res_name(r), 10); s_dead = 1; return -1; }
    const HRESULT hr = proxy->CreateCommandQueue(desc, __uuidof(ID3D12CommandQueue), queue);
    /* the queue is native; the proxy only had to see its creation. The proxy is released with Streamline. */
    return (long)hr;
}

void rsx_sl_upgrade_factory(void** factory)
{
    if (!rsx_sl_up() || !s_dlssg || !factory || !*factory) return;
    void* f = *factory;
    const sl::Result r = p_slUpgradeInterface(&f);
    if (r != sl::Result::eOk || !f) { fprintf(stderr, "[SL] factory proxy failed (%s) -- DLSS frame generation off%c", res_name(r), 10); return; }
    *factory = f;
    s_proxied = 1;
}

void rsx_sl_swapchain_ready(uint32_t w, uint32_t h)
{
    s_out_w = w; s_out_h = h;
    if (!rsx_sl_fg_active()) return;
    sl::DLSSGState st{};
    sl::DLSSGOptions o{};
    if (p_slDLSSGGetState(sl::ViewportHandle(0), st, &o) == sl::Result::eOk)
        fprintf(stderr, "[SL] DLSS frame generation ready: %ux%u, status 0x%X, min size %u, up to %u generated frames, VSync %s%c", w, h,
                (unsigned)st.status, st.minWidthOrHeight, st.numFramesToGenerateMax,
                st.bIsVsyncSupportAvailable == sl::Boolean::eTrue ? "supported" : "not supported", 10);
}

void rsx_sl_shutdown(void)
{
    if (!s_up) return;
    if (p_slShutdown) p_slShutdown();
    s_up = 0; s_feat = 0; s_dlssg = 0;
}

void rsx_sl_guest_flip(uint32_t seq)
{
    if (!s_feat) return;
    marker(sl::PCLMarker::eSimulationEnd, seq);
    InterlockedExchange(&s_sim_frame, (LONG)(seq + 1));
    if (sl::FrameToken* t = token(seq + 1)) {
        p_slReflexSleep(*t);   /* required every frame; returns at once with low-latency mode off */
        p_slPCLSetMarker(sl::PCLMarker::eSimulationStart, *t);
    }
}
void rsx_sl_render_start(uint32_t frame) { s_exec_frame = frame; marker(sl::PCLMarker::eRenderSubmitStart, frame); }
void rsx_sl_render_end(uint32_t frame) { marker(sl::PCLMarker::eRenderSubmitEnd, frame); }
void rsx_sl_present_start(uint32_t frame) { marker(sl::PCLMarker::ePresentStart, frame); }
void rsx_sl_present_end(uint32_t frame) { marker(sl::PCLMarker::ePresentEnd, frame); stats_tick(frame); }
void rsx_sl_window_message(unsigned msg)
{
    if (!s_feat || !s_pcl_msg || msg != (unsigned)s_pcl_msg) return;
    marker(sl::PCLMarker::ePCLatencyPing, (uint32_t)s_sim_frame);
}

void rsx_sl_frame_inputs(ID3D12GraphicsCommandList* cl, const rsx_sl_frame_in* in)
{
    s_in_ok = 0;
    if (!rsx_sl_fg_active() || !cl || !in) return;
    if (!in->on || !in->depth || !in->mvec) { s_hudless = nullptr; return; }
    sl::FrameToken* t = token(s_exec_frame);
    if (!t) return;
    s_hudless = in->hudless;
    s_out_w = in->out_w; s_out_h = in->out_h;

    sl::Constants c{};
    float inv[16], inv_p[16];
    static const float id[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
    to_sl(c.cameraViewToClip, in->cam);
    to_sl(c.clipToCameraView, invert4(in->cam, inv) ? inv : id);
    to_sl(c.clipToLensClip, id);
    to_sl(c.clipToPrevClip, in->clip_to_prev);
    to_sl(c.prevClipToClip, invert4(in->clip_to_prev, inv_p) ? inv_p : id);
    c.jitterOffset = sl::float2(in->jitter_x, in->jitter_y);
    c.mvecScale = sl::float2(1.0f / (float)in->render_w, 1.0f / (float)in->render_h);   /* vectors are in render pixels */
    c.cameraPinholeOffset = sl::float2(0.0f, 0.0f);
    c.cameraPos = sl::float3(in->cam_pos[0], in->cam_pos[1], in->cam_pos[2]);
    c.cameraUp = sl::float3(in->cam_up[0], in->cam_up[1], in->cam_up[2]);
    c.cameraRight = sl::float3(in->cam_right[0], in->cam_right[1], in->cam_right[2]);
    c.cameraFwd = sl::float3(in->cam_fwd[0], in->cam_fwd[1], in->cam_fwd[2]);
    c.cameraNear = in->near_p; c.cameraFar = in->far_p; c.cameraFOV = in->fov_v;
    c.cameraAspectRatio = (float)in->render_w / (float)in->render_h;
    c.depthInverted = sl::Boolean::eFalse;
    c.cameraMotionIncluded = sl::Boolean::eTrue;
    c.motionVectors3D = sl::Boolean::eFalse;
    c.reset = in->reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    s_tr_reset = in->reset; s_tr_frames++; if (in->reset) s_tr_resets++;
    c.orthographicProjection = sl::Boolean::eFalse;
    c.motionVectorsDilated = sl::Boolean::eFalse;
    c.motionVectorsJittered = sl::Boolean::eFalse;
    sl::Result r = p_slSetConstants(c, *t, sl::ViewportHandle(0));
    if (r != sl::Result::eOk) { static int n = 0; if (n++ < 5) fprintf(stderr, "[SL] slSetConstants failed (%s)%c", res_name(r), 10); return; }

    sl::Extent ext{}; ext.left = 0; ext.top = 0; ext.width = in->render_w; ext.height = in->render_h;
    sl::Extent oext{}; oext.left = 0; oext.top = 0; oext.width = in->out_w; oext.height = in->out_h;
    sl::Resource depth(sl::ResourceType::eTex2d, in->depth, nullptr, nullptr, in->depth_state);
    sl::Resource mvec(sl::ResourceType::eTex2d, in->mvec, nullptr, nullptr, in->mvec_state);
    sl::Resource hud(sl::ResourceType::eTex2d, in->hudless, nullptr, nullptr, in->hudless_state);
    sl::ResourceTag tags[3] = {
        sl::ResourceTag(&depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &ext),
        sl::ResourceTag(&mvec, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &ext),
        sl::ResourceTag(in->hudless ? &hud : nullptr, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &oext),
    };
    r = p_slSetTagForFrame(*t, sl::ViewportHandle(0), tags, 3, (sl::CommandBuffer*)cl);
    if (r != sl::Result::eOk) { static int n = 0; if (n++ < 5) fprintf(stderr, "[SL] slSetTagForFrame failed (%s)%c", res_name(r), 10); return; }
    s_in_ok = 1;
}

int rsx_sl_after_overlay(ID3D12GraphicsCommandList* cl, ID3D12Resource* bb, int menu)
{
    if (!rsx_sl_fg_active() || !cl || !bb) return 0;
    const int on = s_in_ok && !menu;
    int ua = 0;
    sl::FrameToken* t = token(s_exec_frame);
    if (on && t) {
        ua = ui_alpha(cl, bb);
        sl::Extent oext{}; oext.left = 0; oext.top = 0; oext.width = s_out_w; oext.height = s_out_h;
        sl::Resource ur(sl::ResourceType::eTex2d, s_ua, nullptr, nullptr, (uint32_t)D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        sl::ResourceTag tag(ua ? &ur : nullptr, sl::kBufferTypeUIAlpha, sl::ResourceLifecycle::eValidUntilPresent, &oext);
        p_slSetTagForFrame(*t, sl::ViewportHandle(0), &tag, 1, (sl::CommandBuffer*)cl);
    }
    const int recomp = (on && ua && s_hudless && s_uirecomp) ? 1 : 0;
    if (on != s_mode_set || recomp != s_recomp_set) {
        sl::DLSSGOptions o{};
        o.mode = on ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
        o.numFramesToGenerate = 1;   /* 2x */
        o.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;   /* menus / videos switch it off without a re-allocation stutter */
        o.onErrorCallback = api_error;
        o.enableUserInterfaceRecomposition = recomp ? sl::Boolean::eTrue : sl::Boolean::eFalse;
        const sl::Result r = p_slDLSSGSetOptions(sl::ViewportHandle(0), o);
        if (r != sl::Result::eOk) { static int n = 0; if (n++ < 5) fprintf(stderr, "[SL] slDLSSGSetOptions failed (%s)%c", res_name(r), 10); }
        else {
            static int first = 1;
            if (on && first) { first = 0; fprintf(stderr, "[SL] DLSS frame generation on (2x, HUD-less %s, UI alpha %s, UI recomposition %s)%c",
                                                  s_hudless ? "yes" : "no", ua ? "yes" : "no", recomp ? "on" : "off", 10); }
        }
        s_opt_calls++; s_on_flips += on != s_mode_set; s_recomp_flips += recomp != s_recomp_set;
        if (s_trace) {
            fprintf(stderr, "[DLSSG-T] options: mode %d -> %d, recomposition %d -> %d (exec frame %u, inputs %d, menu %d, UI alpha %d)%c",
                    s_mode_set, on, s_recomp_set, recomp, s_exec_frame, s_in_ok, menu, ua, 10);
            if (on && !s_mode_set) s_trace_left = 120;
        }
        s_mode_set = on; s_recomp_set = recomp;
    }
    return on;
}

} // extern "C"
