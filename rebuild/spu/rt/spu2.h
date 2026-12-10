/* spu2.h -- runtime for the rebuild's SPU translator.
 *
 * The translator (rebuild/spu/spu_xlate.py) turns each SPU program into LLVM IR: one host
 * function per guest function, registers held in host registers, and the instruction semantics
 * inlined from spu2_sem.h. This runtime runs that code: it keeps the guest state, finds the host
 * function for a guest address, and interprets whatever was not translated.
 *
 * One spu2_state is one SPU. It is not shared between host threads while it runs.
 */
#ifndef SPU2_H
#define SPU2_H

#include <stddef.h>
#include <stdint.h>
#include "spu2_sem.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct spu2_state spu2_state;
typedef void (*spu2_fn)(spu2_state*);

/* Why spu2_run returned. */
enum {
    SPU2_EXIT_NONE = 0,     /* (internal) keep dispatching */
    SPU2_EXIT_STOP = 1,     /* stop / stopd: stop_code holds the 14-bit code, pc is the next instruction */
    SPU2_EXIT_HALT = 2,     /* a conditional halt fired: pc is the halt instruction */
    SPU2_EXIT_BUDGET = 3,   /* icount reached budget (tests and step limits) */
    SPU2_EXIT_TRAP = 4,     /* an instruction this runtime does not implement: pc is that instruction */
    SPU2_EXIT_ENV = 5       /* the environment asked to leave (a channel that would block, a yield) */
};

/* Everything outside the SPU: channels (MFC DMA, mailboxes, signals, events) and stop handling.
 * rdch / wrch / rchcnt are called with s->pc at the channel instruction and every register in
 * s->gpr. To leave instead of completing the instruction, set s->exit (SPU2_EXIT_ENV): the
 * instruction is then not completed and runs again when the SPU is resumed.
 * The environment may read and write local store and must not change s->gpr. */
typedef struct spu2_env {
    void     (*rdch)(spu2_state* s, uint32_t ch, spu2_v* out);
    void     (*wrch)(spu2_state* s, uint32_t ch, const spu2_v* in);
    uint32_t (*rchcnt)(spu2_state* s, uint32_t ch);
    /* stop / stopd reached. Clear s->exit to continue at s->pc. NULL: spu2_run returns. */
    void     (*stop)(spu2_state* s, uint32_t code);
    /* bisled: non-zero when an enabled event is pending. NULL: never. */
    uint32_t (*event_pending)(spu2_state* s);
} spu2_env;

/* One translated program. The translator emits one of these per image.
 * Host code is only used while local store holds the bytes it was made from: each function lists
 * the ranges of instructions it covers, and they are compared when the dispatcher first looks the
 * function up after local store code changed. */
typedef struct spu2_entry { uint32_t addr, func; } spu2_entry;      /* an address execution can enter at */
typedef struct spu2_func  { spu2_fn fn; uint32_t first_range, n_ranges; } spu2_func;
typedef struct spu2_range { uint32_t lo, hi; } spu2_range;          /* instructions [lo, hi) */
typedef struct spu2_image {
    const char*       name;
    uint32_t          entry_pc;           /* the program's entry point */
    uint32_t          code_lo, code_hi;   /* the text: lowest and highest translated instruction */
    uint32_t          n_entries;
    const spu2_entry* entries;            /* sorted by addr */
    const spu2_func*  funcs;
    const spu2_range* ranges;
    const uint8_t*    bytes;              /* the image's bytes for [code_lo, code_hi) */
} spu2_image;

#define SPU2_LOOKUP_CACHE 1024
#define SPU2_MAX_DEPTH 48

