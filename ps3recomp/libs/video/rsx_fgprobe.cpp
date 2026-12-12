/* Frame generation measurement (debug; nothing runs unless asked): FG_LATENCY=1 and/or FG_SHOT=<n>.
 *
 * Works the same with no frame generation, AMD FSR frame generation and NVIDIA DLSS-G, by watching the presents that
 * really reach DXGI: the vtable of the native swap chain gets a Present / Present1 hook (FSR's and Streamline's own
 * swap chains are the same DXGI class, so their presents -- real and generated -- go through it too).
 *
 * Each frame the port presents is queued with its frame id (the guest flip that ended it, rsx_dlss.h) and whether a
 * generated frame should come before it; the native presents are then matched in order: with generation, first the
 * generated frame, then the real one (both interpolators show the generated frame between the previous and this
 * real frame). AMD's present callback says exactly which kind each present is (rsx_fglat_next_is_generated); for
 * DLSS-G the order is assumed (a generated frame for every frame that follows another generated-on frame).
 *
 * FG_LATENCY=1: every 5 s in stderr:
 *   real fps (the port's presents), shown fps (DXGI presents), the gaps between DXGI presents (avg / p99 / max),
 *   latency = guest simulation start (the previous flip request) -> the DXGI present of that frame's real image
 *   (avg / p50 / p95), and the part of it after the port's own Present call (the frame generation hold).
 * FG_SHOT=<n> (FG_SHOT_DIR=<dir>, default .): every n-th frame with generation, the generated image and the real
 * one after it are read back right before they go to DXGI and written as fgshot_<k>_gen.png / _real.png. */
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

extern "C" int stbi_write_png(char const* filename, int w, int h, int comp, const void* data, int stride_in_bytes);

