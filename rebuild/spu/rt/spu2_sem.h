/* spu2_sem.h -- SPU instruction semantics, written once.
 *
 * Every data instruction is one function `void spu2_op_<mnemonic>(t, a, b, c / imm)` working on
 * pointers to registers. The file is used twice:
 *   - compiled to LLVM bitcode (spu2_sem_bc.c) and linked into the translator's output, where
 *     each call is inlined and the pointers become SSA values (registers live in host registers);
 *   - included by the fallback interpreter (spu2_interp.c), which calls the same functions on the
 *     register array in memory.
 * So translated code and interpreted code cannot disagree about what an instruction does.
 *
 * Register layout: a register is 16 bytes holding the guest's big-endian 128-bit value as a host
 * little-endian 128-bit value (all 16 bytes reversed). So:
 *   guest word i      = host uint32 lane 3-i      (preferred slot = lane 3)
 *   guest halfword i  = host uint16 lane 7-i
 *   guest byte i      = host byte 15-i
 *   guest doubleword i= host uint64 lane 1-i
 * Every lane holds its value in host byte order, a quadword shift is a 128-bit integer shift, and
 * a local-store load or store is one 16-byte reverse.
 *
 * Floats: single precision follows the old port (the reference): operands with exponent 255 are
 * clamped to +-FLT_MAX before each operation ("approximate extended range"), and the host MXCSR
 * is round-toward-zero with FTZ and DAZ while SPU code runs (spu2_run sets it). Double precision
 * switches MXCSR to round-to-nearest with denormals for the one operation. Compile with
 * -frounding-math so the compiler never folds a float operation under the wrong rounding mode.
 */
#ifndef SPU2_SEM_H
#define SPU2_SEM_H

#include <stdint.h>
#include <string.h>
#include <immintrin.h>

#ifndef SPU2_SEM
#  define SPU2_SEM static inline __attribute__((always_inline))
#endif

typedef uint32_t spu2_v  __attribute__((vector_size(16)));
typedef int32_t  spu2_s32 __attribute__((vector_size(16)));
typedef uint16_t spu2_u16 __attribute__((vector_size(16)));
typedef int16_t  spu2_s16 __attribute__((vector_size(16)));
typedef uint8_t  spu2_u8  __attribute__((vector_size(16)));
typedef int8_t   spu2_s8  __attribute__((vector_size(16)));
typedef uint64_t spu2_u64 __attribute__((vector_size(16)));
typedef int64_t  spu2_s64 __attribute__((vector_size(16)));
typedef float    spu2_f32 __attribute__((vector_size(16)));
typedef double   spu2_f64 __attribute__((vector_size(16)));
typedef unsigned __int128 spu2_q;

#define SPU2_LS_SIZE 0x40000u
#define SPU2_LS_MASK 0x3FFFFu

#define SPU2_SPLAT(x) ((spu2_v){ (uint32_t)(x), (uint32_t)(x), (uint32_t)(x), (uint32_t)(x) })
#define SPU2_SPLAT16(x) ((spu2_u16){ (uint16_t)(x), (uint16_t)(x), (uint16_t)(x), (uint16_t)(x), (uint16_t)(x), (uint16_t)(x), (uint16_t)(x), (uint16_t)(x) })
#define SPU2_SPLAT8(x) ((spu2_u8){ (uint8_t)(x), (uint8_t)(x), (uint8_t)(x), (uint8_t)(x), (uint8_t)(x), (uint8_t)(x), (uint8_t)(x), (uint8_t)(x), \
                                   (uint8_t)(x), (uint8_t)(x), (uint8_t)(x), (uint8_t)(x), (uint8_t)(x), (uint8_t)(x), (uint8_t)(x), (uint8_t)(x) })

static inline __attribute__((always_inline)) uint32_t spu2_pref(const spu2_v* r) { return (*r)[3]; }
static inline __attribute__((always_inline)) spu2_q spu2__toq(spu2_v v) { spu2_q q; memcpy(&q, &v, 16); return q; }
static inline __attribute__((always_inline)) spu2_v spu2__fromq(spu2_q q) { spu2_v v; memcpy(&v, &q, 16); return v; }
static inline __attribute__((always_inline)) spu2_v spu2__prefonly(uint32_t x) { return (spu2_v){ 0, 0, 0, x }; }

/* ---- local store ---- */
static inline __attribute__((always_inline)) spu2_v spu2__lsload(const uint8_t* ls, uint32_t addr)
{
    spu2_u8 raw; memcpy(&raw, ls + (addr & 0x3FFF0u), 16);
    return (spu2_v)__builtin_shufflevector(raw, raw, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);
}
static inline __attribute__((always_inline)) void spu2__lsstore(uint8_t* ls, uint32_t addr, spu2_v v)
{
    spu2_u8 raw = (spu2_u8)v;
    raw = __builtin_shufflevector(raw, raw, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);
    memcpy(ls + (addr & 0x3FFF0u), &raw, 16);
}
SPU2_SEM void spu2_op_lqd(spu2_v* t, const uint8_t* ls, const spu2_v* a, int32_t imm) { *t = spu2__lsload(ls, spu2_pref(a) + (uint32_t)imm); }
SPU2_SEM void spu2_op_lqx(spu2_v* t, const uint8_t* ls, const spu2_v* a, const spu2_v* b) { *t = spu2__lsload(ls, spu2_pref(a) + spu2_pref(b)); }
SPU2_SEM void spu2_op_lqa(spu2_v* t, const uint8_t* ls, uint32_t addr) { *t = spu2__lsload(ls, addr); }
SPU2_SEM uint32_t spu2_ea_d(const spu2_v* a, int32_t imm) { return (spu2_pref(a) + (uint32_t)imm) & 0x3FFF0u; }
SPU2_SEM uint32_t spu2_ea_x(const spu2_v* a, const spu2_v* b) { return (spu2_pref(a) + spu2_pref(b)) & 0x3FFF0u; }
SPU2_SEM void spu2_op_stq(uint8_t* ls, uint32_t addr, const spu2_v* t) { spu2__lsstore(ls, addr, *t); }

