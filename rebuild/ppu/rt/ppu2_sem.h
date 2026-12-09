/* ppu2_sem.h -- PPU instruction semantics, written once in C.
 *
 * Every instruction the translator supports is one function p2_<mnemonic> working on pointers
 * to registers. The file is compiled to LLVM bitcode (ppu2_sem_bc.c) and linked into the
 * translator's output, where every call is inlined and the registers, which the translator
 * keeps in function-local slots, become SSA values in host registers.
 *
 * The reference is the old port's generated C, bug for bug: the integer and scalar float
 * functions below are the old lifter's C statements with `ctx->gpr[n]` replaced by a pointer
 * (so even the cases where an instruction names the same register twice behave the same).
 * Two groups are written differently, for speed, with the same results:
 *
 *  - Scalar float. The old code tests every operand for NaN before each operation. Here the
 *    operation runs first and only a NaN result takes the (cold) path that works out which NaN
 *    the old code would have produced. A result that is not a NaN cannot have had a NaN operand.
 *
 *  - Vectors. The old code keeps a vector register as 16 guest (big-endian) bytes and works on
 *    it bytewise. Here a vector register holds those 16 bytes in reverse order, so that
 *        guest word i     = host uint32 lane 3-i
 *        guest halfword i = host uint16 lane 7-i
 *        guest byte i     = host byte 15-i
 *    every lane is a host-order value and float and integer lane operations are single SSE
 *    instructions. Loads and stores reverse the 16 bytes (one pshufb); so does every move of a
 *    vector register between its local slot and the guest context, which the translator emits.
 *
 * Memory access follows the old port's inline accessors (generated ppu_recomp.h) or, with
 * P2_LEAN defined, its lean accessors (runtime/ppu/ppu_memory_v243.h): same fast-path tests,
 * same slow-path functions.
 *
 * Build: clang 18, -O2 -ffp-contract=off (a*b+c must not be fused: the old vector code is not).
 */
#ifndef PPU2_SEM_H
#define PPU2_SEM_H

#include <math.h>
#include <stdint.h>
#include <string.h>
#include <immintrin.h>
#include "ppu2.h"

#ifndef P2
#  define P2 static inline __attribute__((always_inline))
#endif
#define P2_COLD __attribute__((noinline, cold))

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef __m128i  p2v;                      /* a vector register, bytes reversed (see above) */

/* ------------------------------------------------------------------------------------------
 * the old runtime
 * ---------------------------------------------------------------------------------------- */
#ifdef __cplusplus
extern "C" {
#endif
extern uint64_t g_ppu_ld_lim, g_ppu_st_lim2, g_ppu_vst_lim2, g_ppu_ld32_lim, g_ppu_st32_lim2;
extern unsigned char s_coh_bitmap[];
extern unsigned char g_v243a_stflag[];
uint8_t  vm_read8 (uint64_t addr);
uint16_t vm_read16(uint64_t addr);
uint32_t vm_read32(uint64_t addr);
uint64_t vm_read64(uint64_t addr);
void     vm_write8 (uint64_t addr, uint8_t  val);
void     vm_write16(uint64_t addr, uint16_t val);
void     vm_write32(uint64_t addr, uint32_t val);
void     vm_write64(uint64_t addr, uint64_t val);
void     ppu_stvx16(uint32_t ea, const void* src);
int      ppu_stwcx32(uint64_t addr, uint32_t expected, uint32_t val);
int      ppu_stdcx64(uint64_t addr, uint64_t expected, uint64_t val);
void     ppu_dcbz128(uint32_t ea);
uint64_t ppu_timebase_now(void);
#if defined(__clang__) && defined(__x86_64__) && !defined(P2_NO_PRESERVE_MOST)
__attribute__((preserve_most)) uint8_t  ppu_slow_r8 (uint64_t a);
__attribute__((preserve_most)) uint16_t ppu_slow_r16(uint64_t a);
__attribute__((preserve_most)) uint32_t ppu_slow_r32(uint64_t a);
__attribute__((preserve_most)) uint64_t ppu_slow_r64(uint64_t a);
__attribute__((preserve_most)) void ppu_slow_w8 (uint64_t a, uint8_t v);
__attribute__((preserve_most)) void ppu_slow_w16(uint64_t a, uint16_t v);
__attribute__((preserve_most)) void ppu_slow_w32(uint64_t a, uint32_t v);
__attribute__((preserve_most)) void ppu_slow_w64(uint64_t a, uint64_t v);
__attribute__((preserve_most)) void ppu_slow_stvx16(uint32_t ea, const void* src);
#  define P2_SLOW_R(n, a)     ppu_slow_r##n(a)
#  define P2_SLOW_W(n, a, v)  ppu_slow_w##n((a), (v))
#  define P2_SLOW_STVX(ea, s) ppu_slow_stvx16((ea), (s))
#else
#  define P2_SLOW_R(n, a)     vm_read##n(a)
#  define P2_SLOW_W(n, a, v)  vm_write##n((a), (v))
#  define P2_SLOW_STVX(ea, s) ppu_stvx16((ea), (s))
#endif
#ifdef __cplusplus
}
#endif

#define P2_INJECT_BASE 0x20000000u         /* PPU_INJECT_BASE_C */
#define P2_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define P2_LIKELY(x)   __builtin_expect(!!(x), 1)

/* ------------------------------------------------------------------------------------------
 * guest memory
 * ---------------------------------------------------------------------------------------- */
