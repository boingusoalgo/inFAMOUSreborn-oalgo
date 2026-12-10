/* spu_capture_glue.c -- capture build only (PORT_CAPTURE=ON -> -DPS3CAP=1). Empty otherwise.
 *
 * Connects the runtime to the rebuild harness (harness/, at the repository root):
 *
 *   SPU job capture   PS3CAP_SPU=<n>      record the next n WWS jobs the policy module runs.
 *                     PS3CAP_SPU_SKIP=<k> ignore the first k jobs (default 2000, past boot).
 *                     PS3CAP_SPU_EVERY=<e> then take one job in e (default 1).
 *                     PS3CAP_SPU_OVL=205,218 only jobs whose module is one of these overlay ids.
 *                     PS3CAP_SPU_PM_IMAGE=<id> the policy module's image id (default 1, inFamous).
 *                     PS3CAP_DIR=<folder> where captures go (default "captures").
 *   SPU job replay    PS3CAP_REPLAY=<file or folder> run each captured job through THIS build's
 *                     SPU code before the game starts, write <name>.result<run>.ps3cap next to
 *                     it (or into PS3CAP_REPLAY_OUT), and exit. PS3CAP_REPLAY_RUNS=<r> (default 2)
 *                     replays each job r times, so determinism can be checked.
 *   Memory snapshot   PS3CAP_MEMSNAP=<flip>[,<flip>...] dump every committed guest page when the
 *                     guest requests that flip (frame number).
 *
 * Job boundaries: the policy module enters a job with `bisl` into the job code buffer (LS >= 0x4000),
 * which the lifter emits as host_depth++ / indirect branch / spu_drain_call(return pc). Entry is the
 * first dispatch into job code from that image while no job is open on the thread; exit is the
 * spu_drain_call at the same host depth landing on its return pc. A job whose frame is unwound some
 * other way (interrupt longjmp) is dropped, not written.
 *
 * Everything the job does to the outside goes through four places, all hooked here: DMA
 * (mfc_do_transfer), lock-line atomics (spu_mfc_atomic), and rdch/rchcnt/wrch of the channels whose
 * values come from outside the SPU. Format and the replay engine: harness/spujob/spu_jobcap.c.
 */
#if defined(PS3CAP)

#define SPU_DRAIN_CALL_OUTLINE 1   /* the replay runner calls the real spu_drain_call */
#include "spu_context.h"
#include "spu_capture_glue.h"
#include "../../../harness/spujob/spu_jobcap.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#  include <windows.h>
#  include <direct.h>
#  define cap_mkdir(p) _mkdir(p)
#else
#  include <sys/stat.h>
#  define cap_mkdir(p) mkdir((p), 0777)
#endif

extern uint8_t* vm_base;
void spu_indirect_branch(spu_context* ctx);
void spu_drain_call(spu_context* ctx, uint32_t return_pc);

volatile int g_ps3cap_spu_hot = 0;    /* any SPU capture or replay is armed: the hooks look further */
volatile int g_ps3cap_on = 0;         /* job-boundary tracking (record mode) */

static int s_inited = 0, s_max = 0, s_skip = 2000, s_every = 1, s_pm_image = 1;
static uint64_t s_ovl_mask[2];        /* overlay ids 200..327 */
static char s_dir[512] = "captures";
static volatile long s_seen = 0, s_taken = 0, s_written = 0, s_dropped = 0;
static uint32_t s_memsnap[16]; static int s_memsnap_n = 0;

typedef struct cap_thread {
    spu_context* ctx;
    uint32_t     depth;
    uint32_t     entry;
    int          active;
    spu_jobcap*  rec;     /* recording this job */
    spu_jobcap*  rp;      /* replaying (replay runner thread only) */
    long         seq;
} cap_thread;
static SPU_THREAD_LOCAL cap_thread t_cap;

static long cap_inc(volatile long* p)
{
#ifdef _WIN32
    return InterlockedIncrement(p);
#else
    return __sync_add_and_fetch(p, 1);
#endif
}

static int env_int(const char* n, int d) { const char* e = getenv(n); return (e && *e) ? atoi(e) : d; }

