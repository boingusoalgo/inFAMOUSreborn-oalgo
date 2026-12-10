/* mock_job.c -- exercises spu_jobcap record and replay with a small fake SPU job.
 *
 *   mock_job record <capture>                 run the job on fake guest memory and record it
 *   mock_job replay <capture> <result> [bug]  replay the capture; bug = 1 changes the job's math,
 *                                             bug = 2 makes it read memory the capture never saw
 *
 * The job: read a work address from the inbound mailbox, DMA 256 bytes in, sum them, DMA the sum
 * out, bump a shared counter with GETLLAR/PUTLLC (first PUTLLC fails, as under contention), and
 * report through the outbound mailbox. Built and run by harness/tests/test_harness.py.
 */
#include "../spujob/spu_jobcap.h"
#include "../capture/ps3cap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint32_t w[4]; } u128x;   /* ps3recomp u128 layout: w[0] = preferred slot */

typedef struct env {
    u128x    gpr[128];
    uint8_t* ls;
    /* the "machine" the job talks to */
    uint32_t (*rdch)(struct env*, uint32_t ch);
    void     (*wrch)(struct env*, uint32_t ch, uint32_t v);
    void     (*get)(struct env*, uint32_t lsa, uint64_t ea, uint32_t size);
    void     (*put)(struct env*, uint32_t lsa, uint64_t ea, uint32_t size);
    uint32_t (*getllar)(struct env*, uint32_t lsa, uint64_t ea);
    uint32_t (*putllc)(struct env*, uint32_t lsa, uint64_t ea);   /* returns atomic_stat: 0 = success, 1 = lost */
    spu_jobcap* cap;
    uint8_t* mem;            /* live mode: 1 MB of fake guest memory */
    int      putllc_fails;   /* live mode: fail this many PUTLLCs first */
} env;

static uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void wbe32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

/* ----------------------------------------------------------------------- the job ---- */
static void job(env* e, int bug)
{
    const uint32_t work = e->rdch(e, 29);                 /* SPU_RdInMbox */
    e->get(e, 0x1000, work, 256);
    uint32_t sum = 0;
    for (int i = 0; i < 64; i++) sum += be32(e->ls + 0x1000 + 4 * i);
    if (bug == 1) sum ^= 1;
    if (bug == 2) e->get(e, 0x1800, 0x80000, 16);          /* memory the recorded job never read */
    memset(e->ls + 0x2000, 0, 16);
    wbe32(e->ls + 0x2000, sum);
    e->put(e, 0x2000, work + 0x1000, 16);
    for (;;) {                                             /* atomic counter at 0x5000 */
        e->getllar(e, 0x3000, 0x5000);
        wbe32(e->ls + 0x3000, be32(e->ls + 0x3000) + 1);
        if (e->putllc(e, 0x3000, 0x5000) == 0) break;
    }
    e->wrch(e, 28, sum);                                   /* SPU_WrOutMbox */
    e->gpr[3].w[0] = sum;
    e->gpr[4].w[0] = (uint32_t)e->rdch(e, 8);             /* SPU_RdDec: a timer, must come from the capture */
}

/* -------------------------------------------------------------------- live + record ---- */
static uint32_t live_rdch(env* e, uint32_t ch)
{
    static uint32_t dec = 0xFFFF0000u;
    const uint32_t v = ch == 29 ? 0x40000u : ch == 8 ? (dec -= 1234) : 0;
    spu_jobcap_rec_channel(e->cap, PS3CAP_EV_CH_READ, ch, v);
    return v;
}
static void live_wrch(env* e, uint32_t ch, uint32_t v) { spu_jobcap_rec_channel(e->cap, PS3CAP_EV_CH_WRITE, ch, v); }
static void live_get(env* e, uint32_t lsa, uint64_t ea, uint32_t size)
{
    memcpy(e->ls + lsa, e->mem + ea, size);
    spu_jobcap_rec_read(e->cap, PS3CAP_EV_READ, 0x40, ea, e->ls + lsa, size, 0);
}
static void live_put(env* e, uint32_t lsa, uint64_t ea, uint32_t size)
{
    spu_jobcap_rec_write(e->cap, PS3CAP_EV_WRITE, 0x20, ea, e->ls + lsa, size, 0, 1);
    memcpy(e->mem + ea, e->ls + lsa, size);
}
static uint32_t live_getllar(env* e, uint32_t lsa, uint64_t ea)
{
    memcpy(e->ls + lsa, e->mem + ea, 128);
    spu_jobcap_rec_read(e->cap, PS3CAP_EV_ATOM_READ, 0xD0, ea, e->ls + lsa, 128, 4);
    return 4;
}
static uint32_t live_putllc(env* e, uint32_t lsa, uint64_t ea)
{
    const int ok = e->putllc_fails-- <= 0;
    if (!ok) wbe32(e->mem + ea, be32(e->mem + ea) + 100);   /* "another SPU" bumped it first */
    if (ok) memcpy(e->mem + ea, e->ls + lsa, 128);
    spu_jobcap_rec_write(e->cap, PS3CAP_EV_ATOM_WRITE, 0xB4, ea, e->ls + lsa, 128, ok ? 0 : 1, ok);
    return ok ? 0 : 1;
}

