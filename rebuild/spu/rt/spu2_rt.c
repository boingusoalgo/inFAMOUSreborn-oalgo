/* spu2_rt.c -- image registry, residency, dispatcher. See spu2.h. */
#include "spu2.h"
#include <stdio.h>
#include <stdlib.h>
#include <xmmintrin.h>

_Static_assert(offsetof(spu2_state, ls) == 2048, "generated code knows this layout");
_Static_assert(offsetof(spu2_state, pc) == 2056, "generated code knows this layout");
_Static_assert(offsetof(spu2_state, exit) == 2060, "generated code knows this layout");
_Static_assert(offsetof(spu2_state, icount) == 2064, "generated code knows this layout");
_Static_assert(offsetof(spu2_state, budget) == 2072, "generated code knows this layout");
_Static_assert(offsetof(spu2_state, stop_code) == 2080, "generated code knows this layout");
_Static_assert(offsetof(spu2_state, int_enable) == 2084, "generated code knows this layout");
_Static_assert(offsetof(spu2_state, code_dirty) == 2088, "generated code knows this layout");
_Static_assert(offsetof(spu2_state, srr0) == 2092, "generated code knows this layout");
_Static_assert(offsetof(spu2_state, depth) == 2096, "generated code knows this layout");

/* ---- images ---- */
#define SPU2_MAX_IMAGES 256
static const spu2_image* s_images[SPU2_MAX_IMAGES];
static unsigned s_n_images;

static uint32_t s_hull_lo = ~0u, s_hull_hi;

void spu2_image_register(const spu2_image* img)
{
    for (unsigned i = 0; i < s_n_images; i++) if (s_images[i] == img) return;
    if (s_n_images == SPU2_MAX_IMAGES) { fprintf(stderr, "[spu2] too many images, %s not registered\n", img->name); return; }
    s_images[s_n_images++] = img;
    if (img->code_lo < s_hull_lo) s_hull_lo = img->code_lo;
    if (img->code_hi > s_hull_hi) s_hull_hi = img->code_hi;
}
unsigned spu2_image_count(void) { return s_n_images; }
const spu2_image* spu2_image_at(unsigned i) { return i < s_n_images ? s_images[i] : NULL; }

/* ---- state ---- */
void spu2_state_init(spu2_state* s, uint8_t* ls, const spu2_env* env, void* user)
{
    memset(s, 0, sizeof *s);
    s->ls = ls; s->env = env; s->user = user;
    s->budget = ~0ull;
    s->code_dirty = 1;                      /* find out what is resident before the first run */
}

void spu2_code_written(spu2_state* s, uint32_t lsa, uint32_t size)
{
    if (lsa < s_hull_hi && lsa + size > s_hull_lo) s->code_dirty = 1;
}

void spu2_reverify(spu2_state* s)
{
    s->hull_lo = s_n_images ? s_hull_lo : 0; s->hull_hi = s_hull_hi;
    for (unsigned i = 0; i < SPU2_LOOKUP_CACHE; i++) s->cache[i].pc = ~0u;
    s->code_dirty = 0;
    s->n_reverify++;
}

static int spu2_func_matches(const spu2_image* img, const spu2_func* f, const uint8_t* ls)
{
    for (uint32_t r = 0; r < f->n_ranges; r++) {
        const spu2_range* g = &img->ranges[f->first_range + r];
        if (memcmp(ls + g->lo, img->bytes + (g->lo - img->code_lo), g->hi - g->lo) != 0) return 0;
    }
    return 1;
}

/* The host function for pc among the images whose text holds pc, if local store still holds
 * the bytes that function was translated from. */