namespace {
int s_on = -1, s_shot_every = 0;
char s_shot_dir[MAX_PATH] = ".";
void cfg()
{
    if (s_on >= 0) return;
    const char* e = getenv("FG_LATENCY");
    s_on = (e && *e && *e != '0') ? 1 : 0;
    if ((e = getenv("FG_SHOT")) && atoi(e) > 0) { s_shot_every = atoi(e); s_on = 1; }
    if ((e = getenv("FG_SHOT_DIR")) && *e) snprintf(s_shot_dir, sizeof s_shot_dir, "%s", e);
}

LARGE_INTEGER s_freq;
LONGLONG s_sim[64];                 /* simulation start of frame id & 63 */
struct QF { uint32_t frame; int fg; int gen_seen; LONGLONG t_app; };
QF s_q[64]; unsigned s_qh = 0, s_qt = 0;   /* ring: head (oldest) .. tail */
SRWLOCK s_lock = SRWLOCK_INIT;
int s_prev_on = 0;
thread_local int t_exact = -1;      /* AMD's present callback: the next present on this thread is generated (1) / real (0) */

/* stats window */
LONGLONG s_win0 = 0, s_last_native = 0;
uint64_t s_n_real_app = 0, s_n_native = 0, s_n_gen = 0, s_mismatch = 0, s_dropped = 0;
std::vector<float> s_gaps, s_lat, s_hold;

inline double ms(LONGLONG d) { return (double)d * 1000.0 / (double)s_freq.QuadPart; }
float pct(std::vector<float>& v, double p)
{
    if (v.empty()) return 0.0f;
    std::sort(v.begin(), v.end());
    size_t i = (size_t)(p * (double)(v.size() - 1) + 0.5);
    return v[std::min(i, v.size() - 1)];
}
float avg(const std::vector<float>& v) { double s = 0; for (float x : v) s += x; return v.empty() ? 0.0f : (float)(s / (double)v.size()); }

void report(LONGLONG now)
{
    if (!s_win0) { s_win0 = now; return; }
    const double sec = ms(now - s_win0) / 1000.0;
    if (sec < 5.0) return;
    const float ga = avg(s_gaps), la = avg(s_lat), ha = avg(s_hold);
    fprintf(stderr, "[FGLAT] %.1f s: real %.1f fps, shown %.1f fps (%llu generated); present gaps avg %.2f p99 %.2f max %.2f ms; "
                    "latency sim start -> real image at DXGI avg %.2f p50 %.2f p95 %.2f ms (%zu frames), after the port's Present avg %.2f ms; "
                    "order checks off %llu, dropped %llu%c",
            sec, s_n_real_app / sec, s_n_native / sec, (unsigned long long)s_n_gen, ga, pct(s_gaps, 0.99), pct(s_gaps, 1.0),
            la, pct(s_lat, 0.5), pct(s_lat, 0.95), s_lat.size(), ha, (unsigned long long)s_mismatch, (unsigned long long)s_dropped, 10);
    s_gaps.clear(); s_lat.clear(); s_hold.clear();
    s_n_real_app = s_n_native = s_n_gen = s_mismatch = s_dropped = 0;
    s_win0 = now;
}

/* ---------------------------------------------------------------- FG_SHOT: read back the image about to be presented */
struct Shot { ID3D12Resource* buf = nullptr; uint32_t w = 0, h = 0, pitch = 0; int pending = 0; uint64_t fence_v = 0; unsigned k = 0; int gen = 0; };
Shot s_shot[2];
ID3D12Device* s_sdev = nullptr;
ID3D12CommandAllocator* s_salloc = nullptr;
ID3D12GraphicsCommandList* s_slist = nullptr;
ID3D12Fence* s_sfence = nullptr;
uint64_t s_sfence_v = 0;
uint64_t s_gen_count = 0;
unsigned s_shot_k = 0;
int s_arm_real = 0;

void shot_write(Shot& s)
{
    if (s_sfence->GetCompletedValue() < s.fence_v) return;   /* not landed yet: next present */
    s.pending = 0;
    void* p = nullptr;
    D3D12_RANGE r = { 0, (SIZE_T)s.pitch * s.h };
    if (FAILED(s.buf->Map(0, &r, &p)) || !p) { fprintf(stderr, "[FGLAT] capture: Map failed%c", 10); return; }
    char path[MAX_PATH + 64];
    snprintf(path, sizeof path, "%s\\fgshot_%03u_%s.png", s_shot_dir, s.k, s.gen ? "gen" : "real");
    /* RGBA8 with the alpha forced opaque */
    std::vector<unsigned char> px((size_t)s.w * s.h * 4);
    for (uint32_t y = 0; y < s.h; y++) {
        const unsigned char* src = (const unsigned char*)p + (size_t)y * s.pitch;
        unsigned char* dst = &px[(size_t)y * s.w * 4];
        memcpy(dst, src, (size_t)s.w * 4);
        for (uint32_t x = 0; x < s.w; x++) dst[x * 4 + 3] = 255;
    }
    D3D12_RANGE nw = { 0, 0 };
    s.buf->Unmap(0, &nw);
    if (stbi_write_png(path, (int)s.w, (int)s.h, 4, px.data(), (int)s.w * 4)) fprintf(stderr, "[FGLAT] wrote %s%c", path, 10);
    else fprintf(stderr, "[FGLAT] capture: could not write %s%c", path, 10);
}

/* The swap chain that frame generation presents on does not give out its queue (GetDevice fails on it), so the copy
 * runs on a queue of our own, one present later: by then the image of the earlier present is finished (it was
 * submitted before that Present call), and its buffer is not drawn into again until the swap chain comes round to
 * it. */
ID3D12CommandQueue* s_sq = nullptr;
struct Req { int armed = 0; UINT idx = 0; int gen = 0; };
Req s_req[2];

void shot_request(IDXGISwapChain* sc, int slot, int gen)
{
    IDXGISwapChain3* sc3 = nullptr;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3) return;
    s_req[slot].idx = sc3->GetCurrentBackBufferIndex(); s_req[slot].gen = gen; s_req[slot].armed = 1;
    sc3->Release();
}