struct spu2_state {
    spu2_v   gpr[128];                /* offset 0: the layout up to `depth` is known to generated code */
    uint8_t* ls;                      /* 2048: 256 KB local store */
    uint32_t pc;                      /* 2056 */
    uint32_t exit;                    /* 2060 */
    uint64_t icount;                  /* 2064: instructions executed (interpreter always; translated code with --budget) */
    uint64_t budget;                  /* 2072: stop when icount reaches this */
    uint32_t stop_code;               /* 2080 */
    uint32_t int_enable;              /* 2084: set and cleared by the E and D forms of the indirect branches */
    uint32_t code_dirty;              /* 2088: a store or DMA touched translated code; residency is rechecked */
    uint32_t srr0;                    /* 2092 */
    uint32_t depth;                   /* 2096: host call depth of translated code */
    uint32_t pad0;

    const spu2_env* env;
    void*           user;

    uint32_t hull_lo, hull_hi;        /* union of the registered images' text ranges */
    struct { uint32_t pc; spu2_fn fn; } cache[SPU2_LOOKUP_CACHE];

    /* counters */
    uint64_t n_interp;                /* instructions that ran in the interpreter */
    uint64_t n_dispatch;              /* host functions entered from the dispatcher */
    uint64_t n_reverify;              /* times the lookup cache was dropped because code changed */
    uint64_t n_verify_fail;           /* lookups that found an entry whose bytes were not in local store */
    uint32_t miss_pc[16];             /* first addresses inside a registered text range that had no usable entry */
    uint32_t n_miss;
};

/* ---- images ---- */
void spu2_image_register(const spu2_image* img);
unsigned spu2_image_count(void);
const spu2_image* spu2_image_at(unsigned i);

/* ---- state ---- */
void spu2_state_init(spu2_state* s, uint8_t* ls, const spu2_env* env, void* user);
/* Tell the runtime that local store bytes [lsa, lsa+size) were written from outside (a program
 * load, a DMA GET). Host code is checked against local store again before it is next entered. */
void spu2_code_written(spu2_state* s, uint32_t lsa, uint32_t size);
/* Forget which host functions were checked. */
void spu2_reverify(spu2_state* s);

/* ---- running ---- */
/* Run from s->pc until something other than SPU2_EXIT_NONE happens; returns that reason
 * (also left in s->exit; clear it before resuming). Sets the SPU float mode for the call. */
uint32_t spu2_run(spu2_state* s);
/* Interpret only, ignoring translated code. */
uint32_t spu2_run_interp(spu2_state* s);
/* One instruction in the interpreter. Returns 0 to continue, or the exit reason. */
uint32_t spu2_interp_step(spu2_state* s);
/* The host function for a guest address, or NULL. */
spu2_fn spu2_lookup(spu2_state* s, uint32_t pc);

/* The SPU float mode (round toward zero, flush-to-zero, denormals-are-zero). */
unsigned spu2_fpmode_enter(void);
void     spu2_fpmode_leave(unsigned saved);

/* ---- called by generated code ---- */
void     spu2_rt_rdch(spu2_state* s, uint32_t ch, spu2_v* out);
void     spu2_rt_wrch(spu2_state* s, uint32_t ch, const spu2_v* in);
uint32_t spu2_rt_rchcnt(spu2_state* s, uint32_t ch);
uint32_t spu2_rt_event(spu2_state* s);
/* double-precision arithmetic (spu2_dp.c): op 0 dfa, 1 dfs, 2 dfm, 3 dfma, 4 dfms, 5 dfnms, 6 dfnma */
void     spu2_rt_dp(uint32_t op, spu2_v* t, const spu2_v* a, const spu2_v* b);
void     spu2_rt_icall(spu2_state* s);      /* indirect call: run the function at s->pc if it is translated */

/* ---- layout conversion for captures made by the old port ----
 * The old port keeps a register as four host-order words in guest order. */
static inline spu2_v spu2_from_old(const uint32_t w[4]) { return (spu2_v){ w[3], w[2], w[1], w[0] }; }
static inline void spu2_to_old(spu2_v v, uint32_t w[4]) { w[0] = v[3]; w[1] = v[2]; w[2] = v[1]; w[3] = v[0]; }

#ifdef __cplusplus
}
#endif
#endif
