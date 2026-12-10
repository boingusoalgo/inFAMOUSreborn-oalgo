/* ppu_diff.c -- run an old generated function and its new translation from the same state and
 * compare everything they do.
 *
 * Both run against this file instead of the port's runtime:
 *   - guest memory is a 4 GB mapping; loads take the inline fast path, every store is forced
 *     through the slow-path functions, which record it (address, size, value) and apply it;
 *   - calls (direct, indirect, syscalls) and jumps to other functions go to hooks that record
 *     the register context and then overwrite registers with new values;
 *   - where the translator has a summary of the called function (which registers it may read or
 *     write, which it may change), the new code keeps the other registers to itself over the call.
 *     The hook then records only the registers the callee may look at and overwrites only the
 *     ones it may change, on both sides. The summary of the tested function itself is checked
 *     against the old code: registers it is said not to change must come back as they went in,
 *     and other values in registers it is said not to touch must not change anything it does.
 * After a run the stores are undone, so the second run starts from identical memory. The two
 * runs must produce the same sequence of events and the same final context.
 *
 * usage: ppu_diff [-n iterations] [-s seed] [-f hexaddr] [-N (allow NaN inputs)] [-v]
 */
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <unistd.h>
#include "ppu2.h"

typedef struct { uint32_t addr; ppu2_fn oldf; ppu2_fn newf; } p2t_test;
extern const p2t_test p2t_tests[];
extern const unsigned p2t_test_count;
/* register sets: bits 0-31 r0-r31, 32-63 f0-f31 in [0]; v0-v31, then cr0-cr7, xer, lr, ctr in [1] */
typedef struct { uint32_t addr; uint64_t acc[2], chg[2]; } p2t_summary;
extern const p2t_summary p2t_summaries[];           /* sorted by address */
extern const unsigned p2t_summary_count;
#define M_CR(i) (1ull << (32 + (i)))
#define M_XER (1ull << 40)
#define M_LR  (1ull << 41)
#define M_CTR (1ull << 42)
static const p2t_summary sum_all = {0, {~0ull, ~0ull}, {~0ull, ~0ull}};
static const p2t_summary* summary(uint32_t addr) {
    unsigned lo = 0, hi = p2t_summary_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (p2t_summaries[mid].addr < addr) lo = mid + 1; else hi = mid;
    }
    return lo < p2t_summary_count && p2t_summaries[lo].addr == addr ? &p2t_summaries[lo] : &sum_all;
}
static uint32_t cr_mask(const uint64_t* m) {
    uint32_t f = 0;
    for (int i = 0; i < 8; i++) if (m[1] & M_CR(i)) f |= 0xFu << (28 - 4 * i);
    return f;
}

/* ---- what the generated code links against ---- */
uint8_t* vm_base;
uint64_t g_ppu_ld_lim = 1ull << 32, g_ppu_ld32_lim = 1ull << 32;
uint64_t g_ppu_st_lim2 = 0, g_ppu_st32_lim2 = 0, g_ppu_vst_lim2 = 0;      /* every store is slow */
unsigned char s_coh_bitmap[1 << 22];
unsigned char g_v243a_stflag[1u << 25];
uint32_t ppu_vm_size, ppu_hle_inject_base, g_null_sweep_hi, g_barrier_sync_watch;
int g_vm_fast_inline;
volatile int s_coh_armed;
__thread void (*g_trampoline_fn)(void*);

#define ARENA   0x10000000u
#define ARENA_N 0x00100000u
#define STACK   0x30000000u
#define STACK_N 0x00100000u

