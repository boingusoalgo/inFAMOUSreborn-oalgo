/* ppu_bench.c -- time old generated functions against their new translations.
 *
 * Each function runs alone from made-up register states (pointers into a block of made-up
 * memory, small integers, floats); calls and jumps to other functions go to empty hooks. Guest
 * memory is real: loads and stores take the inline fast paths, as in the game. States on which
 * the old function does not finish quickly are dropped. Both sides run the same states from the
 * same memory image.
 *
 * usage: ppu_bench [-s seed] [-k states per function]
 * prints one line per function:  addr states old_ns new_ns   (ns per call, summed over states)
 */
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <time.h>
#include "ppu2.h"

typedef struct { uint32_t addr; ppu2_fn oldf; ppu2_fn newf; } p2t_test;
extern const p2t_test p2t_tests[];
extern const unsigned p2t_test_count;

uint8_t* vm_base;
uint64_t g_ppu_ld_lim = 1ull << 32, g_ppu_ld32_lim = 1ull << 32;
uint64_t g_ppu_st_lim2 = (1ull << 32) - 0x1000, g_ppu_st32_lim2 = (1ull << 32) - 0x1000, g_ppu_vst_lim2 = (1ull << 32) - 0x1000;
unsigned char s_coh_bitmap[1 << 22];
unsigned char g_v243a_stflag[1u << 25];
uint32_t ppu_vm_size, ppu_hle_inject_base, g_null_sweep_hi, g_barrier_sync_watch;
int g_vm_fast_inline;
volatile int s_coh_armed, g_v243a_sel, g_ab_phase;
__thread void (*g_trampoline_fn)(void*);
void v243a_lean_try(void) {}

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

uint8_t  vm_read8 (uint64_t a) { return vm_base[(uint32_t)a]; }
uint16_t vm_read16(uint64_t a) { uint16_t v; memcpy(&v, vm_base + (uint32_t)a, 2); return __builtin_bswap16(v); }
uint32_t vm_read32(uint64_t a) { uint32_t v; memcpy(&v, vm_base + (uint32_t)a, 4); return __builtin_bswap32(v); }
uint64_t vm_read64(uint64_t a) { uint64_t v; memcpy(&v, vm_base + (uint32_t)a, 8); return __builtin_bswap64(v); }
void vm_write8 (uint64_t a, uint8_t v)  { vm_base[(uint32_t)a] = v; }
void vm_write16(uint64_t a, uint16_t v) { v = __builtin_bswap16(v); memcpy(vm_base + (uint32_t)a, &v, 2); }
void vm_write32(uint64_t a, uint32_t v) { v = __builtin_bswap32(v); memcpy(vm_base + (uint32_t)a, &v, 4); }
void vm_write64(uint64_t a, uint64_t v) { v = __builtin_bswap64(v); memcpy(vm_base + (uint32_t)a, &v, 8); }
void ppu_stvx16(uint32_t ea, const void* src) { memcpy(vm_base + (ea & ~15u), src, 16); }
__attribute__((preserve_most)) uint8_t  ppu_slow_r8 (uint64_t a) { return vm_read8(a); }
__attribute__((preserve_most)) uint16_t ppu_slow_r16(uint64_t a) { return vm_read16(a); }
__attribute__((preserve_most)) uint32_t ppu_slow_r32(uint64_t a) { return vm_read32(a); }
__attribute__((preserve_most)) uint64_t ppu_slow_r64(uint64_t a) { return vm_read64(a); }
__attribute__((preserve_most)) void ppu_slow_w8 (uint64_t a, uint8_t v)  { vm_write8(a, v); }
__attribute__((preserve_most)) void ppu_slow_w16(uint64_t a, uint16_t v) { vm_write16(a, v); }
__attribute__((preserve_most)) void ppu_slow_w32(uint64_t a, uint32_t v) { vm_write32(a, v); }
__attribute__((preserve_most)) void ppu_slow_w64(uint64_t a, uint64_t v) { vm_write64(a, v); }
__attribute__((preserve_most)) void ppu_slow_stvx16(uint32_t ea, const void* src) { ppu_stvx16(ea, src); }
int ppu_stwcx32(uint64_t a, uint32_t expected, uint32_t val) { if (vm_read32(a) != expected) return 0; vm_write32(a, val); return 1; }
int ppu_stdcx64(uint64_t a, uint64_t expected, uint64_t val) { if (vm_read64(a) != expected) return 0; vm_write64(a, val); return 1; }
void ppu_dcbz128(uint32_t ea) { memset(vm_base + ea, 0, 128); }
static uint64_t tb;                                   /* restarted for every call, so a wait loop takes the same turns each time */
uint64_t ppu_timebase_now(void) { return tb += 0x1234567; }

static uint32_t rnd_float_bits(void) {
    float f = ((float)(int)(rnd() % 2000001) - 1000000.0f) / 1024.0f;
    if (rnd() % 8 == 0) f = (float)(int)(rnd() % 3) - 1.0f;
    uint32_t b; memcpy(&b, &f, 4); return b;
}
static uint64_t rnd_word(void) {
    switch (rnd() % 12) {
    case 0: case 1: case 2: case 3: return ARENA + ((rnd() % (ARENA_N - 0x2000)) & ~15ull) + 0x1000;
    case 4: case 5: return ARENA + ((rnd() % (ARENA_N - 0x2000)) & ~3ull) + 0x1000;
    case 6: case 7: case 8: return rnd() % 41;
    case 9: return rnd_float_bits();
    case 10: return 0;
    default: return 1 + rnd() % 8;
    }
}
static void fill(uint32_t base, uint32_t n) {
    for (uint32_t i = 0; i < n; i += 4) {
        uint32_t w = __builtin_bswap32((uint32_t)rnd_word());
        memcpy(vm_base + base + i, &w, 4);
    }
}
static void rnd_ctx(ppu2_context* c) {
    memset(c, 0, sizeof *c);
    for (int i = 0; i < 32; i++) c->gpr[i] = rnd_word();
    c->gpr[1] = STACK + 0x80000 + ((rnd() % 0x1000) & ~15ull);
    for (int i = 0; i < 32; i++) { uint32_t b = rnd_float_bits(); float f; memcpy(&f, &b, 4); c->fpr[i] = f; }
    for (int i = 0; i < 32; i++) for (int k = 0; k < 4; k++) c->vr[i].w[k] = __builtin_bswap32(rnd_float_bits());
    c->cr = (uint32_t)rnd(); c->xer = 0;
    c->lr = rnd_word(); c->ctr = rnd() % 20;
}