/* ---- immediates ---- */
SPU2_SEM void spu2_op_il(spu2_v* t, int32_t imm)   { *t = SPU2_SPLAT(imm); }
SPU2_SEM void spu2_op_ilh(spu2_v* t, int32_t imm)  { *t = (spu2_v)SPU2_SPLAT16(imm); }
SPU2_SEM void spu2_op_ilhu(spu2_v* t, int32_t imm) { *t = SPU2_SPLAT((uint32_t)imm << 16); }
SPU2_SEM void spu2_op_ila(spu2_v* t, int32_t imm)  { *t = SPU2_SPLAT((uint32_t)imm & 0x3FFFFu); }
SPU2_SEM void spu2_op_iohl(spu2_v* t, int32_t imm) { *t = *t | SPU2_SPLAT((uint32_t)imm & 0xFFFFu); }
static inline __attribute__((always_inline)) spu2_v spu2__fsmb(uint32_t m)
{
    /* guest byte i takes mask bit 15-i, which is host byte j taking bit j */
    const spu2_u8 bit = { 1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128 };
    spu2_u8 lo = SPU2_SPLAT8(m), hi = SPU2_SPLAT8(m >> 8);
    spu2_u8 src = __builtin_shufflevector(lo, hi, 0, 1, 2, 3, 4, 5, 6, 7, 24, 25, 26, 27, 28, 29, 30, 31);
    return (spu2_v)((src & bit) == bit);
}
SPU2_SEM void spu2_op_fsmbi(spu2_v* t, int32_t imm) { *t = spu2__fsmb((uint32_t)imm & 0xFFFFu); }

/* ---- integer add / subtract ---- */
SPU2_SEM void spu2_op_a(spu2_v* t, const spu2_v* a, const spu2_v* b)   { *t = *a + *b; }
SPU2_SEM void spu2_op_ah(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = (spu2_v)((spu2_u16)*a + (spu2_u16)*b); }
SPU2_SEM void spu2_op_sf(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = *b - *a; }
SPU2_SEM void spu2_op_sfh(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = (spu2_v)((spu2_u16)*b - (spu2_u16)*a); }
SPU2_SEM void spu2_op_ai(spu2_v* t, const spu2_v* a, int32_t imm)   { *t = *a + SPU2_SPLAT(imm); }
SPU2_SEM void spu2_op_ahi(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = (spu2_v)((spu2_u16)*a + SPU2_SPLAT16(imm)); }
SPU2_SEM void spu2_op_sfi(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = SPU2_SPLAT(imm) - *a; }
SPU2_SEM void spu2_op_sfhi(spu2_v* t, const spu2_v* a, int32_t imm) { *t = (spu2_v)(SPU2_SPLAT16(imm) - (spu2_u16)*a); }
SPU2_SEM void spu2_op_addx(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = *a + *b + (*t & 1u); }
SPU2_SEM void spu2_op_sfx(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = *b + ~*a + (*t & 1u); }
SPU2_SEM void spu2_op_cg(spu2_v* t, const spu2_v* a, const spu2_v* b)   { spu2_v s = *a + *b; *t = (spu2_v)(s < *a) >> 31; }
SPU2_SEM void spu2_op_cgx(spu2_v* t, const spu2_v* a, const spu2_v* b)
{
    spu2_v s = *a + *b, s2 = s + (*t & 1u);
    *t = ((spu2_v)(s < *a) | (spu2_v)(s2 < s)) >> 31;
}
SPU2_SEM void spu2_op_bg(spu2_v* t, const spu2_v* a, const spu2_v* b)   { *t = (spu2_v)(*b >= *a) >> 31; }
SPU2_SEM void spu2_op_bgx(spu2_v* t, const spu2_v* a, const spu2_v* b)
{
    /* carry out of b + ~a + (t & 1) */
    spu2_v na = ~*a, s = *b + na, s2 = s + (*t & 1u);
    *t = ((spu2_v)(s < na) | (spu2_v)(s2 < s)) >> 31;
}

/* ---- multiply ---- */
#define SPU2__LO16S(x) ((spu2_s32)((spu2_s32)((x) << 16) >> 16))
#define SPU2__HI16S(x) ((spu2_s32)((spu2_s32)(x) >> 16))
SPU2_SEM void spu2_op_mpy(spu2_v* t, const spu2_v* a, const spu2_v* b)   { *t = (spu2_v)(SPU2__LO16S(*a) * SPU2__LO16S(*b)); }
SPU2_SEM void spu2_op_mpyu(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = (*a & 0xFFFFu) * (*b & 0xFFFFu); }
SPU2_SEM void spu2_op_mpyi(spu2_v* t, const spu2_v* a, int32_t imm)   { *t = (spu2_v)(SPU2__LO16S(*a) * (spu2_s32)SPU2_SPLAT((int16_t)imm)); }
SPU2_SEM void spu2_op_mpyui(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = (*a & 0xFFFFu) * SPU2_SPLAT((uint16_t)imm); }
SPU2_SEM void spu2_op_mpyh(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = ((*a >> 16) * (*b & 0xFFFFu)) << 16; }
SPU2_SEM void spu2_op_mpys(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = (spu2_v)((SPU2__LO16S(*a) * SPU2__LO16S(*b)) >> 16); }
SPU2_SEM void spu2_op_mpyhh(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = (spu2_v)(SPU2__HI16S(*a) * SPU2__HI16S(*b)); }
SPU2_SEM void spu2_op_mpyhhu(spu2_v* t, const spu2_v* a, const spu2_v* b){ *t = (*a >> 16) * (*b >> 16); }
SPU2_SEM void spu2_op_mpyhha(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = *t + (spu2_v)(SPU2__HI16S(*a) * SPU2__HI16S(*b)); }
SPU2_SEM void spu2_op_mpyhhau(spu2_v* t, const spu2_v* a, const spu2_v* b){ *t = *t + (*a >> 16) * (*b >> 16); }
SPU2_SEM void spu2_op_mpya(spu2_v* t, const spu2_v* a, const spu2_v* b, const spu2_v* c) { *t = (spu2_v)(SPU2__LO16S(*a) * SPU2__LO16S(*b)) + *c; }