#ifndef P2_LEAN
P2 int p2__coh_ok(u32 a) { u32 line = a >> 7; return !((s_coh_bitmap[line >> 3] >> (line & 7)) & 1u); }
P2 int p2__st_ok(u32 a, u32 n) {
    if (P2_UNLIKELY((u64)(u32)(a - 0x1000u) + n > g_ppu_st_lim2)) return 0;
    return p2__coh_ok(a);
}
P2 u8 p2_ld8(u8* b, u64 a) {
    u32 x = (u32)a;
    if (P2_LIKELY((u64)x + 1 <= g_ppu_ld_lim)) return b[x];
    return P2_SLOW_R(8, a);
}
P2 u16 p2_ld16(u8* b, u64 a) {
    u32 x = (u32)a;
    if (P2_LIKELY((u64)x + 2 <= g_ppu_ld_lim)) { u16 v; memcpy(&v, b + x, 2); return __builtin_bswap16(v); }
    return P2_SLOW_R(16, a);
}
P2 u32 p2_ld32(u8* b, u64 a) {
    u32 x = (u32)a;
    if ((u64)x + 4u <= g_ppu_ld32_lim && x != P2_INJECT_BASE + 0x2008u) {
        u32 v; memcpy(&v, b + x, 4); return __builtin_bswap32(v); }
    return P2_SLOW_R(32, a);
}
P2 u64 p2_ld64(u8* b, u64 a) {
    u32 x = (u32)a;
    if (P2_LIKELY((u64)x + 8 <= g_ppu_ld_lim)) { u64 v; memcpy(&v, b + x, 8); return __builtin_bswap64(v); }
    return P2_SLOW_R(64, a);
}
P2 void p2_st8(u8* b, u64 a, u8 v) {
    u32 x = (u32)a;
    if (p2__st_ok(x, 1)) { b[x] = v; return; }
    P2_SLOW_W(8, a, v);
}
P2 void p2_st16(u8* b, u64 a, u16 v) {
    u32 x = (u32)a;
    if (p2__st_ok(x, 2)) { u16 w = __builtin_bswap16(v); memcpy(b + x, &w, 2); return; }
    P2_SLOW_W(16, a, v);
}
P2 void p2_st32(u8* b, u64 a, u32 v) {
    u32 x = (u32)a;
    if ((u64)(u32)(x - 0x1000u) + 4u <= g_ppu_st32_lim2 && p2__coh_ok(x) && x != P2_INJECT_BASE + 0x2000u) {
        u32 w = __builtin_bswap32(v); memcpy(b + x, &w, 4); return; }
    P2_SLOW_W(32, a, v);
}
P2 void p2_st64(u8* b, u64 a, u64 v) {
    u32 x = (u32)a;
    if (p2__st_ok(x, 8)) { u64 w = __builtin_bswap64(v); memcpy(b + x, &w, 8); return; }
    P2_SLOW_W(64, a, v);
}
P2 void p2_st128(u8* b, u32 ea, const void* src) {
    u32 x = ea & ~0xFu;
    if (P2_LIKELY((u64)(u32)(x - 0x1000u) + 16u <= g_ppu_vst_lim2)) {
        u32 line = x >> 7;
        if (!((s_coh_bitmap[line >> 3] >> (line & 7)) & 1u)) { memcpy(b + x, src, 16); return; }
    }
    P2_SLOW_STVX(ea, src);
}
#else  /* lean accessors */
P2 u8  p2_ld8 (u8* b, u64 a) { return b[(u32)a]; }
P2 u16 p2_ld16(u8* b, u64 a) { u16 v; memcpy(&v, b + (u32)a, 2); return __builtin_bswap16(v); }
P2 u32 p2_ld32(u8* b, u64 a) {
    u32 x = (u32)a;
    if (P2_LIKELY(x <= 0xDFFFFFFCu && x != P2_INJECT_BASE + 0x2008u)) {
        u32 v; memcpy(&v, b + x, 4); return __builtin_bswap32(v); }
    return P2_SLOW_R(32, a);
}
P2 u64 p2_ld64(u8* b, u64 a) { u64 v; memcpy(&v, b + (u32)a, 8); return __builtin_bswap64(v); }
P2 void p2_st8(u8* b, u64 a, u8 v) {
    u32 x = (u32)a;
    if (P2_LIKELY(!(g_v243a_stflag[x >> 7] & 3u))) { b[x] = v; return; }
    P2_SLOW_W(8, a, v);
}
P2 void p2_st16(u8* b, u64 a, u16 v) {
    u32 x = (u32)a;
    if (P2_LIKELY(!(g_v243a_stflag[x >> 7] & 3u))) { u16 w = __builtin_bswap16(v); memcpy(b + x, &w, 2); return; }
    P2_SLOW_W(16, a, v);
}
P2 void p2_st32(u8* b, u64 a, u32 v) {
    u32 x = (u32)a;
    if (P2_LIKELY(!(g_v243a_stflag[x >> 7] & 7u))) { u32 w = __builtin_bswap32(v); memcpy(b + x, &w, 4); return; }
    P2_SLOW_W(32, a, v);
}
P2 void p2_st64(u8* b, u64 a, u64 v) {
    u32 x = (u32)a;
    if (P2_LIKELY(!(g_v243a_stflag[x >> 7] & 3u))) { u64 w = __builtin_bswap64(v); memcpy(b + x, &w, 8); return; }
    P2_SLOW_W(64, a, v);
}
P2 void p2_st128(u8* b, u32 ea, const void* src) {
    u32 x = ea & ~0xFu;
    if (P2_LIKELY(!(g_v243a_stflag[x >> 7] & 3u))) { memcpy(b + x, src, 16); return; }
    P2_SLOW_STVX(ea, src);
}
#endif

/* ------------------------------------------------------------------------------------------
 * integer
 * ---------------------------------------------------------------------------------------- */
/* Rc=1: CR0 from the 64-bit result, plus XER[SO] */
P2 void p2_rc0(u8* cr0, const u64* r, const u32* xer) {
    int64_t v = (int64_t)*r;
    u32 c = (v < 0) ? 8u : (v > 0) ? 4u : 2u;
    c |= (u32)((*xer >> 31) & 1u);
    *cr0 = (u8)c;
}
P2 void p2_add(u64* d, const u64* a, const u64* b) { *d = *a + *b; }
P2 void p2_addi(u64* d, const u64* a, int64_t imm) { *d = *a + imm; }
P2 void p2_li(u64* d, int64_t imm) { *d = (u64)imm; }
P2 void p2_addic(u64* d, const u64* a, int64_t imm, u32* xer) {
    u64 _a = *a; u64 _r = _a + (u64)imm; *d = _r;
    *xer = (*xer & ~(1u << 29)) | ((_r < _a) ? (1u << 29) : 0u);
}
P2 void p2_subfic(u64* d, const u64* a, int64_t imm, u32* xer) {
    u64 _a = *a; u64 _b = (u64)imm; *d = _b - _a;
    *xer = (*xer & ~(1u << 29)) | ((_b >= _a) ? (1u << 29) : 0u);
}
P2 void p2_addze(u64* d, const u64* a, u32* xer) {
    u64 ca = (*xer >> 29) & 1; u64 result = *a + ca;
    *xer = (*xer & ~(1u << 29)) | ((result < *a) ? (1u << 29) : 0);
    *d = result;
}
P2 void p2_subfe(u64* d, const u64* ra, const u64* rb, u32* xer) {
    u64 ca = (*xer >> 29) & 1; u64 a = ~*ra, b = *rb; u64 s1 = a + b; u64 co = (s1 < a);
    u64 result = s1 + ca; co |= (result < s1);
    *xer = (*xer & ~(1u << 29)) | ((u32)co << 29); *d = result;
}
P2 void p2_subf(u64* d, const u64* a, const u64* b) { *d = *b - *a; }
P2 void p2_neg(u64* d, const u64* a) { *d = (u64)0 - *a; }
P2 void p2_and(u64* d, const u64* s, const u64* b)  { *d = *s & *b; }
P2 void p2_andc(u64* d, const u64* s, const u64* b) { *d = *s & ~*b; }
P2 void p2_or(u64* d, const u64* s, const u64* b)   { *d = *s | *b; }
P2 void p2_orc(u64* d, const u64* s, const u64* b)  { *d = *s | ~*b; }
P2 void p2_xor(u64* d, const u64* s, const u64* b)  { *d = *s ^ *b; }
P2 void p2_nand(u64* d, const u64* s, const u64* b) { *d = ~(*s & *b); }
P2 void p2_nor(u64* d, const u64* s, const u64* b)  { *d = ~(*s | *b); }
P2 void p2_ori(u64* d, const u64* s, u64 imm)  { *d = *s | imm; }
P2 void p2_xori(u64* d, const u64* s, u64 imm) { *d = *s ^ imm; }
P2 void p2_extsb(u64* d, const u64* s) { *d = (u64)(int64_t)(int8_t)*s; }
P2 void p2_extsh(u64* d, const u64* s) { *d = (u64)(int64_t)(int16_t)*s; }
P2 void p2_extsw(u64* d, const u64* s) { *d = (u64)(int64_t)(int32_t)*s; }
P2 void p2_cntlzw(u64* d, const u64* s) { *d = (u32)*s ? __builtin_clz((u32)*s) : 32; }
P2 void p2_cntlzd(u64* d, const u64* s) { *d = *s ? __builtin_clzll(*s) : 64; }