/* --------------------------------------------------------------------------- replay ---- */
static uint32_t rp_rdch(env* e, uint32_t ch) { uint32_t v = 0; spu_jobcap_replay_chread(e->cap, PS3CAP_EV_CH_READ, ch, &v); return v; }
static void rp_wrch(env* e, uint32_t ch, uint32_t v) { spu_jobcap_replay_chwrite(e->cap, ch, v); }
static void rp_get(env* e, uint32_t lsa, uint64_t ea, uint32_t size) { spu_jobcap_replay_read(e->cap, PS3CAP_EV_READ, ea, e->ls + lsa, size, NULL); }
static void rp_put(env* e, uint32_t lsa, uint64_t ea, uint32_t size) { spu_jobcap_replay_write(e->cap, PS3CAP_EV_WRITE, 0x20, ea, e->ls + lsa, size, NULL, NULL); }
static uint32_t rp_getllar(env* e, uint32_t lsa, uint64_t ea) { uint32_t s = 0; spu_jobcap_replay_read(e->cap, PS3CAP_EV_ATOM_READ, ea, e->ls + lsa, 128, &s); return s; }
static uint32_t rp_putllc(env* e, uint32_t lsa, uint64_t ea) { uint32_t s = 0; int ap = 0; spu_jobcap_replay_write(e->cap, PS3CAP_EV_ATOM_WRITE, 0xB4, ea, e->ls + lsa, 128, &s, &ap); return s; }

int main(int argc, char** argv)
{
    if (argc < 3) { fprintf(stderr, "usage: mock_job record <cap> | replay <cap> <result> [bug]\n"); return 2; }
    static env e;
    e.ls = (uint8_t*)calloc(1, SPU_JOBCAP_LS_BYTES);
    if (!e.ls) return 2;
    if (strcmp(argv[1], "record") == 0) {
        e.mem = (uint8_t*)calloc(1, 1u << 20);
        for (uint32_t i = 0; i < 256; i++) e.mem[0x40000 + i] = (uint8_t)(i * 7 + 3);
        wbe32(e.mem + 0x5000, 41);
        e.putllc_fails = 1;
        for (int r = 0; r < 128; r++) e.gpr[r].w[0] = 0x1000u + (uint32_t)r;
        memset(e.ls + 0x100, 0xAB, 64);
        spu_jobcap_meta m; memset(&m, 0, sizeof m);
        m.entry_pc = 0x4000; m.return_pc = 0x0A2C; m.host_depth = 1; m.image_id = 1; m.resident_ovl = 205;
        e.cap = spu_jobcap_rec_begin(e.gpr, e.ls, &m);
        e.rdch = live_rdch; e.wrch = live_wrch; e.get = live_get; e.put = live_put;
        e.getllar = live_getllar; e.putllc = live_putllc;
        job(&e, 0);
        if (spu_jobcap_rec_end(e.cap, e.gpr, e.ls, argv[2], "\"producer\": \"mock_job\"") != 0) { fprintf(stderr, "write failed\n"); return 2; }
        printf("recorded %s\n", argv[2]);
        return 0;
    }
    if (strcmp(argv[1], "replay") == 0 && argc >= 4) {
        char err[256];
        e.cap = spu_jobcap_replay_load(argv[2], err, sizeof err);
        if (!e.cap) { fprintf(stderr, "%s\n", err); return 2; }
        memcpy(e.gpr, spu_jobcap_in_gpr(e.cap), SPU_JOBCAP_GPR_BYTES);
        memcpy(e.ls, spu_jobcap_in_ls(e.cap), SPU_JOBCAP_LS_BYTES);
        const spu_jobcap_meta* m = spu_jobcap_meta_of(e.cap);
        if (m->entry_pc != 0x4000 || m->return_pc != 0x0A2C || m->resident_ovl != 205) { fprintf(stderr, "meta did not round-trip\n"); return 2; }
        e.rdch = rp_rdch; e.wrch = rp_wrch; e.get = rp_get; e.put = rp_put;
        e.getllar = rp_getllar; e.putllc = rp_putllc;
        job(&e, argc > 4 ? atoi(argv[4]) : 0);
        const unsigned long long d = (unsigned long long)spu_jobcap_divergences(e.cap);
        if (spu_jobcap_replay_finish(e.cap, e.gpr, e.ls, argv[3], "\"producer\": \"mock_job\"") != 0) { fprintf(stderr, "write failed\n"); return 2; }
        printf("replayed -> %s (%llu divergences)\n", argv[3], d);
        return 0;
    }
    fprintf(stderr, "bad arguments\n");
    return 2;
}