/* ---- logic ---- */
SPU2_SEM void spu2_op_and(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = *a & *b; }
SPU2_SEM void spu2_op_or(spu2_v* t, const spu2_v* a, const spu2_v* b)   { *t = *a | *b; }
SPU2_SEM void spu2_op_xor(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = *a ^ *b; }
SPU2_SEM void spu2_op_nand(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = ~(*a & *b); }
SPU2_SEM void spu2_op_nor(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = ~(*a | *b); }
SPU2_SEM void spu2_op_andc(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = *a & ~*b; }
SPU2_SEM void spu2_op_orc(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = *a | ~*b; }
SPU2_SEM void spu2_op_eqv(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = ~(*a ^ *b); }
SPU2_SEM void spu2_op_andi(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = *a & SPU2_SPLAT(imm); }
SPU2_SEM void spu2_op_ori(spu2_v* t, const spu2_v* a, int32_t imm)   { *t = *a | SPU2_SPLAT(imm); }
SPU2_SEM void spu2_op_xori(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = *a ^ SPU2_SPLAT(imm); }
SPU2_SEM void spu2_op_andhi(spu2_v* t, const spu2_v* a, int32_t imm) { *t = (spu2_v)((spu2_u16)*a & SPU2_SPLAT16(imm)); }
SPU2_SEM void spu2_op_orhi(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = (spu2_v)((spu2_u16)*a | SPU2_SPLAT16(imm)); }
SPU2_SEM void spu2_op_xorhi(spu2_v* t, const spu2_v* a, int32_t imm) { *t = (spu2_v)((spu2_u16)*a ^ SPU2_SPLAT16(imm)); }
SPU2_SEM void spu2_op_andbi(spu2_v* t, const spu2_v* a, int32_t imm) { *t = (spu2_v)((spu2_u8)*a & SPU2_SPLAT8(imm)); }
SPU2_SEM void spu2_op_orbi(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = (spu2_v)((spu2_u8)*a | SPU2_SPLAT8(imm)); }
SPU2_SEM void spu2_op_xorbi(spu2_v* t, const spu2_v* a, int32_t imm) { *t = (spu2_v)((spu2_u8)*a ^ SPU2_SPLAT8(imm)); }
SPU2_SEM void spu2_op_orx(spu2_v* t, const spu2_v* a) { spu2_v v = *a; *t = spu2__prefonly(v[0] | v[1] | v[2] | v[3]); }
SPU2_SEM void spu2_op_selb(spu2_v* t, const spu2_v* a, const spu2_v* b, const spu2_v* c) { *t = (*a & ~*c) | (*b & *c); }

/* ---- compares ---- */
SPU2_SEM void spu2_op_ceq(spu2_v* t, const spu2_v* a, const spu2_v* b)   { *t = (spu2_v)(*a == *b); }
SPU2_SEM void spu2_op_ceqh(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = (spu2_v)((spu2_u16)*a == (spu2_u16)*b); }
SPU2_SEM void spu2_op_ceqb(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = (spu2_v)((spu2_u8)*a == (spu2_u8)*b); }
SPU2_SEM void spu2_op_cgt(spu2_v* t, const spu2_v* a, const spu2_v* b)   { *t = (spu2_v)((spu2_s32)*a > (spu2_s32)*b); }
SPU2_SEM void spu2_op_cgth(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = (spu2_v)((spu2_s16)*a > (spu2_s16)*b); }
SPU2_SEM void spu2_op_cgtb(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = (spu2_v)((spu2_s8)*a > (spu2_s8)*b); }
SPU2_SEM void spu2_op_clgt(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = (spu2_v)(*a > *b); }
SPU2_SEM void spu2_op_clgth(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = (spu2_v)((spu2_u16)*a > (spu2_u16)*b); }
SPU2_SEM void spu2_op_clgtb(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = (spu2_v)((spu2_u8)*a > (spu2_u8)*b); }
SPU2_SEM void spu2_op_ceqi(spu2_v* t, const spu2_v* a, int32_t imm)   { *t = (spu2_v)(*a == SPU2_SPLAT(imm)); }
SPU2_SEM void spu2_op_ceqhi(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = (spu2_v)((spu2_u16)*a == SPU2_SPLAT16(imm)); }
SPU2_SEM void spu2_op_ceqbi(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = (spu2_v)((spu2_u8)*a == SPU2_SPLAT8(imm)); }
SPU2_SEM void spu2_op_cgti(spu2_v* t, const spu2_v* a, int32_t imm)   { *t = (spu2_v)((spu2_s32)*a > (spu2_s32)SPU2_SPLAT(imm)); }
SPU2_SEM void spu2_op_cgthi(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = (spu2_v)((spu2_s16)*a > (spu2_s16)SPU2_SPLAT16(imm)); }
SPU2_SEM void spu2_op_cgtbi(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = (spu2_v)((spu2_s8)*a > (spu2_s8)SPU2_SPLAT8(imm)); }
SPU2_SEM void spu2_op_clgti(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = (spu2_v)(*a > SPU2_SPLAT(imm)); }
SPU2_SEM void spu2_op_clgthi(spu2_v* t, const spu2_v* a, int32_t imm) { *t = (spu2_v)((spu2_u16)*a > SPU2_SPLAT16(imm)); }
SPU2_SEM void spu2_op_clgtbi(spu2_v* t, const spu2_v* a, int32_t imm) { *t = (spu2_v)((spu2_u8)*a > SPU2_SPLAT8(imm)); }

/* ---- per-lane shifts and rotates ---- */
static inline __attribute__((always_inline)) spu2_v spu2__shlw(spu2_v a, spu2_v n)   /* n: 0..63 */
{ return (a << (n & 31u)) & (spu2_v)(n < 32u); }
static inline __attribute__((always_inline)) spu2_v spu2__shrw(spu2_v a, spu2_v n)
{ return (a >> (n & 31u)) & (spu2_v)(n < 32u); }
static inline __attribute__((always_inline)) spu2_v spu2__sarw(spu2_v a, spu2_v n)
{ spu2_v m = (spu2_v)(n < 32u); spu2_v k = (n & m) | (SPU2_SPLAT(31) & ~m); return (spu2_v)((spu2_s32)a >> k); }
static inline __attribute__((always_inline)) spu2_u16 spu2__shlh(spu2_u16 a, spu2_u16 n)   /* n: 0..31 */
{ return (a << (n & 15)) & (spu2_u16)(n < 16); }
static inline __attribute__((always_inline)) spu2_u16 spu2__shrh(spu2_u16 a, spu2_u16 n)
{ return (a >> (n & 15)) & (spu2_u16)(n < 16); }
static inline __attribute__((always_inline)) spu2_u16 spu2__sarh(spu2_u16 a, spu2_u16 n)
{ spu2_u16 m = (spu2_u16)(n < 16); spu2_u16 k = (n & m) | (SPU2_SPLAT16(15) & ~m); return (spu2_u16)((spu2_s16)a >> k); }