P2 void p2_mulli(u64* d, const u64* a, int64_t imm) { *d = (u64)((int64_t)*a * imm); }
P2 void p2_mullw(u64* d, const u64* a, const u64* b) { *d = (u64)((int64_t)(int32_t)*a * (int64_t)(int32_t)*b); }
P2 void p2_mulld(u64* d, const u64* a, const u64* b) { *d = (u64)((int64_t)*a * (int64_t)*b); }
P2 void p2_mulhw(u64* d, const u64* a, const u64* b) {
    *d = (u64)(int64_t)(int32_t)((int32_t)((int64_t)(int32_t)*a * (int64_t)(int32_t)*b >> 32));
}
P2 void p2_mulhwu(u64* d, const u64* a, const u64* b) {
    *d = (u64)(int64_t)(int32_t)((int32_t)((u64)(u32)*a * (u64)(u32)*b >> 32));
}
P2 void p2_mulhd(u64* d, const u64* a, const u64* b) {
    *d = (u64)(int64_t)((__int128)(int64_t)*a * (__int128)(int64_t)*b >> 64);
}
P2 void p2_mulhdu(u64* d, const u64* a, const u64* b) {
    *d = (u64)((unsigned __int128)*a * (unsigned __int128)*b >> 64);
}
P2 void p2_divw(u64* d, const u64* a, const u64* b) {
    int32_t _a = (int32_t)*a, _b = (int32_t)*b;
    *d = (u64)(int64_t)(int32_t)((_b == 0 || (_a == (int32_t)0x80000000 && _b == -1)) ? 0 : _a / _b);
}
P2 void p2_divwu(u64* d, const u64* a, const u64* b) {
    u32 _b = (u32)*b;
    *d = (u64)(int64_t)(int32_t)(_b == 0 ? 0 : (u32)*a / _b);
}
P2 void p2_divd(u64* d, const u64* a, const u64* b) {
    int64_t _a = (int64_t)*a, _b = (int64_t)*b;
    *d = (_b == 0 || (_a == (int64_t)0x8000000000000000LL && _b == -1)) ? 0 : (u64)(_a / _b);
}
P2 void p2_divdu(u64* d, const u64* a, const u64* b) { *d = (*b != 0) ? *a / *b : 0; }

P2 u32 p2__rlwinm(u32 rs, int sh, int mb, int me) {
    sh &= 31;
    u32 rotated = sh ? ((rs << sh) | (rs >> (32 - sh))) : rs;
    u32 mask;
    if (mb <= me) mask = ((u32)-1 >> mb) & ((u32)-1 << (31 - me));
    else          mask = ((u32)-1 >> mb) | ((u32)-1 << (31 - me));
    return rotated & mask;
}
P2 u32 p2__rlwimi(u32 ra, u32 rs, int sh, int mb, int me) {
    sh &= 31;
    u32 rotated = sh ? ((rs << sh) | (rs >> (32 - sh))) : rs;
    u32 mask;
    if (mb <= me) mask = ((u32)-1 >> mb) & ((u32)-1 << (31 - me));
    else          mask = ((u32)-1 >> mb) | ((u32)-1 << (31 - me));
    return (rotated & mask) | (ra & ~mask);
}
P2 u64 p2__rotl64(u64 v, int n) { n &= 63; return n ? ((v << n) | (v >> (64 - n))) : v; }
P2 u64 p2__mask64(int mb, int me) {
    u64 mask;
    if (mb <= me) {
        mask = (mb == 0) ? ~0ULL : (~0ULL >> mb);
        mask &= (me == 63) ? ~0ULL : (~0ULL << (63 - me));
    } else {
        mask = (~0ULL >> mb) | (~0ULL << (63 - me));
    }
    return mask;
}
P2 void p2_rlwinm(u64* d, const u64* s, int64_t sh, int64_t mb, int64_t me) {
    *d = (u64)p2__rlwinm((u32)*s, (int)sh, (int)mb, (int)me);
}
P2 void p2_rlwnm(u64* d, const u64* s, const u64* b, int64_t mb, int64_t me) {
    *d = p2__rlwinm((u32)*s, (int)(*b & 31), (int)mb, (int)me);
}
P2 void p2_rlwimi(u64* d, const u64* s, int64_t sh, int64_t mb, int64_t me) {
    *d = (*d & 0xFFFFFFFF00000000ull) | (u64)p2__rlwimi((u32)*d, (u32)*s, (int)sh, (int)mb, (int)me);
}
P2 void p2_rldicl(u64* d, const u64* s, int64_t sh, int64_t mb) { *d = p2__rotl64(*s, (int)sh) & p2__mask64((int)mb, 63); }
P2 void p2_rldicr(u64* d, const u64* s, int64_t sh, int64_t me) { *d = p2__rotl64(*s, (int)sh) & p2__mask64(0, (int)me); }
P2 void p2_rldic(u64* d, const u64* s, int64_t sh, int64_t mb) {
    *d = p2__rotl64(*s, (int)sh) & p2__mask64((int)mb, 63 - (int)sh);
}
P2 void p2_rldimi(u64* d, const u64* s, int64_t sh, int64_t mb) {
    u64 mask = p2__mask64((int)mb, 63 - (int)sh);
    *d = (p2__rotl64(*s, (int)sh) & mask) | (*d & ~mask);
}
P2 void p2_sld(u64* d, const u64* s, const u64* b) { *d = (*b & 64) ? 0 : (*s << (*b & 63)); }
P2 void p2_srd(u64* d, const u64* s, const u64* b) { *d = (*b & 64) ? 0 : (*s >> (*b & 63)); }
P2 void p2_slw(u64* d, const u64* s, const u64* b) { *d = (u64)((*b & 0x20) ? 0u : ((u32)*s << (*b & 0x1F))); }
P2 void p2_srw(u64* d, const u64* s, const u64* b) { *d = (u64)((*b & 0x20) ? 0u : ((u32)*s >> (*b & 0x1F))); }
P2 int64_t p2__sraw(u32* xer, int32_t rs, int n) {
    int sh = n & 0x3F;
    u32 so = (sh == 0) ? 0u : ((sh >= 32) ? (u32)rs : ((u32)rs & (((u32)1u << sh) - 1u)));
    u32 ca = (rs < 0 && so != 0u) ? 1u : 0u;
    *xer = (*xer & ~(1u << 29)) | (ca << 29);
    return (int64_t)((sh >= 32) ? (rs >> 31) : (rs >> sh));
}
P2 int64_t p2__srad(u32* xer, int64_t rs, int n) {
    int sh = n & 0x7F;
    u64 so = (sh == 0) ? 0ull : ((sh >= 64) ? (u64)rs : ((u64)rs & (((u64)1ull << sh) - 1ull)));
    u32 ca = (rs < 0 && so != 0ull) ? 1u : 0u;
    *xer = (*xer & ~(1u << 29)) | (ca << 29);
    return (sh >= 64) ? (rs >> 63) : (rs >> sh);
}
P2 void p2_sraw(u64* d, const u64* s, const u64* b, u32* xer) { *d = (u64)p2__sraw(xer, (int32_t)*s, (int)(*b & 0x3F)); }
P2 void p2_srawi(u64* d, const u64* s, int64_t sh, u32* xer) { *d = (u64)p2__sraw(xer, (int32_t)*s, (int)sh); }
P2 void p2_srad(u64* d, const u64* s, const u64* b, u32* xer) { *d = (u64)p2__srad(xer, (int64_t)*s, (int)(*b & 0x7F)); }
P2 void p2_sradi(u64* d, const u64* s, int64_t sh, u32* xer) { *d = (u64)p2__srad(xer, (int64_t)*s, (int)sh); }

