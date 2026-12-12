/* Frame generation for the D3D12 backend -- rsx_dlss.cpp: NVIDIA DLSS frame generation (rsx_sl.cpp, Streamline) or
 * AMD FSR frame generation, at the game's own resolution. There is no upscaling: the game renders at its internal
 * resolution (RES_SCALE) and the back buffer is presented as rendered; frame generation adds a generated frame
 * between every two real ones.
 *
 * Built when the NVIDIA Streamline SDK (sl-sdk/, PS3RECOMP_SL) and/or the AMD FSR SDK (fsr-sdk/, PS3RECOMP_FFX) sits
 * next to the checkout (see CMakeLists.txt); either defines PS3RECOMP_DLSS. Off unless FRAME_GEN=dlss or
 * FRAME_GEN=fsr (in-game Settings menu > Frame Generation; settings.ini). DLSS frame generation turns on NVIDIA
 * Reflex low latency while it runs (it needs it).
 *
 * What the backend provides:
 *   - record time (FIFO thread): each draw's camera constants (rsx_dlss_note_draw), for the camera and its movement;
 *   - hand-off (render_frame): the camera of the batch going to the render thread;
 *   - replay: the scene depth right after the last scene draw and the pre-HUD image right after the composite;
 *   - end of the presented frame (render thread): rsx_dlss_frame_end makes the motion vectors and hands depth,
 *     vectors, the pre-HUD image and the camera to frame generation, before the port's own overlay (FPS counter,
 *     settings menu, dialogs) is drawn. Frames without a 3D scene (menus, loading screens, videos) get none, and
 *     frame generation is off for them.
 *
 * Env: FRAME_GEN=off|dlss|fsr (above). DLSS_MV=0 zero motion vectors (debug). DLSS_MVFIX=0: camera motion only (no
 *      zero-motion fallback for objects moving with the camera, e.g. Cole while running). DLSS_PROBE=<n>: write one
 *      gameplay frame's vertex-constant layout (dlss_probe.txt + dlss_probe_vs_*.hlsl in the working directory)
 *      after n gameplay frames.
 *      FSR_DLL_DIR=<dir> where amd_fidelityfx_loader_dx12.dll is (default: next to the exe, then
 *      ..\..\fsr-sdk\Kits\FidelityFX\signedbin).
 *      DLSS frame generation's own switches: rsx_sl.h. FG_LATENCY=1 / FG_SHOT=<n>: frame generation measurement
 *      (rsx_fgprobe.cpp).
 */
#ifndef RSX_DLSS_H
#define RSX_DLSS_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
struct ID3D12CommandQueue;

typedef struct rsx_dlss_draw_info {
    uint32_t frame;                 /* batch number being recorded (s_frame_no) */
    uint32_t rec_index;             /* the draw's record index in its batch */
    int vs_idx; uint32_t vs_hash;
    const char* vs_src;             /* decompiled HLSL of the draw's vertex program (may be NULL) */
    const uint32_t* cuse;           /* 16 words: vertex constants the program reads (NULL = unknown) */
    const float* consts;            /* rsx_state vertex constants, 512 x float4 */
    uint32_t rt_off, rt_w, rt_h, zeta_off, zw, zh;
    uint32_t vp_x, vp_y, vp_w, vp_h;
    uint32_t fp_addr, vcount, color_target, mrt;
    int depth_test, depth_mask, blend;
    float posscale[3], posoffset[3];
    uint32_t guest_w, guest_h;      /* guest display size (1280x720) */
} rsx_dlss_draw_info;

/* FRAME_GEN: 0 off, 1 AMD FSR frame generation, 2 NVIDIA DLSS frame generation (what was asked for, not what runs). */
int   rsx_fg_choice(void);
/* Device creation (w x h = the render size = the back buffer). Afterwards rsx_dlss_active() says whether the chosen
 * frame generation can run (its inputs are made). */
void  rsx_dlss_device_init(struct ID3D12Device* dev, uint32_t w, uint32_t h);
int   rsx_dlss_active(void);
int   rsx_dlss_probe_on(void);
/* Right after the swap chain is created, before its buffers are taken: FRAME_GEN=fsr replaces it (*swapchain3, the port's
 * IDXGISwapChain3 and only reference to it) with AMD's frame generation swap chain. Returns 1 when replaced, 0 when
 * not (the swap chain is unchanged), -1 when no swap chain is left. */
int   rsx_dlss_wrap_swapchain(void** swapchain3, struct ID3D12CommandQueue* queue);

/* Record time. qualifies: this draw rasterizes the main scene (its camera constants are tracked). */
int   rsx_dlss_draw_qualifies(int depth_test, uint32_t zeta_off, uint32_t zw, uint32_t zh, uint32_t rt_off,
                              uint32_t rt_w, uint32_t rt_h, uint32_t vp_w, uint32_t vp_h,
                              uint32_t guest_w, uint32_t guest_h);
void  rsx_dlss_note_draw(const rsx_dlss_draw_info* di, int qualifies);   /* camera tracking + probe */

/* render_frame: the batch just handed to the render thread; present = it ends with a Present. */
void  rsx_dlss_handoff(int present);
int   rsx_dlss_hooks_on(void);   /* frame generation / probe configured (per-draw hooks needed) */
uint32_t rsx_dlss_exec_zeta(void);   /* main depth surface (guest offset) of the batch being executed */
/* Replay: index of the batch's last main-scene draw (0xFFFFFFFF = none). Right after it the scene depth is complete;
 * the game clears it later in the frame (its HUD draws with depth), so the backend hands it over there. */
uint32_t rsx_dlss_exec_last_scene_draw(void);
void  rsx_dlss_capture_depth(struct ID3D12GraphicsCommandList* cl, struct ID3D12Resource* zeta, uint32_t* zeta_state);
/* Replay: index of the full-screen draw that composites the finished scene onto the display buffer (0xFFFFFFFF =
 * none). Right after it the backend hands over the display buffer: frame generation gets that HUD-less image, so
 * it can keep the HUD undistorted. */
uint32_t rsx_dlss_exec_composite_draw(void);
void  rsx_dlss_capture_color(struct ID3D12GraphicsCommandList* cl, struct ID3D12Resource* display, uint32_t* state);

/* End of a presented frame on the render thread: back buffer in RENDER_TARGET state (restored on return);
 * zeta = the scene depth surface (R24G8_TYPELESS) in zeta_state (restored on return), or NULL. */
void  rsx_dlss_frame_end(struct ID3D12GraphicsCommandList* cl, struct ID3D12Resource* backbuffer,
                         uint32_t w, uint32_t h, struct ID3D12Resource* zeta, uint32_t zeta_state);

#ifdef __cplusplus
}
#endif
#endif