SPU2_SEM void spu2_op_shl(spu2_v* t, const spu2_v* a, const spu2_v* b)   { *t = spu2__shlw(*a, *b & 63u); }
SPU2_SEM void spu2_op_shli(spu2_v* t, const spu2_v* a, int32_t imm)   { *t = spu2__shlw(*a, SPU2_SPLAT(imm & 63)); }
SPU2_SEM void spu2_op_shlh(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = (spu2_v)spu2__shlh((spu2_u16)*a, (spu2_u16)*b & 31); }
SPU2_SEM void spu2_op_shlhi(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = (spu2_v)spu2__shlh((spu2_u16)*a, SPU2_SPLAT16(imm & 31)); }
SPU2_SEM void spu2_op_rot(spu2_v* t, const spu2_v* a, const spu2_v* b)   { spu2_v n = *b & 31u; *t = (*a << n) | (*a >> ((32u - n) & 31u)); }
SPU2_SEM void spu2_op_roti(spu2_v* t, const spu2_v* a, int32_t imm)   { spu2_v n = SPU2_SPLAT(imm & 31); *t = (*a << n) | (*a >> ((32u - n) & 31u)); }
SPU2_SEM void spu2_op_roth(spu2_v* t, const spu2_v* a, const spu2_v* b)  { spu2_u16 x = (spu2_u16)*a, n = (spu2_u16)*b & 15; *t = (spu2_v)((x << n) | (x >> ((16 - n) & 15))); }
SPU2_SEM void spu2_op_rothi(spu2_v* t, const spu2_v* a, int32_t imm)  { spu2_u16 x = (spu2_u16)*a, n = SPU2_SPLAT16(imm & 15); *t = (spu2_v)((x << n) | (x >> ((16 - n) & 15))); }
SPU2_SEM void spu2_op_rotm(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = spu2__shrw(*a, (0u - *b) & 63u); }
SPU2_SEM void spu2_op_rotmi(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = spu2__shrw(*a, SPU2_SPLAT((0 - imm) & 63)); }
SPU2_SEM void spu2_op_rotma(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = spu2__sarw(*a, (0u - *b) & 63u); }
SPU2_SEM void spu2_op_rotmai(spu2_v* t, const spu2_v* a, int32_t imm) { *t = spu2__sarw(*a, SPU2_SPLAT((0 - imm) & 63)); }
SPU2_SEM void spu2_op_rothm(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = (spu2_v)spu2__shrh((spu2_u16)*a, (0 - (spu2_u16)*b) & 31); }
SPU2_SEM void spu2_op_rothmi(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = (spu2_v)spu2__shrh((spu2_u16)*a, SPU2_SPLAT16((0 - imm) & 31)); }
SPU2_SEM void spu2_op_rotmah(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = (spu2_v)spu2__sarh((spu2_u16)*a, (0 - (spu2_u16)*b) & 31); }
SPU2_SEM void spu2_op_rotmahi(spu2_v* t, const spu2_v* a, int32_t imm) { *t = (spu2_v)spu2__sarh((spu2_u16)*a, SPU2_SPLAT16((0 - imm) & 31)); }

/* ---- quadword shifts and rotates ---- */
static inline __attribute__((always_inline)) spu2_v spu2__qshl_bits(spu2_v a, uint32_t n) { return spu2__fromq(spu2__toq(a) << (n & 7u)); }
static inline __attribute__((always_inline)) spu2_v spu2__qshr_bits(spu2_v a, uint32_t n) { return spu2__fromq(spu2__toq(a) >> (n & 7u)); }
static inline __attribute__((always_inline)) spu2_v spu2__qrot_bits(spu2_v a, uint32_t n)
{ spu2_q q = spu2__toq(a); n &= 7u; return spu2__fromq((q << n) | (q >> ((128u - n) & 127u))); }
static const spu2_s8 spu2__iota = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
/* left by n bytes (n 0..31): host byte h takes byte h-n, zero when that is below 0 */
static inline __attribute__((always_inline)) spu2_v spu2__qshl_bytes(spu2_v a, uint32_t n)
{ spu2_s8 sel = spu2__iota - (spu2_s8)SPU2_SPLAT8(n & 31u); return (spu2_v)_mm_shuffle_epi8((__m128i)a, (__m128i)sel); }
/* right by n bytes (n 0..31): host byte h takes byte h+n, zero when that is above 15 */
static inline __attribute__((always_inline)) spu2_v spu2__qshr_bytes(spu2_v a, uint32_t n)
{ spu2_s8 sel = spu2__iota + (spu2_s8)SPU2_SPLAT8((n & 31u) + 0x70u); return (spu2_v)_mm_shuffle_epi8((__m128i)a, (__m128i)sel); }
static inline __attribute__((always_inline)) spu2_v spu2__qrot_bytes(spu2_v a, uint32_t n)
{ spu2_s8 sel = (spu2__iota - (spu2_s8)SPU2_SPLAT8(n & 15u)) & (spu2_s8)SPU2_SPLAT8(15); return (spu2_v)_mm_shuffle_epi8((__m128i)a, (__m128i)sel); }