/* compares: the field gets LT/GT/EQ only, never SO (as the old port) */
#define P2_CMP(a, b) (u8)(((a) < (b)) ? 8 : ((a) > (b)) ? 4 : 2)
P2 void p2_cmpw(u8* cr, const u64* ra, const u64* rb)  { int64_t a = (int32_t)*ra, b = (int32_t)*rb; *cr = P2_CMP(a, b); }
P2 void p2_cmpd(u8* cr, const u64* ra, const u64* rb)  { int64_t a = (int64_t)*ra, b = (int64_t)*rb; *cr = P2_CMP(a, b); }
P2 void p2_cmplw(u8* cr, const u64* ra, const u64* rb) { u64 a = (u32)*ra, b = (u32)*rb; *cr = P2_CMP(a, b); }
P2 void p2_cmpld(u8* cr, const u64* ra, const u64* rb) { u64 a = *ra, b = *rb; *cr = P2_CMP(a, b); }
P2 void p2_cmpwi(u8* cr, const u64* ra, int64_t b)  { int64_t a = (int32_t)*ra; *cr = P2_CMP(a, b); }
P2 void p2_cmpdi(u8* cr, const u64* ra, int64_t b)  { int64_t a = (int64_t)*ra; *cr = P2_CMP(a, b); }
P2 void p2_cmplwi(u8* cr, const u64* ra, u64 b) { u64 a = (u32)*ra; *cr = P2_CMP(a, b); }
P2 void p2_cmpldi(u8* cr, const u64* ra, u64 b) { u64 a = *ra; *cr = P2_CMP(a, b); }

/* condition register. A field is a byte holding LT=8 GT=4 EQ=2 SO=1. */
P2 void p2_cror(u8* ft, const u8* fa, const u8* fb, int64_t mt, int64_t ma, int64_t mb) {
    u8 a = (*fa & ma) != 0, b = (*fb & mb) != 0;
    *ft = (u8)((*ft & ~mt) | ((a | b) ? mt : 0));
}
P2 void p2_mcrf(u8* fd, const u8* fs) { *fd = *fs; }
P2 void p2_mfcr(u64* d, const u8* c0, const u8* c1, const u8* c2, const u8* c3,
                const u8* c4, const u8* c5, const u8* c6, const u8* c7) {
    *d = ((u32)*c0 << 28) | ((u32)*c1 << 24) | ((u32)*c2 << 20) | ((u32)*c3 << 16) |
         ((u32)*c4 << 12) | ((u32)*c5 << 8) | ((u32)*c6 << 4) | (u32)*c7;
}
P2 void p2_mtcrf1(u8* f, const u64* s, int64_t shift) { *f = (u8)(((u32)*s >> shift) & 0xF); }

P2 void p2_mflr(u64* d, const u64* lr)   { *d = *lr; }
P2 void p2_mtlr(u64* lr, const u64* s)   { *lr = *s; }
P2 void p2_mfctr(u64* d, const u64* ctr) { *d = *ctr; }
P2 void p2_mtctr(u64* ctr, const u64* s) { *ctr = (u32)*s; }      /* the old port keeps CTR to 32 bits */
P2 void p2_mftb(u64* d) { *d = ppu_timebase_now(); }

/* ------------------------------------------------------------------------------------------
 * loads and stores.  ra is a pointer to a zero when the instruction's RA field is 0.
 * ---------------------------------------------------------------------------------------- */
#define P2_LOAD(name, n, conv) \
    P2 void p2_##name(u8* vmb, u64* d, const u64* a, int64_t imm) { *d = conv p2_ld##n(vmb, *a + imm); } \
    P2 void p2_##name##u(u8* vmb, u64* d, u64* a, int64_t imm) { *d = conv p2_ld##n(vmb, *a + imm); *a += imm; } \
    P2 void p2_##name##x(u8* vmb, u64* d, const u64* a, const u64* b) { *d = conv p2_ld##n(vmb, *a + *b); }