static spu2_fn spu2_lookup_slow(spu2_state* s, uint32_t pc)
{
    int stale = 0;
    for (unsigned i = 0; i < s_n_images; i++) {
        const spu2_image* img = s_images[i];
        if (pc < img->code_lo || pc >= img->code_hi) continue;
        uint32_t lo = 0, hi = img->n_entries;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            if (img->entries[mid].addr < pc) lo = mid + 1; else hi = mid;
        }
        if (lo == img->n_entries || img->entries[lo].addr != pc) continue;
        const spu2_func* f = &img->funcs[img->entries[lo].func];
        if (spu2_func_matches(img, f, s->ls)) return f->fn;
        stale = 1;
    }
    if (stale) s->n_verify_fail++;
    return NULL;
}

spu2_fn spu2_lookup(spu2_state* s, uint32_t pc)
{
    const uint32_t slot = (pc >> 2) & (SPU2_LOOKUP_CACHE - 1);
    if (s->cache[slot].pc == pc) return s->cache[slot].fn;
    spu2_fn fn = (pc >= s->hull_lo && pc < s->hull_hi) ? spu2_lookup_slow(s, pc) : NULL;
    s->cache[slot].pc = pc; s->cache[slot].fn = fn;
    return fn;
}

/* ---- float mode ---- */
unsigned spu2_fpmode_enter(void)
{
    const unsigned saved = _mm_getcsr();
    _mm_setcsr((saved & ~0x6000u) | 0x6000u | 0x8000u | 0x0040u);
    return saved;
}
void spu2_fpmode_leave(unsigned saved) { _mm_setcsr(saved); }

/* ---- dispatcher ---- */
static void spu2_interp_until_translated(spu2_state* s)
{
    if (s->pc >= s->hull_lo && s->pc < s->hull_hi && s->n_miss < 16 && s->ls[s->pc] + s->ls[s->pc + 1] + s->ls[s->pc + 2] + s->ls[s->pc + 3]) {
        uint32_t i;
        for (i = 0; i < s->n_miss; i++) if (s->miss_pc[i] == s->pc) break;
        if (i == s->n_miss) s->miss_pc[s->n_miss++] = s->pc;
    }
    for (;;) {
        const uint32_t before = s->pc;
        if (spu2_interp_step(s)) return;
        if (s->code_dirty) return;
        if (s->pc != before + 4 && spu2_lookup(s, s->pc)) return;
    }
}

uint32_t spu2_run(spu2_state* s)
{
    const unsigned csr = spu2_fpmode_enter();
    s->exit = SPU2_EXIT_NONE;
    for (;;) {
        if (s->code_dirty) spu2_reverify(s);
        s->pc &= 0x3FFFCu;
        spu2_fn fn = spu2_lookup(s, s->pc);
        if (fn) { s->n_dispatch++; s->depth = 0; fn(s); }
        else spu2_interp_until_translated(s);
        if (s->exit) {
            if (s->exit == SPU2_EXIT_STOP && s->env && s->env->stop) {
                s->env->stop(s, s->stop_code);
                if (!s->exit) continue;
            }
            break;
        }
    }
    spu2_fpmode_leave(csr);
    return s->exit;
}

/* ---- called by generated code ---- */
void spu2_rt_rdch(spu2_state* s, uint32_t ch, spu2_v* out)
{
    if (s->env && s->env->rdch) s->env->rdch(s, ch, out);
    else *out = (spu2_v){ 0, 0, 0, 0 };
}
void spu2_rt_wrch(spu2_state* s, uint32_t ch, const spu2_v* in)
{
    if (s->env && s->env->wrch) s->env->wrch(s, ch, in);
}
uint32_t spu2_rt_rchcnt(spu2_state* s, uint32_t ch)
{
    return (s->env && s->env->rchcnt) ? s->env->rchcnt(s, ch) : 0;
}
uint32_t spu2_rt_event(spu2_state* s)
{
    return (s->env && s->env->event_pending) ? s->env->event_pending(s) : 0;
}
void spu2_rt_icall(spu2_state* s)
{
    if (s->code_dirty) return;                 /* the caller unwinds to the dispatcher, which rechecks */
    spu2_fn fn = spu2_lookup(s, s->pc & 0x3FFFCu);
    if (fn) fn(s);
}