SPU2_SEM void spu2_op_shlqbi(spu2_v* t, const spu2_v* a, const spu2_v* b)   { *t = spu2__qshl_bits(*a, spu2_pref(b)); }
SPU2_SEM void spu2_op_shlqbii(spu2_v* t, const spu2_v* a, int32_t imm)   { *t = spu2__qshl_bits(*a, (uint32_t)imm); }
SPU2_SEM void spu2_op_shlqby(spu2_v* t, const spu2_v* a, const spu2_v* b)   { *t = spu2__qshl_bytes(*a, spu2_pref(b)); }
SPU2_SEM void spu2_op_shlqbyi(spu2_v* t, const spu2_v* a, int32_t imm)   { *t = spu2__qshl_bytes(*a, (uint32_t)imm); }
SPU2_SEM void spu2_op_shlqbybi(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = spu2__qshl_bytes(*a, spu2_pref(b) >> 3); }
SPU2_SEM void spu2_op_rotqbi(spu2_v* t, const spu2_v* a, const spu2_v* b)   { *t = spu2__qrot_bits(*a, spu2_pref(b)); }
SPU2_SEM void spu2_op_rotqbii(spu2_v* t, const spu2_v* a, int32_t imm)   { *t = spu2__qrot_bits(*a, (uint32_t)imm); }
SPU2_SEM void spu2_op_rotqby(spu2_v* t, const spu2_v* a, const spu2_v* b)   { *t = spu2__qrot_bytes(*a, spu2_pref(b)); }
SPU2_SEM void spu2_op_rotqbyi(spu2_v* t, const spu2_v* a, int32_t imm)   { *t = spu2__qrot_bytes(*a, (uint32_t)imm); }
SPU2_SEM void spu2_op_rotqbybi(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = spu2__qrot_bytes(*a, spu2_pref(b) >> 3); }
SPU2_SEM void spu2_op_rotqmbi(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = spu2__qshr_bits(*a, 0u - spu2_pref(b)); }
SPU2_SEM void spu2_op_rotqmbii(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = spu2__qshr_bits(*a, 0u - (uint32_t)imm); }
SPU2_SEM void spu2_op_rotqmby(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = spu2__qshr_bytes(*a, 0u - spu2_pref(b)); }
SPU2_SEM void spu2_op_rotqmbyi(spu2_v* t, const spu2_v* a, int32_t imm)  { *t = spu2__qshr_bytes(*a, 0u - (uint32_t)imm); }
SPU2_SEM void spu2_op_rotqmbybi(spu2_v* t, const spu2_v* a, const spu2_v* b){ *t = spu2__qshr_bytes(*a, 0u - (spu2_pref(b) >> 3)); }

/* ---- shuffle, masks, gathers ---- */
SPU2_SEM void spu2_op_shufb(spu2_v* t, const spu2_v* a, const spu2_v* b, const spu2_v* c)
{
    /* Result guest byte p takes concat(a,b)[c[p] & 31], or 0x00 / 0xFF / 0x80 for selectors
     * 10xxxxxx / 110xxxxx / 111xxxxx. Guest byte k of a register is host byte 15-k, so the
     * selector's low nibble becomes host index (~sel) & 15; bit 4 picks b; bit 7 makes pshufb
     * give 0, and a table on the high nibble adds the constant. */
    const __m128i C = (__m128i)*c;
    const __m128i sel = _mm_or_si128(_mm_and_si128(C, _mm_set1_epi8((char)0x80)),
                                     _mm_andnot_si128(C, _mm_set1_epi8(0x0F)));
    __m128i r = _mm_blendv_epi8(_mm_shuffle_epi8((__m128i)*a, sel), _mm_shuffle_epi8((__m128i)*b, sel),
                                _mm_slli_epi16(C, 3));
    const __m128i lut = _mm_setr_epi8(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, (char)0xFF, (char)0xFF, (char)0x80, (char)0x80);
    r = _mm_or_si128(r, _mm_shuffle_epi8(lut, _mm_and_si128(_mm_srli_epi16(C, 4), _mm_set1_epi8(0x0F))));
    *t = (spu2_v)r;
}
SPU2_SEM void spu2_op_fsm(spu2_v* t, const spu2_v* a)
{ const spu2_v bit = { 1, 2, 4, 8 }; *t = (spu2_v)((SPU2_SPLAT(spu2_pref(a)) & bit) == bit); }
SPU2_SEM void spu2_op_fsmh(spu2_v* t, const spu2_v* a)
{ const spu2_u16 bit = { 1, 2, 4, 8, 16, 32, 64, 128 }; *t = (spu2_v)((SPU2_SPLAT16(spu2_pref(a)) & bit) == bit); }
SPU2_SEM void spu2_op_fsmb(spu2_v* t, const spu2_v* a) { *t = spu2__fsmb(spu2_pref(a) & 0xFFFFu); }
SPU2_SEM void spu2_op_gb(spu2_v* t, const spu2_v* a)
{ *t = spu2__prefonly((uint32_t)_mm_movemask_ps((__m128)(*a << 31))); }
SPU2_SEM void spu2_op_gbh(spu2_v* t, const spu2_v* a)
{
    spu2_u16 x = (spu2_u16)*a << 15;                       /* lsb of each halfword -> its sign bit */
    __m128i p = _mm_packs_epi16(_mm_srai_epi16((__m128i)x, 15), _mm_setzero_si128());
    *t = spu2__prefonly((uint32_t)_mm_movemask_epi8(p) & 0xFFu);
}
SPU2_SEM void spu2_op_gbb(spu2_v* t, const spu2_v* a)
{ *t = spu2__prefonly((uint32_t)_mm_movemask_epi8(_mm_slli_epi16((__m128i)*a, 7)) & 0xFFFFu); }

/* insertion controls: guest byte i = 0x10+i with the addressed slot overwritten. One table load
 * (building the value bytewise in memory and loading it back stalls store forwarding). */
#include "spu2_ctl.inc"
static inline __attribute__((always_inline)) spu2_v spu2__ldtbl(const uint8_t* p) { spu2_v v; memcpy(&v, p, 16); return v; }
#define SPU2__CTL(pos, width) spu2__ldtbl(spu2__ctl##width[(pos) & 15u])
SPU2_SEM void spu2_op_cbd(spu2_v* t, const spu2_v* a, int32_t imm) { *t = SPU2__CTL(spu2_pref(a) + (uint32_t)imm, 1); }
SPU2_SEM void spu2_op_chd(spu2_v* t, const spu2_v* a, int32_t imm) { *t = SPU2__CTL(spu2_pref(a) + (uint32_t)imm, 2); }
SPU2_SEM void spu2_op_cwd(spu2_v* t, const spu2_v* a, int32_t imm) { *t = SPU2__CTL(spu2_pref(a) + (uint32_t)imm, 4); }
SPU2_SEM void spu2_op_cdd(spu2_v* t, const spu2_v* a, int32_t imm) { *t = SPU2__CTL(spu2_pref(a) + (uint32_t)imm, 8); }
SPU2_SEM void spu2_op_cbx(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = SPU2__CTL(spu2_pref(a) + spu2_pref(b), 1); }
SPU2_SEM void spu2_op_chx(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = SPU2__CTL(spu2_pref(a) + spu2_pref(b), 2); }
SPU2_SEM void spu2_op_cwx(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = SPU2__CTL(spu2_pref(a) + spu2_pref(b), 4); }
SPU2_SEM void spu2_op_cdx(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = SPU2__CTL(spu2_pref(a) + spu2_pref(b), 8); }