P2_LOAD(lbz, 8, (u64))
P2_LOAD(lhz, 16, (u64))
P2_LOAD(lwz, 32, (u64))
P2 void p2_ld(u8* vmb, u64* d, const u64* a, int64_t imm) { *d = p2_ld64(vmb, *a + imm); }
P2 void p2_ldu(u8* vmb, u64* d, u64* a, int64_t imm) { *d = p2_ld64(vmb, *a + imm); *a += imm; }
P2 void p2_ldx(u8* vmb, u64* d, const u64* a, const u64* b) { *d = p2_ld64(vmb, *a + *b); }
/* lwbrx: the old port reads the 4 guest bytes as a host word, with no access check */
P2 void p2_lwbrx(u8* vmb, u64* d, const u64* a, const u64* b) {
    u64 ea = *a + *b; u32 raw; memcpy(&raw, vmb + (u32)ea, 4); *d = raw;
}
#define P2_STORE(name, n) \
    P2 void p2_##name(u8* vmb, const u64* s, const u64* a, int64_t imm) { p2_st##n(vmb, *a + imm, (u##n)*s); } \
    P2 void p2_##name##u(u8* vmb, const u64* s, u64* a, int64_t imm) { p2_st##n(vmb, *a + imm, (u##n)*s); *a += imm; } \
    P2 void p2_##name##x(u8* vmb, const u64* s, const u64* a, const u64* b) { p2_st##n(vmb, *a + *b, (u##n)*s); }
P2_STORE(stb, 8)
P2_STORE(sth, 16)
P2_STORE(stw, 32)
P2 void p2_std(u8* vmb, const u64* s, const u64* a, int64_t imm) { p2_st64(vmb, *a + imm, *s); }
P2 void p2_stdu(u8* vmb, const u64* s, u64* a, int64_t imm) { p2_st64(vmb, *a + imm, *s); *a += imm; }
P2 void p2_stdx(u8* vmb, const u64* s, const u64* a, const u64* b) { p2_st64(vmb, *a + *b, *s); }
P2 void p2_stdux(u8* vmb, const u64* s, u64* a, const u64* b) { u64 ea = *a + *b; p2_st64(vmb, ea, *s); *a = ea; }

P2 void p2_lwarx(u8* vmb, ppu2_context* ctx, u64* d, const u64* a, const u64* b) {
    u64 ea = *a + *b; *d = p2_ld32(vmb, ea); ctx->reserve_addr = (u32)ea; ctx->reserve_value = *d;
}
P2 void p2_ldarx(u8* vmb, ppu2_context* ctx, u64* d, const u64* a, const u64* b) {
    u64 ea = *a + *b; *d = p2_ld64(vmb, ea); ctx->reserve_addr = (u32)ea; ctx->reserve_value = *d;
}
P2 void p2_stwcx(ppu2_context* ctx, u8* cr0, const u64* s, const u64* a, const u64* b) {
    u64 ea = *a + *b;
    int sc = (ctx->reserve_addr == (u32)ea) && ppu_stwcx32(ea, (u32)ctx->reserve_value, (u32)*s);
    *cr0 = sc ? 2 : 0; ctx->reserve_addr = 0;
}
P2 void p2_stdcx(ppu2_context* ctx, u8* cr0, const u64* s, const u64* a, const u64* b) {
    u64 ea = *a + *b;
    int sc = (ctx->reserve_addr == (u32)ea) && ppu_stdcx64(ea, ctx->reserve_value, *s);
    *cr0 = sc ? 2 : 0; ctx->reserve_addr = 0;
}
P2 void p2_dcbz(const u64* a, const u64* b) { u64 ea = (*a + *b) & ~0x7FULL; ppu_dcbz128((u32)ea); }

/* ------------------------------------------------------------------------------------------
 * scalar float
 * ---------------------------------------------------------------------------------------- */
P2 u64 p2__bits(double x) { u64 b; memcpy(&b, &x, 8); return b; }
P2 double p2__dbl(u64 b) { double x; memcpy(&x, &b, 8); return x; }
P2 double p2__quiet(double x) { return p2__dbl(p2__bits(x) | 0x0008000000000000ULL); }
/* which NaN the old code returns: the first NaN operand, quieted, else the default one */
static P2_COLD double p2__nan2(double a, double b) {
    if (a != a) return p2__quiet(a);
    if (b != b) return p2__quiet(b);
    return p2__dbl(0x7FF8000000000000ULL);
}
static P2_COLD double p2__nan3(double a, double b, double c) {
    if (a != a) return p2__quiet(a);
    if (b != b) return p2__quiet(b);
    if (c != c) return p2__quiet(c);
    return p2__dbl(0x7FF8000000000000ULL);
}
#define P2_FBIN(name, op) \
    P2 void p2_##name(double* d, const double* a, const double* b) { \
        double x = *a, y = *b, r = x op y; \
        if (P2_UNLIKELY(r != r)) r = p2__nan2(x, y); \
        *d = r; } \
    P2 void p2_##name##s(double* d, const double* a, const double* b) { \
        double x = *a, y = *b, r = x op y; \
        if (P2_UNLIKELY(r != r)) r = p2__nan2(x, y); else r = (double)(float)r; \
        *d = r; }
