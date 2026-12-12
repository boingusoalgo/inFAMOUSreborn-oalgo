/* NVIDIA DLSS Frame Generation through NVIDIA Streamline -- rsx_sl.cpp.
 *
 * Built when the Streamline SDK sits next to the checkout (sl-sdk/include/sl.h; see CMakeLists.txt), which defines
 * PS3RECOMP_SL. Off unless asked for: FRAME_GEN=dlss (in-game Settings menu > Frame Generation > On (DLSS)).
 * Nothing from the SDK is linked: sl.interposer.dll is loaded at run time (after its NVIDIA signature is checked) from
 * next to the exe, else ..\..\sl-sdk\bin\x64 (SL_DLL_DIR overrides), and the plugins (sl.common, sl.dlss_g, sl.reflex,
 * sl.pcl + nvngx_dlssg.dll) from the same folder.
 *
 * Streamline is set up with manual hooking: the port keeps its native device, queue lists and resources; only the
 * swap chain creation (DXGI factory proxy) and the command queue creation (device proxy) go through Streamline, and
 * the swap chain the port presents with is Streamline's proxy. DLSS-G 2x then presents a generated frame between
 * every two real ones. Its inputs come from rsx_dlss.cpp (scene depth, camera motion vectors, HUD-less image and
 * camera, at the game's own resolution -- there is no upscaler); the UI alpha is the difference between the presented frame and
 * the HUD-less image, so the game's HUD and the port's overlay both count as UI.
 *
 * sl.reflex and sl.pcl are loaded because DLSS-G needs them, and get the PC latency markers every frame:
 *   simulation start / end   guest main thread, at each flip request (cellGcmSys.c)
 *   render submit start / end the render thread, from the first replay of a presented frame to its ExecuteCommandLists
 *   present start / end      around Present
 * Reflex low-latency mode is ON while DLSS-G is (DLSS-G refuses to run without it; SL_REFLEX=0/1/2 overrides:
 * off / low latency / low latency + boost).
 * The frame id of a presented frame is the sequence number of the flip that ends it: cellGcmSys.c puts it into the
 * flip marker it writes into the command stream, and the FIFO drain reads it back (g_gcm_fifo_flip_seq).
 *
 * Env: FRAME_GEN=dlss on. DLSS_FG_UIRECOMP=0 no UI recomposition. DLSS_FG_STATS=1 every 5 s:
 *      presented / real frames and the Reflex latency report (sim start -> GPU render end, ms) in stderr.
 *      DLSS_FG_TRACE=1 (debug): per-frame DLSS-G state around every change, in stderr.
 *      SL_LOG=verbose Streamline's verbose log. SL_DLL_DIR=<dir> where sl.interposer.dll is.
 */
#ifndef RSX_SL_H
#define RSX_SL_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
struct ID3D12CommandQueue;
struct D3D12_COMMAND_QUEUE_DESC;

/* DLSS-G asked for (config only; Streamline not loaded yet). */
int  rsx_sl_wanted(void);
/* Before the DXGI factory and the device are created: load and start Streamline (slInit, manual hooking).
 * Returns 1 when Streamline is up. */
int  rsx_sl_init(void);
int  rsx_sl_up(void);
/* After the device: hand it to Streamline and create the command queue through its device proxy. Returns the HRESULT
 * of CreateCommandQueue (or -1 when Streamline is not up: the caller then creates it itself). */
long rsx_sl_create_queue(struct ID3D12Device* dev, const struct D3D12_COMMAND_QUEUE_DESC* desc, void** queue);
/* Before CreateSwapChainForHwnd: replace *factory (IDXGIFactory4*) with Streamline's proxy. */
void rsx_sl_upgrade_factory(void** factory);
/* Right after the swap chain is created: checks DLSS-G can run on it (slDLSSGGetState). */
void rsx_sl_swapchain_ready(uint32_t w, uint32_t h);
void rsx_sl_shutdown(void);

/* Markers (no-ops unless Streamline is up). */
void rsx_sl_guest_flip(uint32_t seq);          /* guest main thread: flip seq requested -> sim end seq, sim start seq+1 */
void rsx_sl_render_start(uint32_t frame);      /* render thread: first replay of presented frame `frame` */
void rsx_sl_render_end(uint32_t frame);        /* render thread: after that frame's ExecuteCommandLists */
void rsx_sl_present_start(uint32_t frame);
void rsx_sl_present_end(uint32_t frame);
void rsx_sl_window_message(unsigned msg);       /* window procedure: PC latency ping */

/* rsx_dlss.cpp, end of a presented frame, before the port's overlay. on = a gameplay frame with valid inputs (else
 * DLSS-G is off for it). The resources stay valid until Present. Matrices are row-major for column vectors (clip =
 * M * v), as rsx_dlss.cpp keeps them; cam = camera-relative world -> clip, clip_to_prev = this clip -> last clip. */
typedef struct rsx_sl_frame_in {
    int on;
    struct ID3D12Resource *depth, *mvec, *hudless;    /* depth R32F + motion vectors R16G16F (render size), hudless RGBA8 */
    uint32_t depth_state, mvec_state, hudless_state;  /* D3D12_RESOURCE_STATES at Present */
    uint32_t render_w, render_h, out_w, out_h;
    float cam[16], clip_to_prev[16];
    float jitter_x, jitter_y;                          /* render pixels */
    float near_p, far_p, fov_v;
    float cam_pos[3], cam_right[3], cam_up[3], cam_fwd[3];
    int reset;
} rsx_sl_frame_in;
void rsx_sl_frame_inputs(struct ID3D12GraphicsCommandList* cl, const rsx_sl_frame_in* in);
/* Backend, after the port's overlay is drawn (back buffer in RENDER_TARGET, restored on return): UI alpha + the
 * frame's DLSS-G options. menu = a full-screen port menu is open. */
int  rsx_sl_after_overlay(struct ID3D12GraphicsCommandList* cl, struct ID3D12Resource* backbuffer, int menu);   /* 1 = DLSS-G on for this frame */
int  rsx_sl_fg_active(void);     /* DLSS-G set up (Streamline up, swap chain proxied) */
int  rsx_sl_dlssg_supported(void); /* Streamline up and DLSS-G supported (known once the device is set) */
void* rsx_sl_native(void* proxy); /* the native interface behind a Streamline proxy (or proxy itself) */

#ifdef __cplusplus
}
#endif
#endif