/* ---- bit counts, byte sums, sign extension ---- */
SPU2_SEM void spu2_op_clz(spu2_v* t, const spu2_v* a)
{ spu2_v v = *a, r; for (int i = 0; i < 4; i++) r[i] = v[i] ? (uint32_t)__builtin_clz(v[i]) : 32u; *t = r; }
SPU2_SEM void spu2_op_cntb(spu2_v* t, const spu2_v* a)
{
    spu2_u8 x = (spu2_u8)*a;
    x = x - ((x >> 1) & SPU2_SPLAT8(0x55));
    x = (x & SPU2_SPLAT8(0x33)) + ((x >> 2) & SPU2_SPLAT8(0x33));
    *t = (spu2_v)((x + (x >> 4)) & SPU2_SPLAT8(0x0F));
}
SPU2_SEM void spu2_op_avgb(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = (spu2_v)_mm_avg_epu8((__m128i)*a, (__m128i)*b); }
SPU2_SEM void spu2_op_absdb(spu2_v* t, const spu2_v* a, const spu2_v* b)
{ *t = (spu2_v)_mm_or_si128(_mm_subs_epu8((__m128i)*a, (__m128i)*b), _mm_subs_epu8((__m128i)*b, (__m128i)*a)); }
static inline __attribute__((always_inline)) spu2_v spu2__bytesum(spu2_v w)
{ return (w & 0xFFu) + ((w >> 8) & 0xFFu) + ((w >> 16) & 0xFFu) + (w >> 24); }
SPU2_SEM void spu2_op_sumb(spu2_v* t, const spu2_v* a, const spu2_v* b) { *t = (spu2__bytesum(*b) << 16) | spu2__bytesum(*a); }
SPU2_SEM void spu2_op_xsbh(spu2_v* t, const spu2_v* a) { *t = (spu2_v)((spu2_s16)((spu2_u16)*a << 8) >> 8); }
SPU2_SEM void spu2_op_xshw(spu2_v* t, const spu2_v* a) { *t = (spu2_v)SPU2__LO16S(*a); }
SPU2_SEM void spu2_op_xswd(spu2_v* t, const spu2_v* a) { *t = (spu2_v)((spu2_s64)((spu2_u64)*a << 32) >> 32); }

/* ---- single-precision float ---- */
static inline __attribute__((always_inline)) spu2_f32 spu2__xf(spu2_v v)
{
    /* exponent 255 -> +-FLT_MAX: negative patterns above 0xFF7FFFFF by an unsigned min,
     * positive patterns above 0x7F7FFFFF by a signed min */
    v = __builtin_elementwise_min(v, SPU2_SPLAT(0xFF7FFFFFu));
    return (spu2_f32)__builtin_elementwise_min((spu2_s32)v, (spu2_s32)SPU2_SPLAT(0x7F7FFFFF));
}
/* The arithmetic and compare instructions take a mask k: bit i set = operand i may hold an
 * exponent-255 pattern and is clamped. The translator clears a bit when the operand is the result
 * of float arithmetic: with finite operands and rounding toward zero (the mode all SPU code runs
 * in) an overflow gives +-FLT_MAX, never Inf, and no NaN can arise, so that clamp changes nothing. */
#define SPU2__XK(k, i, v) (((k) >> (i)) & 1 ? spu2__xf(v) : (spu2_f32)(v))
SPU2_SEM void spu2_op_fa(spu2_v* t, const spu2_v* a, const spu2_v* b, uint32_t k) { *t = (spu2_v)(SPU2__XK(k, 0, *a) + SPU2__XK(k, 1, *b)); }
SPU2_SEM void spu2_op_fs(spu2_v* t, const spu2_v* a, const spu2_v* b, uint32_t k) { *t = (spu2_v)(SPU2__XK(k, 0, *a) - SPU2__XK(k, 1, *b)); }
SPU2_SEM void spu2_op_fm(spu2_v* t, const spu2_v* a, const spu2_v* b, uint32_t k) { *t = (spu2_v)(SPU2__XK(k, 0, *a) * SPU2__XK(k, 1, *b)); }
/* Fused multiply-add, one rounding. Through the target intrinsic (or fmaf per lane without FMA
 * hardware) and not __builtin_elementwise_fma: that one ignores -frounding-math, so the compiler
 * would fold it on constants with round-to-nearest. */