P2_FBIN(fadd, +)
P2_FBIN(fsub, -)
P2_FBIN(fmul, *)
P2_FBIN(fdiv, /)
/* fmadd family: d = a*c +- b through a real fma; NaN priority a, b, c */
P2 double p2__fma(double a, double c, double b, int neg_b, int neg_res) {
    double r = fma(a, c, neg_b ? -b : b);
    if (P2_UNLIKELY(r != r)) return p2__nan3(a, b, c);
    return neg_res ? -r : r;
}
P2 double p2__single(double r) { return (r != r) ? r : (double)(float)r; }
P2 void p2_fmadd(double* d, const double* a, const double* b, const double* c)   { *d = p2__fma(*a, *c, *b, 0, 0); }
P2 void p2_fmsub(double* d, const double* a, const double* b, const double* c)   { *d = p2__fma(*a, *c, *b, 1, 0); }
P2 void p2_fnmadd(double* d, const double* a, const double* b, const double* c)  { *d = p2__fma(*a, *c, *b, 0, 1); }
P2 void p2_fnmsub(double* d, const double* a, const double* b, const double* c)  { *d = p2__fma(*a, *c, *b, 1, 1); }
P2 void p2_fmadds(double* d, const double* a, const double* b, const double* c)  { *d = p2__single(p2__fma(*a, *c, *b, 0, 0)); }
P2 void p2_fmsubs(double* d, const double* a, const double* b, const double* c)  { *d = p2__single(p2__fma(*a, *c, *b, 1, 0)); }
P2 void p2_fnmadds(double* d, const double* a, const double* b, const double* c) { *d = p2__single(p2__fma(*a, *c, *b, 0, 1)); }
P2 void p2_fnmsubs(double* d, const double* a, const double* b, const double* c) { *d = p2__single(p2__fma(*a, *c, *b, 1, 1)); }
P2 void p2_frsp(double* d, const double* b) { double x = *b; *d = (x != x) ? p2__quiet(x) : (double)(float)x; }
P2 void p2_fmr(double* d, const double* b)   { *d = *b; }
P2 void p2_fneg(double* d, const double* b)  { *d = -*b; }
P2 void p2_fabs(double* d, const double* b)  { *d = fabs(*b); }
P2 void p2_fnabs(double* d, const double* b) { *d = -fabs(*b); }
P2 void p2_fsqrts(double* d, const double* b)  { *d = (double)(float)sqrt(*b); }
P2 void p2_frsqrte(double* d, const double* b) { *d = 1.0 / sqrt(*b); }
P2 void p2_fsel(double* d, const double* a, const double* b, const double* c) { *d = (*a >= 0.0) ? *c : *b; }
P2 void p2_fcfid(double* d, const double* b) { *d = (double)(int64_t)p2__bits(*b); }
P2 u32 p2__f2i32(double v) {
    if (v != v) return 0x80000000u;
    double r = trunc(v);
    if (r >= 2147483647.0)  return 0x7FFFFFFFu;
    if (r <= -2147483648.0) return 0x80000000u;
    return (u32)(int32_t)r;
}
P2 u64 p2__f2i64(double v) {
    if (v != v) return 0x8000000000000000ULL;
    double r = trunc(v);
    if (r >= 9223372036854775807.0)  return 0x7FFFFFFFFFFFFFFFULL;
    if (r <= -9223372036854775808.0) return 0x8000000000000000ULL;
    return (u64)(int64_t)r;
}
/* fctiwz keeps the upper half of the destination */
P2 void p2_fctiwz(double* d, const double* b) {
    u32 iv = p2__f2i32(*b);
    *d = p2__dbl((p2__bits(*d) & 0xFFFFFFFF00000000ULL) | iv);
}
P2 void p2_fctidz(double* d, const double* b) { *d = p2__dbl(p2__f2i64(*b)); }
P2 void p2_fcmpu(u8* cr, const double* ra, const double* rb) {
    double a = *ra, b = *rb;
    *cr = (u8)((a != a || b != b) ? 1 : (a < b) ? 8 : (a > b) ? 4 : 2);
}
P2 void p2_mffs(ppu2_context* ctx, double* d) { *d = p2__dbl((u64)ctx->fpscr); }

P2 double p2__lfs(u8* vmb, u64 ea) { u32 t = p2_ld32(vmb, ea); float f; memcpy(&f, &t, 4); return f; }
P2 void p2__stfs(u8* vmb, u64 ea, double v) { float f = (float)v; u32 t; memcpy(&t, &f, 4); p2_st32(vmb, ea, t); }
P2 void p2_lfs(u8* vmb, double* d, const u64* a, int64_t imm) { *d = p2__lfs(vmb, *a + imm); }
P2 void p2_lfsu(u8* vmb, double* d, u64* a, int64_t imm) { *d = p2__lfs(vmb, *a + imm); *a += imm; }
P2 void p2_lfsx(u8* vmb, double* d, const u64* a, const u64* b) { *d = p2__lfs(vmb, *a + *b); }
P2 void p2_lfd(u8* vmb, double* d, const u64* a, int64_t imm) { *d = p2__dbl(p2_ld64(vmb, *a + imm)); }
P2 void p2_stfs(u8* vmb, const double* s, const u64* a, int64_t imm) { p2__stfs(vmb, *a + imm, *s); }
P2 void p2_stfsu(u8* vmb, const double* s, u64* a, int64_t imm) { p2__stfs(vmb, *a + imm, *s); *a += imm; }
P2 void p2_stfsx(u8* vmb, const double* s, const u64* a, const u64* b) { p2__stfs(vmb, *a + *b, *s); }
P2 void p2_stfd(u8* vmb, const double* s, const u64* a, int64_t imm) { p2_st64(vmb, *a + imm, p2__bits(*s)); }
P2 void p2_stfiwx(u8* vmb, const double* s, const u64* a, const u64* b) { p2_st32(vmb, *a + *b, (u32)p2__bits(*s)); }

/* ------------------------------------------------------------------------------------------
 * vectors (registers byte-reversed: lanes are host values, guest lane i = host lane n-1-i)
 * ---------------------------------------------------------------------------------------- */
typedef u8  p2b  __attribute__((vector_size(16)));
typedef u16 p2h  __attribute__((vector_size(16)));
typedef u32 p2w  __attribute__((vector_size(16)));
typedef int32_t p2sw __attribute__((vector_size(16)));
typedef int16_t p2sh __attribute__((vector_size(16)));

P2 p2v p2__rev(p2v x) {
    return _mm_shuffle_epi8(x, _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15));
}
/* context <-> local slot (the translator's register moves) */
P2 void p2_vr_get(p2v* local, const void* ctx_vr) { *local = p2__rev(_mm_load_si128((const __m128i*)ctx_vr)); }
P2 void p2_vr_put(void* ctx_vr, const p2v* local) { _mm_store_si128((__m128i*)ctx_vr, p2__rev(*local)); }

P2 void p2_lvx(u8* vmb, p2v* d, const u64* a, const u64* b) {
    u64 ea = (*a + *b) & ~0xFULL;
    *d = p2__rev(_mm_loadu_si128((const __m128i*)(vmb + (u32)ea)));
}
P2 void p2_stvx(u8* vmb, const p2v* s, const u64* a, const u64* b) {
    u64 ea = (*a + *b) & ~0xFULL;
    p2v m = p2__rev(*s);
    p2_st128(vmb, (u32)ea, &m);
}
/* lvewx / lvebx: the old port zeroes the register and loads only the addressed element */
P2 void p2_lvewx(u8* vmb, p2v* d, const u64* a, const u64* b) {
    u64 ea = (*a + *b) & ~3ULL;
    u32 raw; memcpy(&raw, vmb + (u32)ea, 4);
    p2w r = {0, 0, 0, 0};
    p2w w = {__builtin_bswap32(raw), __builtin_bswap32(raw), __builtin_bswap32(raw), __builtin_bswap32(raw)};
    u32 lane = 3u - (u32)((ea >> 2) & 3);
    p2w idx = {0, 1, 2, 3};
    p2w sel = {lane, lane, lane, lane};
    r = (p2w)(idx == sel) & w;
    *d = (p2v)r;
}
P2 void p2_lvebx(u8* vmb, p2v* d, const u64* a, const u64* b) {
    u64 ea = *a + *b;
    u8 v = vmb[(u32)ea];
    u8 lane = (u8)(15u - (u32)(ea & 15));
    p2b idx = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    *d = (p2v)((p2b)(idx == (p2b)_mm_set1_epi8((char)lane)) & (p2b)_mm_set1_epi8((char)v));
}
/* lvlx: the bytes from ea to the end of its 16-byte line, left-justified, rest zero */
P2 void p2_lvlx(u8* vmb, p2v* d, const u64* a, const u64* b) {
    u64 ea = *a + *b;
    u32 sh = (u32)(ea & 0xF);
    p2v line = p2__rev(_mm_loadu_si128((const __m128i*)(vmb + (u32)(ea & ~0xFULL))));
    /* guest byte i = line byte i+sh: in reversed order host byte j = line host byte j-sh */
    p2b idx = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    p2b shv = (p2b)_mm_set1_epi8((char)sh);
    p2b src = idx - shv;                                   /* j < sh wraps to >= 0xF1: bit 7 set, pshufb gives 0 */
    *d = _mm_shuffle_epi8(line, (p2v)src);
}
P2 void p2_lvsl(p2v* d, const u64* a, const u64* b) {
    u8 sh = (u8)((*a + *b) & 0xF);
    p2b k = {15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0};
    *d = (p2v)(k + (p2b)_mm_set1_epi8((char)sh));
}
P2 void p2_lvsr(p2v* d, const u64* a, const u64* b) {
    u8 sh = (u8)(16 - ((*a + *b) & 0xF));
    p2b k = {15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0};
    *d = (p2v)(k + (p2b)_mm_set1_epi8((char)sh));
}