static void cap_init(void)
{
    if (s_inited) return;
    s_inited = 1;
    const char* d = getenv("PS3CAP_DIR");
    if (d && *d) snprintf(s_dir, sizeof s_dir, "%s", d);
    s_max = env_int("PS3CAP_SPU", 0);
    s_skip = env_int("PS3CAP_SPU_SKIP", 2000);
    s_every = env_int("PS3CAP_SPU_EVERY", 1); if (s_every < 1) s_every = 1;
    s_pm_image = env_int("PS3CAP_SPU_PM_IMAGE", 1);
    { const char* e = getenv("PS3CAP_SPU_OVL");
      while (e && *e) { long v = strtol(e, (char**)&e, 10);
          if (v >= 200 && v < 328) s_ovl_mask[(v - 200) >> 6] |= 1ull << ((v - 200) & 63);
          while (*e && (*e < '0' || *e > '9')) e++; } }
    { const char* e = getenv("PS3CAP_MEMSNAP");
      while (e && *e && s_memsnap_n < 16) { s_memsnap[s_memsnap_n++] = (uint32_t)strtoul(e, (char**)&e, 10);
          while (*e && (*e < '0' || *e > '9')) e++; } }
    if (s_max > 0 || s_memsnap_n) cap_mkdir(s_dir);
    if (s_max > 0) {
        g_ps3cap_on = 1; g_ps3cap_spu_hot = 1;
        fprintf(stderr, "[PS3CAP] SPU job capture ON: %d jobs after the first %d, one in %d, PM image %d, overlay filter %s -> %s\n",
                s_max, s_skip, s_every, s_pm_image, (s_ovl_mask[0] | s_ovl_mask[1]) ? "on" : "off", s_dir);
    }
    if (s_memsnap_n) fprintf(stderr, "[PS3CAP] memory snapshots at %d flip(s) -> %s\n", s_memsnap_n, s_dir);
}

/* called once early from the runtime (first dispatch is early enough; also safe to call twice) */
void ps3cap_init(void) { cap_init(); }

static void cap_meta(const spu_context* ctx, uint32_t entry, spu_jobcap_meta* m)
{
    memset(m, 0, sizeof *m);
    m->entry_pc = entry; m->return_pc = 0; m->host_depth = ctx->host_depth;
    m->image_id = ctx->image_id; m->resident_ovl = ctx->resident_ovl; m->policy_mode = ctx->policy_mode;
    m->int_enable = ctx->int_enable; m->event_mask = ctx->event_mask; m->event_status = ctx->event_status;
    m->srr0 = ctx->srr0; m->atomic_stat = ctx->atomic_stat; m->mfc_tag_mask = ctx->mfc_tag_mask;
    m->spu_id = ctx->spu_id; m->spu_group_id = ctx->spu_group_id;
}

static void cap_drop(const char* why)
{
    if (t_cap.rec) { spu_jobcap_free(t_cap.rec); t_cap.rec = NULL; cap_inc(&s_dropped);
        static int n = 0; if (n < 16) { n++; fprintf(stderr, "[PS3CAP] job %ld dropped: %s\n", t_cap.seq, why); } }
    t_cap.active = 0;
}

/* ---------------------------------------------------------------------- job boundaries -- */
void ps3cap_spu_dispatch(spu_context* ctx, uint32_t pc)
{
    if (!s_inited) cap_init();
    if (!g_ps3cap_on || t_cap.rp) return;
    if (t_cap.active) {
        if (ctx == t_cap.ctx && ctx->host_depth < t_cap.depth) cap_drop("its host frame was unwound");
        else return;
    }
    if (ctx->image_id != s_pm_image || pc < 0x4000 || pc >= 0x3E000 || ctx->host_depth == 0) return;
    t_cap.active = 1; t_cap.ctx = ctx; t_cap.depth = ctx->host_depth; t_cap.entry = pc; t_cap.rec = NULL;
    const long n = cap_inc(&s_seen);
    t_cap.seq = n;
    if (n <= s_skip || ((n - s_skip) % s_every) != 0 || s_taken >= s_max) return;
    if (cap_inc(&s_taken) > s_max) return;
    spu_jobcap_meta m;
    cap_meta(ctx, pc, &m);
    t_cap.rec = spu_jobcap_rec_begin(ctx->gpr, ctx->ls, &m);
}