void shot_take(IDXGISwapChain* sc, int slot, UINT idx, int gen)
{
    Shot& s = s_shot[slot];
    IDXGISwapChain3* sc3 = nullptr;
    ID3D12CommandQueue* q = nullptr;
    ID3D12Resource* bb = nullptr;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3))) || !sc3) return;
    if (SUCCEEDED(sc3->GetBuffer(idx, IID_PPV_ARGS(&bb))) && bb) {
        if (!s_sdev) {
            bb->GetDevice(IID_PPV_ARGS(&s_sdev));
            if (s_sdev) {
                D3D12_COMMAND_QUEUE_DESC qd = {}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
                s_sdev->CreateCommandQueue(&qd, IID_PPV_ARGS(&s_sq));
                s_sdev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s_salloc));
                if (s_salloc) s_sdev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_salloc, nullptr, IID_PPV_ARGS(&s_slist));
                if (s_slist) s_slist->Close();
                s_sdev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s_sfence));
            }
        }
        if (s_sq) { q = s_sq; q->AddRef(); }
        const D3D12_RESOURCE_DESC d = bb->GetDesc();
        if (q && s_slist && s_sfence && s_sfence->GetCompletedValue() >= s_sfence_v) {
            if (!s.buf || s.w != (uint32_t)d.Width || s.h != d.Height) {
                if (s.buf) { s.buf->Release(); s.buf = nullptr; }
                s.w = (uint32_t)d.Width; s.h = d.Height; s.pitch = (s.w * 4 + 255) & ~255u;
                D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC rd = {};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = (UINT64)s.pitch * s.h; rd.Height = 1;
                rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                s_sdev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s.buf));
            }
            if (s.buf && d.Format == DXGI_FORMAT_R8G8B8A8_UNORM) {
                s_salloc->Reset(); s_slist->Reset(s_salloc, nullptr);
                D3D12_RESOURCE_BARRIER b = {};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = bb;
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                s_slist->ResourceBarrier(1, &b);
                D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
                dst.pResource = s.buf; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                dst.PlacedFootprint.Footprint.Width = s.w; dst.PlacedFootprint.Footprint.Height = s.h;
                dst.PlacedFootprint.Footprint.Depth = 1; dst.PlacedFootprint.Footprint.RowPitch = s.pitch;
                src.pResource = bb; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                s_slist->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
                s_slist->ResourceBarrier(1, &b);
                s_slist->Close();
                ID3D12CommandList* l[] = { s_slist };
                q->ExecuteCommandLists(1, l);
                q->Signal(s_sfence, ++s_sfence_v);
                s.pending = 1; s.fence_v = s_sfence_v; s.k = s_shot_k; s.gen = gen;
            }
        }
    }
    {
        static int said = 0;
        if (!s.pending && said++ < 3)
            fprintf(stderr, "[FGLAT] capture skipped: queue %d, back buffer %d, list %d, fence %d, buffer %d, format %d%c", q != nullptr, bb != nullptr,
                    s_slist != nullptr, s_sfence != nullptr, s.buf != nullptr, bb ? (int)bb->GetDesc().Format : -1, 10);
    }
    if (bb) bb->Release();
    if (q) q->Release();
    sc3->Release();
}