#define P2_VF(x) _mm_castsi128_ps(x)
#ifdef P2_CANON_NAN
/* Tests only: every NaN a vector float operation produces becomes the same NaN (the test gives
 * the old code the same treatment), which takes the operand-order question out of the comparison. */
P2 __m128i P2_VI(__m128 r) {
    return _mm_castps_si128(_mm_blendv_ps(r, _mm_castsi128_ps(_mm_set1_epi32(0x7FC00000)), _mm_cmpunord_ps(r, r)));
}
#else
#define P2_VI(x) _mm_castps_si128(x)
#endif
P2 void p2_vaddfp(p2v* d, const p2v* a, const p2v* b) { *d = P2_VI(_mm_add_ps(P2_VF(*a), P2_VF(*b))); }
P2 void p2_vsubfp(p2v* d, const p2v* a, const p2v* b) { *d = P2_VI(_mm_sub_ps(P2_VF(*a), P2_VF(*b))); }
/* vmaddfp d = a*c + b and vnmsubfp d = b - a*c, not fused (as the old port's C).
 * When two operands of one of these (or of any vector float operation) are NaNs with different
 * payloads, which payload the result carries is decided by the operand order the compiler picks
 * for the host instruction, in the old code and here; that case is not pinned down. */
P2 void p2_vmaddfp(p2v* d, const p2v* a, const p2v* b, const p2v* c) {
    *d = P2_VI(_mm_add_ps(_mm_mul_ps(P2_VF(*a), P2_VF(*c)), P2_VF(*b)));
}
P2 void p2_vnmsubfp(p2v* d, const p2v* a, const p2v* b, const p2v* c) {
    *d = P2_VI(_mm_sub_ps(P2_VF(*b), _mm_mul_ps(P2_VF(*a), P2_VF(*c))));
}
P2 void p2_vrefp(p2v* d, const p2v* b) { *d = P2_VI(_mm_div_ps(_mm_set1_ps(1.0f), P2_VF(*b))); }
P2 void p2_vrsqrtefp(p2v* d, const p2v* b) { *d = P2_VI(_mm_div_ps(_mm_set1_ps(1.0f), _mm_sqrt_ps(P2_VF(*b)))); }
P2 void p2_vmaxfp(p2v* d, const p2v* pa, const p2v* pb) {
    __m128 a = P2_VF(*pa), b = P2_VF(*pb);
    __m128 sa = _mm_castsi128_ps(_mm_srai_epi32(*pa, 31));
    __m128 r = _mm_blendv_ps(a, b, sa);                         /* equal: signbit(a) ? b : a */
    r = _mm_blendv_ps(r, b, _mm_cmpgt_ps(b, a));
    r = _mm_blendv_ps(r, a, _mm_cmpgt_ps(a, b));
    r = _mm_blendv_ps(r, _mm_add_ps(b, b), _mm_cmpunord_ps(b, b));
    r = _mm_blendv_ps(r, _mm_add_ps(a, a), _mm_cmpunord_ps(a, a));
    *d = P2_VI(r);
}
P2 void p2_vminfp(p2v* d, const p2v* pa, const p2v* pb) {
    __m128 a = P2_VF(*pa), b = P2_VF(*pb);
    __m128 sa = _mm_castsi128_ps(_mm_srai_epi32(*pa, 31));
    __m128 r = _mm_blendv_ps(b, a, sa);                         /* equal: signbit(a) ? a : b */
    r = _mm_blendv_ps(r, b, _mm_cmplt_ps(b, a));
    r = _mm_blendv_ps(r, a, _mm_cmplt_ps(a, b));
    r = _mm_blendv_ps(r, _mm_add_ps(b, b), _mm_cmpunord_ps(b, b));
    r = _mm_blendv_ps(r, _mm_add_ps(a, a), _mm_cmpunord_ps(a, a));
    *d = P2_VI(r);
}
/* vcfsx / vctsxs: the old port ignores the scale operand; the translator only uses these for scale 0 */
P2 void p2_vcfsx(p2v* d, const p2v* b) { *d = _mm_castps_si128(_mm_cvtepi32_ps(*b)); }
P2 void p2_vctsxs(p2v* d, const p2v* b) {
    __m128 v = P2_VF(*b);
    __m128i r = _mm_cvttps_epi32(v);                             /* out of range and NaN give 0x80000000 */
    __m128i big = _mm_castps_si128(_mm_cmpge_ps(v, _mm_set1_ps(2147483648.0f)));
    r = _mm_blendv_epi8(r, _mm_set1_epi32(0x7FFFFFFF), big);
    r = _mm_andnot_si128(_mm_castps_si128(_mm_cmpunord_ps(v, v)), r);
    *d = r;
}
/* compares. The record form sets CR6: 8 if every lane is true, 2 if none is. */
P2 u8 p2__cr6(p2v m) { int t = _mm_movemask_ps(P2_VF(m)); return (u8)((t == 15 ? 8 : 0) | (t == 0 ? 2 : 0)); }
#define P2_VCMPF(name, fn) \
    P2 void p2_##name(p2v* d, const p2v* a, const p2v* b) { *d = _mm_castps_si128(fn(P2_VF(*a), P2_VF(*b))); } \
    P2 void p2_##name##_rc(p2v* d, const p2v* a, const p2v* b, u8* cr6) { \
        p2v m = _mm_castps_si128(fn(P2_VF(*a), P2_VF(*b))); *d = m; *cr6 = p2__cr6(m); }
