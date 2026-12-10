/* ppu2.h -- what translated PPU code and the runtime share.
 *
 * The guest context is the old port's ppu_context, field for field (ps3recomp/runtime/ppu/
 * ppu_context.h and the generated ppu_recomp.h). Translated functions have the old signature,
 * void f(ppu_context*), so old and new functions can call each other and the old runtime
 * (HLE calls, syscalls, the indirect-call table) works on new code unchanged.
 *
 * The translator addresses the context by byte offset (ppu_xlate.py, OFF_*); the static asserts
 * below keep the two in step.
 */
#ifndef PPU2_H
#define PPU2_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef union {
    uint8_t  b[16];
    uint16_t h[8];
    uint32_t w[4];
    uint64_t d[2];
    float    f[4];
} ppu2_vr;

typedef struct ppu2_context {
    uint64_t gpr[32];
    double   fpr[32];
#ifdef _MSC_VER
    __declspec(align(16)) ppu2_vr vr[32];   /* raw big-endian guest bytes */
#else
    ppu2_vr  vr[32] __attribute__((aligned(16)));
#endif
    uint32_t cr;            /* CR0 in bits 31:28 ... CR7 in bits 3:0 */
    uint64_t lr;
    uint64_t ctr;
    uint32_t xer;           /* SO bit 31, OV bit 30, CA bit 29 */
    uint32_t fpscr;
    uint32_t vscr;
    uint64_t cia;
    uint64_t thread_id;
    uint64_t reserve_addr;
    uint64_t reserve_value;
    int      reserve_valid;
} ppu2_context;

#define PPU2_OFF_GPR 0
#define PPU2_OFF_FPR 256
#define PPU2_OFF_VR  512
#define PPU2_OFF_CR  1024
#define PPU2_OFF_LR  1032
#define PPU2_OFF_CTR 1040
#define PPU2_OFF_XER 1048

#ifdef __cplusplus
#define PPU2_ASSERT(c) static_assert(c, #c)
#else
#define PPU2_ASSERT(c) _Static_assert(c, #c)
#endif
PPU2_ASSERT(offsetof(ppu2_context, gpr) == PPU2_OFF_GPR);
PPU2_ASSERT(offsetof(ppu2_context, fpr) == PPU2_OFF_FPR);
PPU2_ASSERT(offsetof(ppu2_context, vr) == PPU2_OFF_VR);
PPU2_ASSERT(offsetof(ppu2_context, cr) == PPU2_OFF_CR);
PPU2_ASSERT(offsetof(ppu2_context, lr) == PPU2_OFF_LR);
PPU2_ASSERT(offsetof(ppu2_context, ctr) == PPU2_OFF_CTR);
PPU2_ASSERT(offsetof(ppu2_context, xer) == PPU2_OFF_XER);

/* One translated function, and the table every translated object exports
 * (<name>_functions, ended by a zero address). */
typedef void (*ppu2_fn)(ppu2_context*);
typedef struct { uint32_t addr; ppu2_fn fn; } ppu2_func_entry;

#ifdef __cplusplus
}
#endif
#endif