void on_native_present(IDXGISwapChain* sc)
{
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    const int exact = t_exact; t_exact = -1;
    AcquireSRWLockExclusive(&s_lock);
    if (s_last_native) s_gaps.push_back((float)ms(t.QuadPart - s_last_native));
    s_last_native = t.QuadPart;
    s_n_native++;
    int gen = 0;
    if (s_qh != s_qt) {
        QF& f = s_q[s_qh & 63];
        const int expect = f.fg && !f.gen_seen;
        gen = exact >= 0 ? exact : expect;
        if (exact >= 0 && exact != expect) s_mismatch++;
        if (gen) { f.gen_seen = 1; s_n_gen++; }
        else {
            const LONGLONG sim = s_sim[f.frame & 63];
            if (sim && t.QuadPart > sim && ms(t.QuadPart - sim) < 1000.0) s_lat.push_back((float)ms(t.QuadPart - sim));
            s_hold.push_back((float)ms(t.QuadPart - f.t_app));
            s_qh++;
        }
    } else if (exact == 1) { gen = 1; s_n_gen++; }
    for (Shot& s : s_shot) if (s.pending) shot_write(s);
    for (int i = 0; i < 2; i++) if (s_req[i].armed) { s_req[i].armed = 0; shot_take(sc, i, s_req[i].idx, s_req[i].gen); }
    if (s_shot_every > 0) {
        if (gen) {
            if ((s_gen_count++ % (uint64_t)s_shot_every) == 0 && !s_shot[0].pending && !s_shot[1].pending) {
                s_shot_k++; shot_request(sc, 0, 1); s_arm_real = 1;
            }
        } else if (s_arm_real) { s_arm_real = 0; shot_request(sc, 1, 0); }
    }
    report(t.QuadPart);
    ReleaseSRWLockExclusive(&s_lock);
}

typedef HRESULT(STDMETHODCALLTYPE* PresentFn)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* Present1Fn)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
PresentFn o_present = nullptr;
Present1Fn o_present1 = nullptr;
HRESULT STDMETHODCALLTYPE h_present(IDXGISwapChain* sc, UINT si, UINT fl)
{
    if (!(fl & DXGI_PRESENT_TEST)) on_native_present(sc);
    return o_present(sc, si, fl);
}
HRESULT STDMETHODCALLTYPE h_present1(IDXGISwapChain1* sc, UINT si, UINT fl, const DXGI_PRESENT_PARAMETERS* pp)
{
    if (!(fl & DXGI_PRESENT_TEST)) on_native_present(sc);
    return o_present1(sc, si, fl, pp);
}
} // namespace

extern "C" {

int rsx_fglat_on(void) { cfg(); return s_on; }

void rsx_fglat_guest_flip(uint32_t seq)
{
    if (!rsx_fglat_on()) return;
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    s_sim[(seq + 1) & 63] = t.QuadPart;   /* the next frame's simulation starts now */
}

void rsx_fglat_app_present(uint32_t frame, int fg_on)
{
    if (!rsx_fglat_on()) return;
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    AcquireSRWLockExclusive(&s_lock);
    if (s_qt - s_qh >= 60) { s_qh++; s_dropped++; }   /* presents not matched (should not happen): forget the oldest */
    QF& f = s_q[s_qt & 63];
    f.frame = frame; f.fg = fg_on && s_prev_on; f.gen_seen = 0; f.t_app = t.QuadPart;
    s_qt++;
    s_prev_on = fg_on;
    s_n_real_app++;
    ReleaseSRWLockExclusive(&s_lock);
}

void rsx_fglat_next_is_generated(int gen) { t_exact = gen ? 1 : 0; }

/* the native swap chain (not a proxy): its class vtable gets the Present / Present1 hooks */
void rsx_fglat_hook_swapchain(void* native)
{
    if (!rsx_fglat_on() || !native || o_present) return;
    QueryPerformanceFrequency(&s_freq);
    void** vt = *(void***)native;
    DWORD old;
    if (!VirtualProtect(&vt[8], sizeof(void*) * 15, PAGE_EXECUTE_READWRITE, &old)) return;
    o_present = (PresentFn)vt[8]; vt[8] = (void*)h_present;
    o_present1 = (Present1Fn)vt[22]; vt[22] = (void*)h_present1;
    VirtualProtect(&vt[8], sizeof(void*) * 15, old, &old);
    fprintf(stderr, "[FGLAT] frame generation measurement on (DXGI Present hooks)%s%c", s_shot_every ? ", FG_SHOT captures" : "", 10);
}

} // extern "C"