static uint64_t rng_s;
static uint64_t rnd(void) {
    uint64_t z = (rng_s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
static int allow_nan;

/* ---- event log and undo log ---- */
static uint64_t ev_hash;
static unsigned ev_count;
static int verbose;
static sigjmp_buf bail;
static volatile int running;
#define EV_MAX 20000
typedef struct { uint64_t tag, a, b; } ev_t;
static ev_t* rec[2];                 /* -v: the events of the old and the new run */
static int rec_side = -1;
static void ev(uint64_t tag, uint64_t a, uint64_t b) {
    if (rec_side >= 0 && ev_count < EV_MAX) { ev_t e = {tag, a, b}; rec[rec_side][ev_count] = e; }
    ev_hash = (ev_hash ^ tag) * 0x100000001B3ull;
    ev_hash = (ev_hash ^ a) * 0x100000001B3ull;
    ev_hash = (ev_hash ^ b) * 0x100000001B3ull;
    if (verbose == 2) printf("    ev%u %c %llx %llx\n", ev_count, (int)tag, (unsigned long long)a, (unsigned long long)b);
    if (++ev_count > EV_MAX) siglongjmp(bail, 2);
}
typedef struct { uint32_t addr, n; uint8_t old[128]; } undo_t;
static undo_t* undo;
static unsigned undo_n;
#define UNDO_MAX (EV_MAX + 8)
static void wr(uint32_t addr, const void* p, uint32_t n) {
    undo_t* u = &undo[undo_n++];
    u->addr = addr; u->n = n;
    memcpy(u->old, vm_base + addr, n);
    memcpy(vm_base + addr, p, n);
}
static void undo_all(void) {
    while (undo_n) { undo_t* u = &undo[--undo_n]; memcpy(vm_base + u->addr, u->old, u->n); }
}

uint8_t  vm_read8 (uint64_t a) { return vm_base[(uint32_t)a]; }
uint16_t vm_read16(uint64_t a) { uint16_t v; memcpy(&v, vm_base + (uint32_t)a, 2); return __builtin_bswap16(v); }
uint32_t vm_read32(uint64_t a) { uint32_t v; memcpy(&v, vm_base + (uint32_t)a, 4); return __builtin_bswap32(v); }
uint64_t vm_read64(uint64_t a) { uint64_t v; memcpy(&v, vm_base + (uint32_t)a, 8); return __builtin_bswap64(v); }
void vm_write8 (uint64_t a, uint8_t v)  { ev('b', a, v); wr((uint32_t)a, &v, 1); }
void vm_write16(uint64_t a, uint16_t v) { ev('h', a, v); v = __builtin_bswap16(v); wr((uint32_t)a, &v, 2); }
void vm_write32(uint64_t a, uint32_t v) { ev('w', a, v); v = __builtin_bswap32(v); wr((uint32_t)a, &v, 4); }
void vm_write64(uint64_t a, uint64_t v) { ev('d', a, v); v = __builtin_bswap64(v); wr((uint32_t)a, &v, 8); }
void ppu_stvx16(uint32_t ea, const void* src) {
    uint64_t q[2]; memcpy(q, src, 16);
    ev('v', ea & ~15u, q[0]); ev('V', 0, q[1]);
    wr(ea & ~15u, src, 16);
}
__attribute__((preserve_most)) uint8_t  ppu_slow_r8 (uint64_t a) { return vm_read8(a); }
__attribute__((preserve_most)) uint16_t ppu_slow_r16(uint64_t a) { return vm_read16(a); }
__attribute__((preserve_most)) uint32_t ppu_slow_r32(uint64_t a) { return vm_read32(a); }
__attribute__((preserve_most)) uint64_t ppu_slow_r64(uint64_t a) { return vm_read64(a); }
__attribute__((preserve_most)) void ppu_slow_w8 (uint64_t a, uint8_t v)  { vm_write8(a, v); }
__attribute__((preserve_most)) void ppu_slow_w16(uint64_t a, uint16_t v) { vm_write16(a, v); }
__attribute__((preserve_most)) void ppu_slow_w32(uint64_t a, uint32_t v) { vm_write32(a, v); }
__attribute__((preserve_most)) void ppu_slow_w64(uint64_t a, uint64_t v) { vm_write64(a, v); }
__attribute__((preserve_most)) void ppu_slow_stvx16(uint32_t ea, const void* src) { ppu_stvx16(ea, src); }
int ppu_stwcx32(uint64_t a, uint32_t expected, uint32_t val) {
    ev('c', a, ((uint64_t)expected << 32) | val);
    if (vm_read32(a) != expected) return 0;
    val = __builtin_bswap32(val); wr((uint32_t)a, &val, 4); return 1;
}
int ppu_stdcx64(uint64_t a, uint64_t expected, uint64_t val) {
    ev('C', a, expected); ev('C', a, val);
    if (vm_read64(a) != expected) return 0;
    val = __builtin_bswap64(val); wr((uint32_t)a, &val, 8); return 1;
}
void ppu_dcbz128(uint32_t ea) { static const uint8_t z[128]; ev('z', ea, 0); wr(ea, z, 128); }
static uint64_t tb;
uint64_t ppu_timebase_now(void) { return tb += 0x1234567; }

/* ---- values ---- */
static uint32_t rnd_float_bits(void) {
    float f;
    switch (rnd() % 12) {
    case 0: f = 0.0f; break;
    case 1: f = -0.0f; break;
    case 2: f = 1.0f; break;
    case 3: f = (float)(int)(rnd() % 2001) - 1000.0f; break;
    case 4: f = 1e30f; break;
    case 5: f = -1e-30f; break;
    case 6: f = 3.0e9f; break;
    case 7: f = -3.0e9f; break;
    default: f = ((float)(int)(rnd() % 2000001) - 1000000.0f) / 1024.0f; break;
    }
    uint32_t b; memcpy(&b, &f, 4);
    if (allow_nan && rnd() % 16 == 0) b = (rnd() & 1) ? 0x7FC00000u | (rnd() & 0xFFFF) : 0x7F800001u | (uint32_t)(rnd() & 0x3FFFFF) | ((rnd() & 1) << 31);
    if (allow_nan && rnd() % 16 == 0) b = (rnd() & 1) ? 0x7F800000u : 0xFF800000u;
    return b;
}
static uint32_t no_nan32(uint32_t w) {
    if (!allow_nan && (w & 0x7F800000u) == 0x7F800000u) w &= ~0x00800000u;
    return w;
}
static uint64_t rnd_word(void) {
    switch (rnd() % 16) {
    case 0: case 1: case 2: return ARENA + ((rnd() % (ARENA_N - 0x2000)) & ~15ull) + 0x1000;
    case 3: case 4: return ARENA + ((rnd() % (ARENA_N - 0x2000)) & ~3ull) + 0x1000;
    case 5: return ARENA + (rnd() % (ARENA_N - 0x2000)) + 0x1000;
    case 6: case 7: case 8: return rnd() % 41;
    case 9: return (uint64_t)-(int64_t)(rnd() % 41);
    case 10: return (uint32_t)rnd();
    case 11: return rnd();
    case 12: return rnd_float_bits();
    case 13: return 0;
    case 14: return 1ull << (rnd() % 40);
    default: return (uint32_t)-(int32_t)(rnd() % 41);
    }
}
static double rnd_double(void) {
    double d;
    uint32_t fb = rnd_float_bits(); float f; memcpy(&f, &fb, 4);
    switch (rnd() % 8) {
    case 0: { uint64_t b = rnd_word(); memcpy(&d, &b, 8);              /* integer bits, as after fctiwz */
              if (!allow_nan && (b & 0x7FF0000000000000ull) == 0x7FF0000000000000ull) d = 0; break; }
    case 1: d = (double)f * 1.0000001; break;
    case 2: if (allow_nan) { uint64_t b = 0x7FF0000000000001ull | (rnd() & 0x000FFFFFFFFFFFFFull) | ((rnd() & 1) << 63); memcpy(&d, &b, 8); break; }
            /* fall through */
    default: d = (double)f; break;
    }
    return d;
}
static void rnd_vr(ppu2_vr* v) {
    int kind = (int)(rnd() % 8);
    for (int i = 0; i < 4; i++) {
        uint32_t w = kind < 5 ? rnd_float_bits() : kind < 7 ? no_nan32((uint32_t)rnd_word()) : no_nan32((uint32_t)rnd());
        v->w[i] = __builtin_bswap32(w);
    }
}
static void fill(uint32_t base, uint32_t n) {
    for (uint32_t i = 0; i < n; i += 4) {
        uint32_t w = no_nan32((uint32_t)rnd_word());
        w = __builtin_bswap32(w);
        memcpy(vm_base + base + i, &w, 4);
    }
}
static void rnd_ctx(ppu2_context* c) {
    memset(c, 0, sizeof *c);
    for (int i = 0; i < 32; i++) c->gpr[i] = rnd_word();
    c->gpr[1] = STACK + 0x80000 + ((rnd() % 0x1000) & ~15ull);
    for (int i = 0; i < 32; i++) c->fpr[i] = rnd_double();
    for (int i = 0; i < 32; i++) rnd_vr(&c->vr[i]);
    c->cr = (uint32_t)rnd(); c->xer = (uint32_t)rnd() & 0xE000007Fu;
    c->lr = rnd_word(); c->ctr = rnd() % 3 ? rnd() % 20 : rnd_word();
    c->fpscr = (uint32_t)rnd(); c->reserve_addr = rnd() & 1 ? rnd_word() : 0; c->reserve_value = rnd_word();
}

/* ---- hooks ---- */
static uint64_t ctx_hash_of(const ppu2_context* c, const uint64_t* m) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (int i = 0; i < 32; i++) if ((m[0] >> i) & 1) h = (h ^ c->gpr[i]) * 0x100000001B3ull;
    for (int i = 0; i < 32; i++) if ((m[0] >> (32 + i)) & 1) { uint64_t x; memcpy(&x, &c->fpr[i], 8); h = (h ^ x) * 0x100000001B3ull; }
    for (int i = 0; i < 32; i++) if ((m[1] >> i) & 1) { h = (h ^ c->vr[i].d[0]) * 0x100000001B3ull; h = (h ^ c->vr[i].d[1]) * 0x100000001B3ull; }
    h = (h ^ (c->cr & cr_mask(m))) * 0x100000001B3ull;
    if (m[1] & M_LR) h = (h ^ c->lr) * 0x100000001B3ull;
    if (m[1] & M_CTR) h = (h ^ c->ctr) * 0x100000001B3ull;
    if (m[1] & M_XER) h = (h ^ c->xer) * 0x100000001B3ull;
    return h;
}
static uint64_t ctx_hash(const ppu2_context* c) { return ctx_hash_of(c, sum_all.acc); }
static ppu2_context* dbg_ctx[2];
static int dbg_side, dbg_at = -1;
/* the context as it is recorded at event dbg_at: only the registers that count there */
static void dbg_keep(const ppu2_context* c, const uint64_t* m) {
    ppu2_context* d = dbg_ctx[dbg_side];
    memset(d, 0, sizeof *d);
    for (int i = 0; i < 32; i++) if ((m[0] >> i) & 1) d->gpr[i] = c->gpr[i];
    for (int i = 0; i < 32; i++) if ((m[0] >> (32 + i)) & 1) d->fpr[i] = c->fpr[i];
    for (int i = 0; i < 32; i++) if ((m[1] >> i) & 1) d->vr[i] = c->vr[i];
    d->cr = c->cr & cr_mask(m);
    if (m[1] & M_LR) d->lr = c->lr;
    if (m[1] & M_CTR) d->ctr = c->ctr;
    if (m[1] & M_XER) d->xer = c->xer;
}
/* overwrite registers out of the set m (what a callee may change) */
static void scramble(ppu2_context* c, const uint64_t* m) {
    uint64_t pick = rnd() & m[0];
    for (int i = 0; i < 32; i++) {
        if (i == 1 && (rnd() % 10)) continue;
        if ((pick >> i) & 1) c->gpr[i] = rnd_word();
    }
    pick = rnd();
    uint64_t pf = pick & (m[0] >> 32), pv = (pick >> 32) & m[1];
    for (int i = 0; i < 32; i++) if ((pf >> i) & 1) c->fpr[i] = rnd_double();
    for (int i = 0; i < 32; i++) if ((pv >> i) & 1) rnd_vr(&c->vr[i]);
    uint32_t fm = cr_mask(m);
    if (rnd() & 1) c->cr = (c->cr & ~fm) | ((uint32_t)rnd() & fm);
    if ((rnd() & 1) && (m[1] & M_XER)) c->xer = (uint32_t)rnd() & 0xE000007Fu;
    if ((rnd() & 1) && (m[1] & M_LR)) c->lr = rnd_word();
    if ((rnd() & 1) && (m[1] & M_CTR)) c->ctr = rnd_word();
}
static void hook(int tag, uint64_t what, ppu2_context* c, const p2t_summary* s) {
    ev(tag, what, ctx_hash_of(c, s->acc));
    if (dbg_at == (int)ev_count) dbg_keep(c, s->acc);
    scramble(c, s->chg);
}
void p2t_call(ppu2_context* c, uint32_t target) { hook('L', target, c, summary(target)); }
/* Leaving to another function: the whole context is right here and is compared at the end of the
   run anyway; the event records the registers the tested function may touch, so that a run from
   other values in the remaining registers gives the same events. */
static const uint64_t* tail_mask = sum_all.acc;
static int stepped;
void p2t_tail(ppu2_context* c, uint32_t target) { ev('T', target, ctx_hash_of(c, tail_mask)); if (dbg_at == (int)ev_count) memcpy(dbg_ctx[dbg_side], c, sizeof *c); }
static uint32_t step_addr, step_prev, dbg_step;
void p2t_step(ppu2_context* c, uint32_t addr) {
    stepped = 1;
    ev('s', addr, ctx_hash(c));
    if (dbg_at == (int)ev_count) { memcpy(dbg_ctx[dbg_side], c, sizeof *c); dbg_step = step_addr; }
    step_addr = addr;
}
void ps3_indirect_call(ppu2_context* c) { hook('I', c->ctr, c, &sum_all); }
void lv2_syscall(ppu2_context* c) { hook('S', c->gpr[11], c, &sum_all); }
void ps3_hle_call(unsigned nid, ppu2_context* c) { hook('H', nid, c, &sum_all); }

static void on_alarm(int sig) { (void)sig; if (running) siglongjmp(bail, 1); }

/* returns 0 finished, 1 timeout, 2 too many events */
static int run(ppu2_fn fn, ppu2_context* c, const ppu2_context* init, uint64_t seed) {
    struct itimerval tv = {{0, 0}, {0, 20000}}, off = {{0, 0}, {0, 0}};
    memcpy(c, init, sizeof *c);
    rng_s = seed ^ 0x5DEECE66Dull; ev_hash = 0; ev_count = 0; tb = 0;
    int r = sigsetjmp(bail, 1);
    if (r == 0) {
        running = 1;
        setitimer(ITIMER_REAL, &tv, 0);
        fn(c);
    }
    running = 0;
    setitimer(ITIMER_REAL, &off, 0);
    undo_all();
    return r;
}

static const char* first_diff(const ppu2_context* a, const ppu2_context* b, char* buf) {
    for (int i = 0; i < 32; i++) if (a->gpr[i] != b->gpr[i]) { sprintf(buf, "r%d old %016llx new %016llx", i, (unsigned long long)a->gpr[i], (unsigned long long)b->gpr[i]); return buf; }
    for (int i = 0; i < 32; i++) if (memcmp(&a->fpr[i], &b->fpr[i], 8)) { uint64_t x, y; memcpy(&x, &a->fpr[i], 8); memcpy(&y, &b->fpr[i], 8); sprintf(buf, "f%d old %016llx new %016llx", i, (unsigned long long)x, (unsigned long long)y); return buf; }
    for (int i = 0; i < 32; i++) if (memcmp(&a->vr[i], &b->vr[i], 16)) {
        sprintf(buf, "v%d old %08x %08x %08x %08x new %08x %08x %08x %08x", i,
                __builtin_bswap32(a->vr[i].w[0]), __builtin_bswap32(a->vr[i].w[1]), __builtin_bswap32(a->vr[i].w[2]), __builtin_bswap32(a->vr[i].w[3]),
                __builtin_bswap32(b->vr[i].w[0]), __builtin_bswap32(b->vr[i].w[1]), __builtin_bswap32(b->vr[i].w[2]), __builtin_bswap32(b->vr[i].w[3])); return buf; }
    if (a->cr != b->cr) { sprintf(buf, "cr old %08x new %08x", a->cr, b->cr); return buf; }
    if (a->lr != b->lr) { sprintf(buf, "lr old %llx new %llx", (unsigned long long)a->lr, (unsigned long long)b->lr); return buf; }
    if (a->ctr != b->ctr) { sprintf(buf, "ctr old %llx new %llx", (unsigned long long)a->ctr, (unsigned long long)b->ctr); return buf; }
    if (a->xer != b->xer) { sprintf(buf, "xer old %08x new %08x", a->xer, b->xer); return buf; }
    if (a->reserve_addr != b->reserve_addr || a->reserve_value != b->reserve_value) { sprintf(buf, "reservation"); return buf; }
    return 0;
}

/* Give the registers outside the set m other values. */
static void perturb(ppu2_context* c, const uint64_t* m) {
    for (int i = 0; i < 32; i++) if (!((m[0] >> i) & 1)) c->gpr[i] = rnd_word();
    for (int i = 0; i < 32; i++) if (!((m[0] >> (32 + i)) & 1)) c->fpr[i] = rnd_double();
    for (int i = 0; i < 32; i++) if (!((m[1] >> i) & 1)) rnd_vr(&c->vr[i]);
    uint32_t fm = cr_mask(m);
    c->cr = (c->cr & fm) | ((uint32_t)rnd() & ~fm);
    if (!(m[1] & M_XER)) c->xer = (uint32_t)rnd() & 0xE000007Fu;
    if (!(m[1] & M_LR)) c->lr = rnd_word();
    if (!(m[1] & M_CTR)) c->ctr = rnd_word();
}
/* a with the registers outside m taken from b */
static void merge(ppu2_context* a, const ppu2_context* b, const uint64_t* m) {
    for (int i = 0; i < 32; i++) if (!((m[0] >> i) & 1)) a->gpr[i] = b->gpr[i];
    for (int i = 0; i < 32; i++) if (!((m[0] >> (32 + i)) & 1)) a->fpr[i] = b->fpr[i];
    for (int i = 0; i < 32; i++) if (!((m[1] >> i) & 1)) a->vr[i] = b->vr[i];
    uint32_t fm = cr_mask(m);
    a->cr = (a->cr & fm) | (b->cr & ~fm);
    if (!(m[1] & M_XER)) a->xer = b->xer;
    if (!(m[1] & M_LR)) a->lr = b->lr;
    if (!(m[1] & M_CTR)) a->ctr = b->ctr;
}

int main(int argc, char** argv) {
    unsigned iters = 16; uint64_t seed = 1; uint32_t only = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-n")) iters = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "-s")) seed = strtoull(argv[++i], 0, 0);
        else if (!strcmp(argv[i], "-f")) only = (uint32_t)strtoul(argv[++i], 0, 16);
        else if (!strcmp(argv[i], "-N")) allow_nan = 1;
        else if (!strcmp(argv[i], "-v")) verbose++;
    }
    vm_base = mmap(0, (1ull << 32) + 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (vm_base == MAP_FAILED) { perror("mmap"); return 2; }
    undo = malloc(sizeof(undo_t) * UNDO_MAX);
    rec[0] = malloc(sizeof(ev_t) * EV_MAX); rec[1] = malloc(sizeof(ev_t) * EV_MAX);
    memset(g_v243a_stflag, 7, sizeof g_v243a_stflag);
    rng_s = seed * 77 + 5;
    fill(ARENA, ARENA_N); fill(STACK, STACK_N);
    signal(SIGALRM, on_alarm);
    static ppu2_context init, a, b, da, db;
    unsigned bad = 0, total = 0, timeouts = 0, tested = 0;
    for (unsigned t = 0; t < p2t_test_count; t++) {
        const p2t_test* T = &p2t_tests[t];
        if (only && T->addr != only) continue;
        unsigned to = 0, fbad = 0, done = 0;
        for (unsigned it = 0; it < iters && to < 2 && !fbad; it++) {
            uint64_t s = seed * 1000003ull + T->addr * 31ull + it;
            rng_s = s; rnd_ctx(&init);
            dbg_at = -1;
            const p2t_summary* S = summary(T->addr);
            tail_mask = S->acc; stepped = 0;
            int ra = run(T->oldf, &a, &init, s);
            uint64_t ha = ev_hash; unsigned ca = ev_count;
            int rb = run(T->newf, &b, &init, s);
            uint64_t hb = ev_hash; unsigned cb = ev_count;
            if (ra || rb) {
                /* cut short: the two sides stop at different points, so only count it */
                to++; continue;
            }
            done++;
            char buf[256]; const char* d = 0;
            if (ca != cb || ha != hb) {
                /* find the first event whose context differs */
                sprintf(buf, "events old %u new %u", ca, cb); d = buf;
                if (verbose) {
                    rec_side = 0; run(T->oldf, &a, &init, s); rec_side = 1; run(T->newf, &b, &init, s); rec_side = -1;
                    for (unsigned k = 0; k < (ca < cb ? ca : cb); k++) {
                        ev_t x = rec[0][k], y = rec[1][k];
                        if (x.tag == y.tag && x.a == y.a && x.b == y.b) continue;
                        printf("  first differing event %u: old %c %llx %llx new %c %llx %llx\n", k + 1, (int)x.tag,
                               (unsigned long long)x.a, (unsigned long long)x.b, (int)y.tag, (unsigned long long)y.a, (unsigned long long)y.b);
                        if (!strchr("LTISHs", (int)x.tag) || x.tag != y.tag) break;
                        dbg_at = (int)k + 1; dbg_ctx[0] = &da; dbg_ctx[1] = &db; memset(&da, 0, sizeof da); memset(&db, 0, sizeof db);
                        dbg_side = 0; run(T->oldf, &a, &init, s); dbg_side = 1; run(T->newf, &b, &init, s);
                        char b2[256]; const char* dd = first_diff(&da, &db, b2);
                        if (dd) {
                            printf("  at event %u (after the instruction at %08X): %s\n", k + 1, dbg_step, dd);
                            if (verbose > 2 && k > 0) {       /* the context before that instruction */
                                dbg_at = (int)k; dbg_side = 0; run(T->oldf, &a, &init, s);
                                for (int r = 0; r < 32; r++) printf("    v%-2d %08x %08x %08x %08x   r%-2d %016llx  f%-2d %.17g\n", r,
                                    __builtin_bswap32(da.vr[r].w[0]), __builtin_bswap32(da.vr[r].w[1]), __builtin_bswap32(da.vr[r].w[2]), __builtin_bswap32(da.vr[r].w[3]),
                                    r, (unsigned long long)da.gpr[r], r, da.fpr[r]);
                            }
                        }
                        break;
                    }
                    dbg_at = -1;
                }
            } else d = first_diff(&a, &b, buf);
            if (!d && S != &sum_all && !stepped) {
                /* the summary against the old code. Registers it does not change: */
                static ppu2_context e, init2, a2;
                char b2[200];
                memcpy(&e, &a, sizeof e); merge(&e, &init, S->chg);       /* the result, with the kept ones as they went in */
                const char* dd = first_diff(&e, &a, b2);
                if (dd) { sprintf(buf, "summary: changed a register it is said to keep: %s", dd); d = buf; }
                /* registers it does not touch: other values there change nothing, old or new */
                for (int side = 0; side < 2 && !d; side++) {
                    memcpy(&init2, &init, sizeof init2);
                    rng_s = s ^ 0xABCDEF12345ull; perturb(&init2, S->acc);
                    int r2 = run(side ? T->newf : T->oldf, &a2, &init2, s);
                    if (r2) break;
                    memcpy(&e, &a, sizeof e); merge(&e, &init2, S->acc);
                    if (ev_count != ca || ev_hash != ha) { sprintf(buf, "summary: %s code depends on a register it is said not to touch (events)", side ? "new" : "old"); d = buf; }
                    else if ((dd = first_diff(&e, &a2, b2))) { sprintf(buf, "summary: %s code depends on or writes a register it is said not to touch: %s", side ? "new" : "old", dd); d = buf; }
                }
            }
            if (d) { printf("MISMATCH %08X iter %u seed %llu: %s\n", T->addr, it, (unsigned long long)seed, d); fbad = 1; }
        }
        total++; bad += fbad; timeouts += (to != 0); tested += (done != 0);
        if (verbose && !fbad) printf("ok %08X runs %u cut %u\n", T->addr, done, to);
    }
    printf("RESULT functions %u mismatching %u compared %u cut_short %u\n", total, bad, tested, timeouts);
    return bad ? 1 : 0;
}