void ps3cap_spu_after_drain(spu_context* ctx, uint32_t return_pc)
{
    if (!t_cap.active || ctx != t_cap.ctx || ctx->host_depth != t_cap.depth) return;
    if (((ctx->pc ^ return_pc) & SPU_LS_MASK) != 0) return;
    t_cap.active = 0;
    spu_jobcap* j = t_cap.rec;
    t_cap.rec = NULL;
    if (!j) return;
    const int ovl = ctx->resident_ovl;
    if ((s_ovl_mask[0] | s_ovl_mask[1]) &&
        !(ovl >= 200 && ovl < 328 && ((s_ovl_mask[(ovl - 200) >> 6] >> ((ovl - 200) & 63)) & 1))) {
        spu_jobcap_free(j); cap_inc(&s_dropped); return;
    }
    /* fields only known at the end: the module id and the return pc */
    spu_jobcap_meta* m = (spu_jobcap_meta*)spu_jobcap_meta_of(j);
    m->resident_ovl = ovl;
    m->return_pc = return_pc & SPU_LS_MASK;
    char path[700], extra[160];
    snprintf(path, sizeof path, "%s/job_%07ld_ovl%d_w%u.ps3cap", s_dir, t_cap.seq, ovl, (unsigned)ctx->spu_id);
    snprintf(extra, sizeof extra, "\"producer\": \"ps3recomp old port\", \"job_seq\": %ld", t_cap.seq);
    const uint64_t nev = spu_jobcap_events(j);
    if (spu_jobcap_rec_end(j, ctx->gpr, ctx->ls, path, extra) == 0) {
        const long w = cap_inc(&s_written);
        fprintf(stderr, "[PS3CAP] wrote %s (%llu events, %ld of %d)\n", path, (unsigned long long)nev, w, s_max);
    } else fprintf(stderr, "[PS3CAP] could not write %s\n", path);
}

/* ------------------------------------------------------------------------------- DMA -- */
/* same classification as spu_dma.h mfc_is_get / mfc_is_put */
static int mfc_is_get_cmd(uint32_t cmd) { return (cmd & 0x40) != 0; }
static int mfc_is_put_cmd(uint32_t cmd) { return (cmd & 0x20) != 0 && !(cmd & 0x40); }
int ps3cap_spu_dma(spu_context* spu, uint32_t lsa, uint64_t ea, uint32_t size, uint32_t cmd,
                   int (*impl)(spu_context*, uint32_t, uint64_t, uint32_t, uint32_t))
{
    const int get = mfc_is_get_cmd(cmd), put = mfc_is_put_cmd(cmd);
    const uint32_t l = lsa & SPU_LS_MASK;
    if (t_cap.rp && (get || put)) {
        if ((uint64_t)l + size > SPU_LS_SIZE || size > 0x4000) return -1;
        if (get) spu_jobcap_replay_read(t_cap.rp, PS3CAP_EV_READ, (uint32_t)ea, &spu->ls[l], size, NULL);
        else spu_jobcap_replay_write(t_cap.rp, PS3CAP_EV_WRITE, cmd, (uint32_t)ea, &spu->ls[l], size, NULL, NULL);
        return 0;
    }
    spu_jobcap* j = (t_cap.rec && t_cap.ctx == spu) ? t_cap.rec : NULL;
    if (j && put && (uint64_t)l + size <= SPU_LS_SIZE)
        spu_jobcap_rec_write(j, PS3CAP_EV_WRITE, cmd, (uint32_t)ea, &spu->ls[l], size, 0, 1);
    const int rc = impl(spu, lsa, ea, size, cmd);
    if (j && get && rc == 0 && (uint64_t)l + size <= SPU_LS_SIZE)
        spu_jobcap_rec_read(j, PS3CAP_EV_READ, cmd, (uint32_t)ea, &spu->ls[l], size, 0);
    return rc;
}