P2_VCMPF(vcmpeqfp, _mm_cmpeq_ps)
P2_VCMPF(vcmpgefp, _mm_cmpge_ps)
P2_VCMPF(vcmpgtfp, _mm_cmpgt_ps)
P2 void p2_vcmpequw(p2v* d, const p2v* a, const p2v* b) { *d = _mm_cmpeq_epi32(*a, *b); }
P2 void p2_vcmpequw_rc(p2v* d, const p2v* a, const p2v* b, u8* cr6) { p2v m = _mm_cmpeq_epi32(*a, *b); *d = m; *cr6 = p2__cr6(m); }
P2 void p2_vcmpgtsw(p2v* d, const p2v* a, const p2v* b) { *d = _mm_cmpgt_epi32(*a, *b); }

P2 void p2_vand(p2v* d, const p2v* a, const p2v* b)  { *d = _mm_and_si128(*a, *b); }
P2 void p2_vandc(p2v* d, const p2v* a, const p2v* b) { *d = _mm_andnot_si128(*b, *a); }
P2 void p2_vor(p2v* d, const p2v* a, const p2v* b)   { *d = _mm_or_si128(*a, *b); }
P2 void p2_vxor(p2v* d, const p2v* a, const p2v* b)  { *d = _mm_xor_si128(*a, *b); }
P2 void p2_vsel(p2v* d, const p2v* a, const p2v* b, const p2v* c) {
    *d = _mm_or_si128(_mm_andnot_si128(*c, *a), _mm_and_si128(*b, *c));
}
P2 void p2_vadduwm(p2v* d, const p2v* a, const p2v* b) { *d = _mm_add_epi32(*a, *b); }
P2 void p2_vmaxsw(p2v* d, const p2v* a, const p2v* b) { *d = _mm_max_epi32(*a, *b); }
P2 void p2_vminsw(p2v* d, const p2v* a, const p2v* b) { *d = _mm_min_epi32(*a, *b); }
P2 void p2_vslw(p2v* d, const p2v* a, const p2v* b)  { *d = _mm_sllv_epi32(*a, _mm_and_si128(*b, _mm_set1_epi32(31))); }
P2 void p2_vsrw(p2v* d, const p2v* a, const p2v* b)  { *d = _mm_srlv_epi32(*a, _mm_and_si128(*b, _mm_set1_epi32(31))); }
P2 void p2_vsraw(p2v* d, const p2v* a, const p2v* b) { *d = _mm_srav_epi32(*a, _mm_and_si128(*b, _mm_set1_epi32(31))); }
P2 void p2_vrlw(p2v* d, const p2v* a, const p2v* b) {
    __m128i s = _mm_and_si128(*b, _mm_set1_epi32(31));
    *d = _mm_or_si128(_mm_sllv_epi32(*a, s), _mm_srlv_epi32(*a, _mm_sub_epi32(_mm_set1_epi32(32), s)));
}
P2 void p2_vslb(p2v* d, const p2v* a, const p2v* b) {
    p2b x = (p2b)*a, s = (p2b)*b & (p2b)_mm_set1_epi8(7);
    *d = (p2v)(x << s);
}
/* vsl / vslo: shift the whole register left by bits / bytes taken from the last guest byte of b */
P2 void p2_vsl(p2v* d, const p2v* a, const p2v* b) {
    unsigned s = (unsigned)_mm_cvtsi128_si32(*b) & 7u;
    unsigned __int128 x; memcpy(&x, a, 16); x <<= s; memcpy(d, &x, 16);
}
P2 void p2_vslo(p2v* d, const p2v* a, const p2v* b) {
    unsigned s = ((unsigned)_mm_cvtsi128_si32(*b) >> 3) & 15u;
    unsigned __int128 x; memcpy(&x, a, 16); x <<= 8 * s; memcpy(d, &x, 16);
}
/* vperm: guest byte i of d = (a:b)[c[i] & 31] */
P2 void p2_vperm(p2v* d, const p2v* a, const p2v* b, const p2v* c) {
    __m128i n = _mm_andnot_si128(*c, _mm_set1_epi8(0x1F));       /* (~c) & 31: index into b:a reversed */
    __m128i lo = _mm_and_si128(n, _mm_set1_epi8(0x0F));
    __m128i from_b = _mm_shuffle_epi8(*b, lo);
    __m128i from_a = _mm_shuffle_epi8(*a, lo);
    *d = _mm_blendv_epi8(from_b, from_a, _mm_slli_epi16(n, 3));  /* bit 4 of n -> bit 7 */
}
P2 void p2_vupkhsh(p2v* d, const p2v* b) { *d = _mm_cvtepi16_epi32(_mm_srli_si128(*b, 8)); }
P2 void p2_vmrghw(p2v* d, const p2v* a, const p2v* b) { *d = _mm_unpackhi_epi32(*b, *a); }
P2 void p2_vmrglw(p2v* d, const p2v* a, const p2v* b) { *d = _mm_unpacklo_epi32(*b, *a); }
P2 void p2_vmrghh(p2v* d, const p2v* a, const p2v* b) { *d = _mm_unpackhi_epi16(*b, *a); }
P2 void p2_vspltisb(p2v* d, int64_t imm) { *d = _mm_set1_epi8((char)imm); }
P2 void p2_vspltish(p2v* d, int64_t imm) { *d = _mm_set1_epi16((short)imm); }
P2 void p2_vspltisw(p2v* d, int64_t imm) { *d = _mm_set1_epi32((int)imm); }
P2 void p2_vspltb(p2v* d, const p2v* b, int64_t i) { *d = _mm_set1_epi8((char)((p2b)*b)[15 - i]); }
P2 void p2_vsplth(p2v* d, const p2v* b, int64_t i) { *d = _mm_set1_epi16((short)((p2h)*b)[7 - i]); }
P2 void p2_vspltw(p2v* d, const p2v* b, int64_t i) { *d = _mm_set1_epi32((int)((p2w)*b)[3 - i]); }
/* vsldoi: guest bytes sh..sh+15 of a:b. sh is a constant, so one case survives inlining. */
P2 void p2_vsldoi(p2v* d, const p2v* a, const p2v* b, int64_t sh) {
    switch (sh) {
#define P2_SLD(n) case n: *d = _mm_alignr_epi8(*a, *b, 16 - n); break;
    P2_SLD(1) P2_SLD(2) P2_SLD(3) P2_SLD(4) P2_SLD(5) P2_SLD(6) P2_SLD(7) P2_SLD(8)
    P2_SLD(9) P2_SLD(10) P2_SLD(11) P2_SLD(12) P2_SLD(13) P2_SLD(14) P2_SLD(15)
#undef P2_SLD
    default: *d = *a; break;
    }
}

#endif