static sigjmp_buf bail;
static volatile int running;
static unsigned ev_count;
static int ev_cap;
static inline void hook(void) { if (ev_cap && ++ev_count > 2000) siglongjmp(bail, 2); }
void p2t_call(ppu2_context* c, uint32_t target) { (void)c; (void)target; hook(); }
void p2t_tail(ppu2_context* c, uint32_t target) { (void)c; (void)target; hook(); }
void ps3_indirect_call(ppu2_context* c) { (void)c; hook(); }
void lv2_syscall(ppu2_context* c) { (void)c; hook(); }
void ps3_hle_call(unsigned nid, ppu2_context* c) { (void)nid; (void)c; hook(); }
static void on_alarm(int sig) { (void)sig; if (running) siglongjmp(bail, 1); }

static uint8_t* snap;
/* Back to the starting memory. Stores can land anywhere in the 4 GB, so the whole mapping is dropped first:
   otherwise a counter outside the arena keeps growing and the side that is timed second sees more work. */
static void mem_restore(void) {
    madvise(vm_base, (1ull << 32) + 0x10000, MADV_DONTNEED);
    memcpy(vm_base + ARENA, snap, ARENA_N); memcpy(vm_base + STACK, snap + ARENA_N, STACK_N);
}
static double now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1e9 + ts.tv_nsec; }
static void empty_fn(ppu2_context* c) { (void)c; }
static ppu2_fn volatile empty_ptr = empty_fn;

/* ns per call of fn from init, or -1 if it does not finish */
static double time_fn(ppu2_fn fn, const ppu2_context* init, unsigned reps, int trials, unsigned usec) {
    static ppu2_context c;
    struct itimerval tv = {{0, 0}, {usec / 1000000, usec % 1000000}}, off = {{0, 0}, {0, 0}};
    double best = 1e30;
    for (int t = 0; t < trials; t++) {
        mem_restore();
        ev_count = 0;
        if (sigsetjmp(bail, 1)) { running = 0; setitimer(ITIMER_REAL, &off, 0); return -1; }
        running = 1;
        setitimer(ITIMER_REAL, &tv, 0);
        memcpy(&c, init, sizeof c); tb = 0; fn(&c);            /* untimed: takes the page faults of the fresh mapping */
        double t0 = now();
        for (unsigned r = 0; r < reps; r++) { memcpy(&c, init, sizeof c); tb = 0; fn(&c); }
        double t1 = now();
        running = 0;
        setitimer(ITIMER_REAL, &off, 0);
        if (t1 - t0 < best) best = t1 - t0;
    }
    return best / reps;
}

int main(int argc, char** argv) {
    uint64_t seed = 1; int want = 4;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-s")) seed = strtoull(argv[++i], 0, 0);
        else if (!strcmp(argv[i], "-k")) want = atoi(argv[++i]);
    }
    vm_base = mmap(0, (1ull << 32) + 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (vm_base == MAP_FAILED) { perror("mmap"); return 2; }
    rng_s = seed * 77 + 5;
    fill(ARENA, ARENA_N); fill(STACK, STACK_N);
    snap = malloc(ARENA_N + STACK_N);
    memcpy(snap, vm_base + ARENA, ARENA_N); memcpy(snap + ARENA_N, vm_base + STACK, STACK_N);
    signal(SIGALRM, on_alarm);
    static ppu2_context init;
    for (unsigned t = 0; t < p2t_test_count; t++) {
        const p2t_test* T = &p2t_tests[t];
        double so = 0, sn = 0; int got = 0;
        for (unsigned it = 0; it < 24 && got < want; it++) {
            rng_s = seed * 1000003ull + T->addr * 31ull + it;
            rnd_ctx(&init);
            ev_cap = 1;
            double one = time_fn(T->oldf, &init, 1, 1, 20000);
            if (one < 0 || one > 2e6) continue;                 /* does not finish, or far too long to be a typical call */
            unsigned reps = (unsigned)(300000.0 / (one + 30.0)) + 1;
            if (reps > 20000) reps = 20000;
            ev_cap = 0;
            double base = time_fn(empty_ptr, &init, reps, 5, 3000000);
            double o1 = time_fn(T->oldf, &init, reps, 5, 3000000);
            double n1 = time_fn(T->newf, &init, reps, 5, 3000000);
            double o2 = time_fn(T->oldf, &init, reps, 5, 3000000);
            double n2 = time_fn(T->newf, &init, reps, 5, 3000000);
            if (o1 < 0 || n1 < 0 || o2 < 0 || n2 < 0) continue;
            double o = (o1 < o2 ? o1 : o2) - base, n = (n1 < n2 ? n1 : n2) - base;
            if (o < 0.5) o = 0.5;
            if (n < 0.5) n = 0.5;
            so += o; sn += n; got++;
        }
        printf("%08X %d %.1f %.1f\n", T->addr, got, so, sn);
        fflush(stdout);
    }
    return 0;
}