/* --------------------------------------------------------------------------- atomics -- */
#define CAP_GETLLAR 0xD0u
#define CAP_PUTLLC  0xB4u
#define CAP_PUTLLUC 0xB0u
#define CAP_PUTQLLUC 0xB8u
int ps3cap_spu_atomic(spu_context* ctx, uint32_t cmd, int (*impl)(spu_context*, uint32_t))
{
    if (cmd != CAP_GETLLAR && cmd != CAP_PUTLLC && cmd != CAP_PUTLLUC && cmd != CAP_PUTQLLUC) return impl(ctx, cmd);
    const uint32_t ea = ctx->mfc_eal & ~127u;
    const uint32_t lsa = ctx->mfc_lsa & SPU_LS_MASK & ~127u;
    if (t_cap.rp) {
        uint32_t st = 0; int ap = 0;
        if (cmd == CAP_GETLLAR) spu_jobcap_replay_read(t_cap.rp, PS3CAP_EV_ATOM_READ, ea, &ctx->ls[lsa], 128, &st);
        else spu_jobcap_replay_write(t_cap.rp, PS3CAP_EV_ATOM_WRITE, cmd, ea, &ctx->ls[lsa], 128, &st, &ap);
        ctx->atomic_stat = st;
        return 1;
    }
    const int rc = impl(ctx, cmd);
    spu_jobcap* j = (t_cap.rec && t_cap.ctx == ctx) ? t_cap.rec : NULL;
    if (j && rc) {
        if (cmd == CAP_GETLLAR) spu_jobcap_rec_read(j, PS3CAP_EV_ATOM_READ, cmd, ea, &ctx->ls[lsa], 128, ctx->atomic_stat);
        else {
            const int applied = cmd == CAP_PUTLLC ? (ctx->atomic_stat & 1u) == 0 : 1;   /* PUTLLC: bit 0 = failed */
            spu_jobcap_rec_write(j, PS3CAP_EV_ATOM_WRITE, cmd, ea, &ctx->ls[lsa], 128, ctx->atomic_stat, applied);
        }
    }
    return rc;
}

/* -------------------------------------------------------------------------- channels -- */
/* channels whose values come from outside the SPU */
static int cap_ext_read(uint32_t ch) { return ch == 0 || ch == 3 || ch == 4 || ch == 8 || ch == 13 || ch == 29; }
static int cap_ext_write(uint32_t ch) { return ch == 28 || ch == 30; }

/* returns 1 and sets *v when the replay answers the read itself */
int ps3cap_spu_rdch_pre(spu_context* ctx, uint32_t ch, uint32_t* v)
{
    (void)ctx;
    if (!t_cap.rp || !cap_ext_read(ch)) return 0;
    spu_jobcap_replay_chread(t_cap.rp, PS3CAP_EV_CH_READ, ch, v);
    return 1;
}
void ps3cap_spu_rdch_post(spu_context* ctx, uint32_t ch, uint32_t v)
{
    if (t_cap.rec && t_cap.ctx == ctx && cap_ext_read(ch)) spu_jobcap_rec_channel(t_cap.rec, PS3CAP_EV_CH_READ, ch, v);
}
int ps3cap_spu_rchcnt_pre(spu_context* ctx, uint32_t ch, uint32_t* v)
{
    (void)ctx;
    if (!t_cap.rp || !(cap_ext_read(ch) || cap_ext_write(ch))) return 0;
    spu_jobcap_replay_chread(t_cap.rp, PS3CAP_EV_CH_COUNT, ch, v);
    return 1;
}
void ps3cap_spu_rchcnt_post(spu_context* ctx, uint32_t ch, uint32_t v)
{
    if (t_cap.rec && t_cap.ctx == ctx && (cap_ext_read(ch) || cap_ext_write(ch)))
        spu_jobcap_rec_channel(t_cap.rec, PS3CAP_EV_CH_COUNT, ch, v);
}
/* returns 1 when the replay swallows the write (it must not reach the PPU) */
int ps3cap_spu_wrch(spu_context* ctx, uint32_t ch, uint32_t v)
{
    if (!cap_ext_write(ch)) return 0;
    if (t_cap.rp) { spu_jobcap_replay_chwrite(t_cap.rp, ch, v); return 1; }
    if (t_cap.rec && t_cap.ctx == ctx) spu_jobcap_rec_channel(t_cap.rec, PS3CAP_EV_CH_WRITE, ch, v);
    return 0;
}