static inline __attribute__((always_inline)) spu2_f32 spu2__fma(spu2_f32 x, spu2_f32 y, spu2_f32 z)
{
#if defined(__FMA__)
    return (spu2_f32)_mm_fmadd_ps((__m128)x, (__m128)y, (__m128)z);
#else
    spu2_f32 r;
    for (int i = 0; i < 4; i++) r[i] = __builtin_fmaf(x[i], y[i], z[i]);
    return r;
#endif
}
SPU2_SEM void spu2_op_fma(spu2_v* t, const spu2_v* a, const spu2_v* b, const spu2_v* c, uint32_t k)
{ *t = (spu2_v)spu2__fma(SPU2__XK(k, 0, *a), SPU2__XK(k, 1, *b), SPU2__XK(k, 2, *c)); }
SPU2_SEM void spu2_op_fms(spu2_v* t, const spu2_v* a, const spu2_v* b, const spu2_v* c, uint32_t k)
{ *t = (spu2_v)spu2__fma(SPU2__XK(k, 0, *a), SPU2__XK(k, 1, *b), -SPU2__XK(k, 2, *c)); }
SPU2_SEM void spu2_op_fnms(spu2_v* t, const spu2_v* a, const spu2_v* b, const spu2_v* c, uint32_t k)
{ *t = (spu2_v)spu2__fma(SPU2__XK(k, 0, *a), -SPU2__XK(k, 1, *b), SPU2__XK(k, 2, *c)); }
SPU2_SEM void spu2_op_fceq(spu2_v* t, const spu2_v* a, const spu2_v* b, uint32_t k)  { *t = (spu2_v)(SPU2__XK(k, 0, *a) == SPU2__XK(k, 1, *b)); }
SPU2_SEM void spu2_op_fcgt(spu2_v* t, const spu2_v* a, const spu2_v* b, uint32_t k)  { *t = (spu2_v)(SPU2__XK(k, 0, *a) > SPU2__XK(k, 1, *b)); }
SPU2_SEM void spu2_op_fcmeq(spu2_v* t, const spu2_v* a, const spu2_v* b, uint32_t k)
{ *t = (spu2_v)((spu2_f32)((spu2_v)SPU2__XK(k, 0, *a) & 0x7FFFFFFFu) == (spu2_f32)((spu2_v)SPU2__XK(k, 1, *b) & 0x7FFFFFFFu)); }
SPU2_SEM void spu2_op_fcmgt(spu2_v* t, const spu2_v* a, const spu2_v* b, uint32_t k)
{ *t = (spu2_v)((spu2_f32)((spu2_v)SPU2__XK(k, 0, *a) & 0x7FFFFFFFu) > (spu2_f32)((spu2_v)SPU2__XK(k, 1, *b) & 0x7FFFFFFFu)); }

static inline __attribute__((always_inline)) double spu2__p2(int e) { uint64_t u = (uint64_t)(1023 + e) << 52; double d; memcpy(&d, &u, 8); return d; }
/* Conversions go through double, two lanes at a time, so the scale by a power of two and the
 * clamp are exact; the float results are rounded by the conversion (toward zero, as the SPU does). */
SPU2_SEM void spu2_op_cflts(spu2_v* t, const spu2_v* a, int32_t i8)
{
    const __m128d f = _mm_set1_pd(spu2__p2(173 - (i8 & 0xFF)));
    const __m128 x = (__m128)spu2__xf(*a);
    __m128d lo = _mm_mul_pd(_mm_cvtps_pd(x), f), hi = _mm_mul_pd(_mm_cvtps_pd(_mm_movehl_ps(x, x)), f);
    const __m128d mx = _mm_set1_pd(2147483647.0), mn = _mm_set1_pd(-2147483648.0);
    lo = _mm_max_pd(_mm_min_pd(lo, mx), mn); hi = _mm_max_pd(_mm_min_pd(hi, mx), mn);
    *t = (spu2_v)_mm_unpacklo_epi64(_mm_cvttpd_epi32(lo), _mm_cvttpd_epi32(hi));
}
static inline __attribute__((always_inline)) __m128i spu2__d2u(__m128d v)
{
    const __m128d two31 = _mm_set1_pd(2147483648.0);
    v = _mm_min_pd(_mm_max_pd(v, _mm_setzero_pd()), _mm_set1_pd(4294967295.0));
    const __m128d big = _mm_cmpge_pd(v, two31);
    const __m128i i = _mm_cvttpd_epi32(_mm_sub_pd(v, _mm_and_pd(big, two31)));
    const __m128i m = _mm_shuffle_epi32(_mm_castpd_si128(big), _MM_SHUFFLE(3, 3, 2, 0));
    return _mm_xor_si128(i, _mm_and_si128(m, _mm_set_epi32(0, 0, (int)0x80000000u, (int)0x80000000u)));
}
SPU2_SEM void spu2_op_cfltu(spu2_v* t, const spu2_v* a, int32_t i8)
{
    const __m128d f = _mm_set1_pd(spu2__p2(173 - (i8 & 0xFF)));
    const __m128 x = (__m128)spu2__xf(*a);
    *t = (spu2_v)_mm_unpacklo_epi64(spu2__d2u(_mm_mul_pd(_mm_cvtps_pd(x), f)),
                                    spu2__d2u(_mm_mul_pd(_mm_cvtps_pd(_mm_movehl_ps(x, x)), f)));
}
SPU2_SEM void spu2_op_csflt(spu2_v* t, const spu2_v* a, int32_t i8)
{
    const __m128d f = _mm_set1_pd(spu2__p2((i8 & 0xFF) - 155));
    const __m128i x = (__m128i)*a;
    const __m128 lo = _mm_cvtpd_ps(_mm_mul_pd(_mm_cvtepi32_pd(x), f));
    const __m128 hi = _mm_cvtpd_ps(_mm_mul_pd(_mm_cvtepi32_pd(_mm_unpackhi_epi64(x, x)), f));
    *t = (spu2_v)_mm_movelh_ps(lo, hi);
}
static inline __attribute__((always_inline)) __m128d spu2__u2d(__m128i x)   /* low two lanes, unsigned */
{
    const __m128d d = _mm_cvtepi32_pd(x);
    return _mm_add_pd(d, _mm_and_pd(_mm_cmplt_pd(d, _mm_setzero_pd()), _mm_set1_pd(4294967296.0)));
}
SPU2_SEM void spu2_op_cuflt(spu2_v* t, const spu2_v* a, int32_t i8)
{
    const __m128d f = _mm_set1_pd(spu2__p2((i8 & 0xFF) - 155));
    const __m128i x = (__m128i)*a;
    const __m128 lo = _mm_cvtpd_ps(_mm_mul_pd(spu2__u2d(x), f));
    const __m128 hi = _mm_cvtpd_ps(_mm_mul_pd(spu2__u2d(_mm_unpackhi_epi64(x, x)), f));
    *t = (spu2_v)_mm_movelh_ps(lo, hi);
}

/* Reciprocal and reciprocal-square-root estimates: the hardware's table results (base in the
 * high bits, step in the low 10), and fi, the interpolation that follows them. */
