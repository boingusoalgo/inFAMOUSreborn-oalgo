/* v258 ultrawide (hor+) camera for inFamous (BLES00000 EBOOT).
 *
 * The game's camera class (ctor in func_0033447C, vtable 0x00730188) keeps its lens at:
 *   +0x288 near, +0x28C far, +0x294 / +0x298 vertical FOV (rad), +0x29C aspect, +0x2A0 tan(fovx/2), +0x2A4 tan(fovy/2)
 * and rebuilds its projection (+0xF0) in the virtual method at vtable +0x58 = func_00335388, which reads only the two
 * tangents and near/far. The ctor sets aspect = g_width / g_height (ints 0x00786C40 / 0x00786C3C = 1280 / 720, also
 * used by 11 other modules for viewports, so they stay); the FOV setter func_00332740 sets tanx = tany * aspect and
 * calls the rebuild. Frustum code (func_003351F8 area) reads aspect and tany too.
 *
 * On an output wider than 16:9 (g_rsx_uw_k > 1) the rebuild is hooked: a camera whose aspect is the game's 16:9 gets
 * aspect *= k and tanx = tany * aspect before the projection is built -- same vertical FOV, wider horizontal (hor+),
 * and culling follows because the fields themselves change (the setter keeps them consistent afterwards). Cameras
 * with other aspects (square render-to-texture views) are left alone. Only virtual calls reach the hook, and this
 * method is only ever called virtually (no direct bl in the EBOOT). UW_CAM=0 turns it off. Logs [UWCAM]. */
#pragma once
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" float g_rsx_uw_k;   /* cellVideoOut.c */
extern "C" void ppu_register_function(uint64_t addr, void (*fn)(ppu_context*));

namespace uwcam {
constexpr uint32_t kFnBuild = 0x00335388u, kVtable = 0x00730188u, kVtBuild = 0x58u, kOpdBuild = 0x0077B0B8u;
constexpr uint32_t kSigBuild0 = 0x3800FF80u /* li r0,-0x80 */, kSigBuild1 = 0x119F038Cu /* vspltisw v12,-1 */;
constexpr uint32_t kAspect = 0x29Cu, kTanX = 0x2A0u, kTanY = 0x2A4u;
inline float rdf(uint32_t a) { uint32_t u = vm_read32(a); float f; std::memcpy(&f, &u, 4); return f; }
inline void  wrf(uint32_t a, float f) { uint32_t u; std::memcpy(&u, &f, 4); vm_write32(a, u); }
inline void build_hook(ppu_context* ctx)
{
    const float k = g_rsx_uw_k;
    if (k > 1.001f) {
        const uint32_t cam = (uint32_t)ctx->gpr[3];
        const float asp = rdf(cam + kAspect), ty = rdf(cam + kTanY);
        if (std::fabs(asp - 16.0f / 9.0f) < 2e-3f && ty > 0.0f && ty < 100.0f) {
            const float na = asp * k;
            wrf(cam + kAspect, na);
            wrf(cam + kTanX, ty * na);
            static int n = 0;
            if (n < 16) { n++; std::fprintf(stderr, "[UWCAM] camera 0x%08X: aspect %.4f -> %.4f, tan(fovx/2) -> %.4f (fovy %.3f rad)\n",
                                            cam, asp, na, ty * na, 2.0 * std::atan((double)ty)); }
        }
    }
    func_00335388(ctx);
}
inline void install()
{
    const char* e = std::getenv("UW_CAM");
    if (e && *e == '0') { std::fprintf(stderr, "[UWCAM] off (UW_CAM=0)\n"); return; }
    if (vm_read32(kFnBuild) != kSigBuild0 || vm_read32(kFnBuild + 4) != kSigBuild1 ||
        vm_read32(kVtable + kVtBuild) != kOpdBuild || vm_read32(kOpdBuild) != kFnBuild) {
        std::fprintf(stderr, "[UWCAM] NOT installed: EBOOT differs (0x%08X 0x%08X vt 0x%08X)\n",
                     vm_read32(kFnBuild), vm_read32(kFnBuild + 4), vm_read32(kVtable + kVtBuild));
        return;
    }
    ppu_register_function(kFnBuild, build_hook);
    std::fprintf(stderr, "[UWCAM] v258 hor+ camera hook installed (aspect scale applied when the output is wider than 16:9)\n");
}
} // namespace uwcam