/* --------------------------------------------------------------------------- replay -- */
static int cap_replay_one(const char* in, const char* out)
{
    char err[512];
    spu_jobcap* j = spu_jobcap_replay_load(in, err, sizeof err);
    if (!j) { fprintf(stderr, "[PS3CAP] replay: %s\n", err); return -1; }
    const spu_jobcap_meta* m = spu_jobcap_meta_of(j);
    spu_context* ctx = NULL;
#ifdef _WIN32
    ctx = (spu_context*)_aligned_malloc(sizeof *ctx, 64);
#else
    if (posix_memalign((void**)&ctx, 64, sizeof *ctx) != 0) ctx = NULL;
#endif
    if (!ctx) { spu_jobcap_free(j); return -1; }
    spu_context_init(ctx, m->spu_id);
    memcpy(ctx->gpr, spu_jobcap_in_gpr(j), SPU_JOBCAP_GPR_BYTES);
    memcpy(ctx->ls, spu_jobcap_in_ls(j), SPU_JOBCAP_LS_BYTES);
    ctx->spu_group_id = m->spu_group_id; ctx->image_id = m->image_id; ctx->resident_ovl = 0;   /* re-identified on entry */
    ctx->policy_mode = m->policy_mode; ctx->int_enable = m->int_enable; ctx->event_mask = m->event_mask;
    ctx->event_status = m->event_status; ctx->srr0 = m->srr0; ctx->atomic_stat = m->atomic_stat;
    ctx->mfc_tag_mask = m->mfc_tag_mask; ctx->status = SPU_STATUS_RUNNING;
    t_cap.rp = j;
    /* the policy module's `bisl` into the job, as the lifter emits it */
    ctx->pc = m->entry_pc;
    ctx->host_depth = m->host_depth ? m->host_depth : 1;
    g_spu_trampoline_fn = NULL;
    spu_indirect_branch(ctx);
    spu_drain_call(ctx, m->return_pc);
    t_cap.rp = NULL;
    const int ok_end = ((ctx->pc ^ m->return_pc) & SPU_LS_MASK) == 0;
    char extra[256];
    snprintf(extra, sizeof extra, "\"producer\": \"ps3recomp old port\", \"source\": \"%s\", \"ended_at_return_pc\": %s, \"end_pc\": %u",
             strrchr(in, '/') ? strrchr(in, '/') + 1 : in, ok_end ? "true" : "false", (unsigned)(ctx->pc & SPU_LS_MASK));
    for (char* p = extra; *p; p++) if (*p == '\\') *p = '/';
    const unsigned long long div = (unsigned long long)spu_jobcap_divergences(j);
    const int rc = spu_jobcap_replay_finish(j, ctx->gpr, ctx->ls, out, extra);
    fprintf(stderr, "[PS3CAP] replay %s -> %s: %s, %llu divergences\n", in, out,
            ok_end ? "returned" : "DID NOT RETURN to the policy module", div);
#ifdef _WIN32
    _aligned_free(ctx);
#else
    free(ctx);
#endif
    return rc == 0 && ok_end && div == 0 ? 0 : 1;
}

#ifdef _WIN32
static int cap_is_capture(const char* name)
{
    const size_t n = strlen(name);
    return n > 7 && strcmp(name + n - 7, ".ps3cap") == 0 && !strstr(name, ".result");
}
#endif

int ps3cap_replay_requested(void) { const char* e = getenv("PS3CAP_REPLAY"); return e && *e; }