static const uint32_t spu2__frest_lut[32] = {
    0x7FFBE0, 0x7F87A6, 0x70EF72, 0x708B40, 0x638B12, 0x633AEA, 0x5792C4, 0x574AA0,
    0x4CCA7E, 0x4C9262, 0x430A44, 0x42D62A, 0x3A2E12, 0x39FDFA, 0x3215E4, 0x31F1D2,
    0x2AA9BE, 0x2A85AC, 0x23D59A, 0x23BD8E, 0x1D8576, 0x1D8576, 0x17AD5A, 0x17AD5A,
    0x124543, 0x124543, 0x0D392D, 0x0D392D, 0x08851A, 0x08851A, 0x041D07, 0x041D07
};
static const uint32_t spu2__frsqest_lut[64] = {
    0x350160, 0x34E954, 0x2F993D, 0x2F993D, 0x2AA523, 0x2AA523, 0x26190D, 0x26190D,
    0x21E4F9, 0x21E4F9, 0x1E00E9, 0x1E00E9, 0x1A5CD9, 0x1A5CD9, 0x16F8CB, 0x16F8CB,
    0x13CCC0, 0x13CCC0, 0x10CCB3, 0x10CCB3, 0x0E00AA, 0x0E00AA, 0x0B58A1, 0x0B58A1,
    0x08D498, 0x08D498, 0x067491, 0x067491, 0x043089, 0x043089, 0x020C83, 0x020C83,
    0x7FFDF4, 0x7FD1DE, 0x7859C8, 0x783DBA, 0x71559C, 0x71559C, 0x6AE57C, 0x6AE57C,
    0x64F561, 0x64F561, 0x5F7149, 0x5F7149, 0x5A4D33, 0x5A4D33, 0x55811F, 0x55811F,
    0x51050F, 0x51050F, 0x4CC8FE, 0x4CC8FE, 0x48D0F0, 0x48D0F0, 0x4510E4, 0x4510E4,
    0x4180D7, 0x4180D7, 0x3E24CC, 0x3E24CC, 0x3AF4C3, 0x3AF4C3, 0x37E8BA, 0x37E8BA
};
SPU2_SEM void spu2_op_frest(spu2_v* t, const spu2_v* a)
{
    spu2_v v = *a, r;
    for (int i = 0; i < 4; i++) {
        uint32_t bits = v[i], sign = bits & 0x80000000u, exp = (bits >> 23) & 0xFFu;
        if (exp == 0u) r[i] = sign | 0x7FFFFFFFu;
        else r[i] = sign | ((exp >= 253u ? 0u : 253u - exp) << 23) | (spu2__frest_lut[(bits >> 18) & 0x1Fu] & 0x7FFFFFu);
    }
    *t = r;
}
SPU2_SEM void spu2_op_frsqest(spu2_v* t, const spu2_v* a)
{
    spu2_v v = *a, r;
    for (int i = 0; i < 4; i++) {
        uint32_t bits = v[i], exp = (bits >> 23) & 0xFFu;
        uint32_t rexp = (exp == 0u) ? 0xFFu : (190u - (exp + 1u) / 2u);
        r[i] = (rexp << 23) | (spu2__frsqest_lut[(bits >> 18) & 0x3Fu] & 0x7FFFFFu);
    }
    *t = r;
}
SPU2_SEM void spu2_op_fi(spu2_v* t, const spu2_v* a, const spu2_v* b)
{
    spu2_v va = *a, vb = *b, r;
    for (int i = 0; i < 4; i++) {
        uint32_t rb = vb[i], exp = (rb >> 23) & 0xFFu, base_bits = rb & 0xFFFFFC00u, o;
        float base, step, y, res;
        memcpy(&base, &base_bits, 4);
        step = (float)((double)(rb & 0x3FFu) * spu2__p2((int)exp - 140));
        if (base < 0.0f) step = -step;
        y = (float)(va[i] & 0x7FFFFu) * 0x1p-19f;
        res = __builtin_fmaf(-step, y, base);            /* base - step*y, one rounding */
        memcpy(&o, &res, 4); r[i] = o;
    }
    *t = r;
}

/* ---- double precision ----
 * dfa, dfs, dfm and the multiply-add family round to nearest and keep denormals, unlike everything
 * else here. They are NOT in this file: switching MXCSR around an inlined operation is unsafe,
 * because the compiler may move a neighbouring float operation across the switch. They are
 * calls to spu2_rt_dp (rt/spu2_dp.c), compiled with strict float semantics and never inlined.
 * The compares and the two conversions below run in the ambient SPU mode, as in the old port. */
SPU2_SEM void spu2_op_dfceq(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = (spu2_v)((spu2_f64)*a == (spu2_f64)*b); }
SPU2_SEM void spu2_op_dfcgt(spu2_v* t, const spu2_v* a, const spu2_v* b)  { *t = (spu2_v)((spu2_f64)*a > (spu2_f64)*b); }
SPU2_SEM void spu2_op_dfcmeq(spu2_v* t, const spu2_v* a, const spu2_v* b)
{ const spu2_u64 m = { 0x7FFFFFFFFFFFFFFFull, 0x7FFFFFFFFFFFFFFFull }; *t = (spu2_v)((spu2_f64)((spu2_u64)*a & m) == (spu2_f64)((spu2_u64)*b & m)); }
SPU2_SEM void spu2_op_dfcmgt(spu2_v* t, const spu2_v* a, const spu2_v* b)
{ const spu2_u64 m = { 0x7FFFFFFFFFFFFFFFull, 0x7FFFFFFFFFFFFFFFull }; *t = (spu2_v)((spu2_f64)((spu2_u64)*a & m) > (spu2_f64)((spu2_u64)*b & m)); }
/* fesd: guest words 0 and 2 (host float lanes 3 and 1) widen to the two doubles */
SPU2_SEM void spu2_op_fesd(spu2_v* t, const spu2_v* a)
{ spu2_f32 f = (spu2_f32)*a; *t = (spu2_v)(spu2_f64){ (double)f[1], (double)f[3] }; }
/* frds: the two doubles narrow into guest words 0 and 2, words 1 and 3 become zero */
SPU2_SEM void spu2_op_frds(spu2_v* t, const spu2_v* a)
{ spu2_f64 d = (spu2_f64)*a; *t = (spu2_v)(spu2_f32){ 0.0f, (float)d[0], 0.0f, (float)d[1] }; }

#endif /* SPU2_SEM_H */