int ps3cap_replay_main(void)
{
    const char* src = getenv("PS3CAP_REPLAY");
    const char* outdir = getenv("PS3CAP_REPLAY_OUT");
    const int runs = env_int("PS3CAP_REPLAY_RUNS", 2);
    g_ps3cap_spu_hot = 1;
    if (outdir && *outdir) cap_mkdir(outdir);
    static char files[4096][260]; int nf = 0;
#ifdef _WIN32
    char pat[600]; WIN32_FIND_DATAA fd;
    DWORD attr = GetFileAttributesA(src);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        snprintf(pat, sizeof pat, "%s\\*.ps3cap", src);
        HANDLE h = FindFirstFileA(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do { if (cap_is_capture(fd.cFileName) && nf < 4096) snprintf(files[nf++], 260, "%s", fd.cFileName); } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
    } else
#endif
    { snprintf(files[nf++], 260, "%s", src); src = NULL; }
    int bad = 0, total = 0;
    for (int i = 0; i < nf; i++) {
        char in[700], base[600];
        if (src) snprintf(in, sizeof in, "%s/%s", src, files[i]); else snprintf(in, sizeof in, "%s", files[i]);
        const char* fname = strrchr(in, '/'); const char* f2 = strrchr(in, '\\');
        if (f2 && (!fname || f2 > fname)) fname = f2;
        fname = fname ? fname + 1 : in;
        if (outdir && *outdir) snprintf(base, sizeof base, "%s/%s", outdir, fname); else snprintf(base, sizeof base, "%s", in);
        base[strlen(base) - 7] = 0;   /* strip .ps3cap */
        for (int r = 1; r <= runs; r++) {
            char out[700];
            snprintf(out, sizeof out, "%s.result%d.ps3cap", base, r);
            total++;
            if (cap_replay_one(in, out) != 0) bad++;
        }
    }
    fprintf(stderr, "[PS3CAP] replay done: %d runs, %d with a problem. Compare with harness/capture/capdiff.py\n", total, bad);
    fflush(stderr);
    return bad ? 3 : 0;
}

/* ------------------------------------------------------------------ memory snapshot -- */
void ps3cap_on_flip(uint32_t flip)
{
    if (!s_inited) cap_init();
    for (int i = 0; i < s_memsnap_n; i++) {
        if (s_memsnap[i] != flip) continue;
#ifdef _WIN32
        char path[700];
        snprintf(path, sizeof path, "%s/mem_flip%06u.ps3cap", s_dir, (unsigned)flip);
        ps3cap_writer w;
        if (ps3cap_open(&w, path) != 0) { fprintf(stderr, "[PS3CAP] cannot write %s\n", path); return; }
        /* pass 1: size of the MEMS payload; pass 2: write it */
        uint64_t total = 0, bytes = 0;
        for (int pass = 0; pass < 2; pass++) {
            if (pass == 1) {
                char meta[256];
                snprintf(meta, sizeof meta, "{\"kind\": \"mem_snapshot\", \"format\": 1, \"flip\": %u, \"bytes\": %llu, \"producer\": \"ps3recomp old port\"}",
                         (unsigned)flip, (unsigned long long)bytes);
                ps3cap_chunk(&w, "META", PS3CAP_PHASE_IN, meta, strlen(meta));
                ps3cap_chunk_begin(&w, "MEMS", PS3CAP_PHASE_IN, total);
            }
            uint64_t off = 0;
            while (off < 0x100000000ull) {
                MEMORY_BASIC_INFORMATION mbi;
                if (!VirtualQuery(vm_base + off, &mbi, sizeof mbi)) break;
                uint64_t rend = (uint64_t)((uint8_t*)mbi.BaseAddress + mbi.RegionSize - vm_base);
                if (rend > 0x100000000ull) rend = 0x100000000ull;
                const int readable = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
                if (readable && rend > off) {
                    const uint32_t len = (uint32_t)(rend - off);
                    if (pass == 0) { total += 16 + ps3cap_pad8(len); bytes += len; }
                    else {
                        uint8_t h[16]; ps3cap_le64(h, off); ps3cap_le32(h + 8, len); ps3cap_le32(h + 12, 0);
                        ps3cap_put(&w, h, 16); ps3cap_put(&w, vm_base + off, len); ps3cap_chunk_end(&w, len);
                    }
                }
                off = rend > off ? rend : off + 0x1000;
            }
        }
        ps3cap_chunk_end(&w, total);
        ps3cap_close(&w);
        fprintf(stderr, "[PS3CAP] memory snapshot at flip %u: %llu MB -> %s\n", (unsigned)flip, (unsigned long long)(bytes >> 20), path);
#endif
    }
}

#endif /* PS3CAP */
