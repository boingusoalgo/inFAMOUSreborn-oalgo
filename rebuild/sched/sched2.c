/* sched2.c -- lane pool. See sched2.h. */
#include "sched2.h"
#include <stdlib.h>
#include <string.h>

typedef struct sched2_lane {
    sched2_pool*  pool;
    unsigned      index;
    sched2_thread thread;
    /* per-lane counters, read by sched2_pool_stats */
    _Atomic uint64_t passes, empty_polls, sleeps, backstop_wakes, backstop_finds;
    char pad[64];
} sched2_lane;

struct sched2_pool {
    sched2_config   cfg;
    sched2_ec       work;      /* lanes sleep here */
    char            pad0[56];
    sched2_ec       done;      /* waiters sleep here */
    char            pad1[56];
    _Atomic uint32_t stop;
    _Atomic uint64_t kicks, dones;
    sched2_lane*    lanes;
};

void sched2_config_default(sched2_config* c)
{
    memset(c, 0, sizeof *c);
    c->lanes = 1;
    c->spin_ns = 20000;
    c->backstop_ns = 2000000;
}

static sched2_thread_ret SCHED2_THREAD_CALL sched2_lane_main(void* arg)
{
    sched2_lane* const l = (sched2_lane*)arg;
    sched2_pool* const p = l->pool;
    const sched2_config* const c = &p->cfg;
    if (c->lane_start) c->lane_start(c->user, l->index);
    int64_t last_work = sched2_now_ns();
    while (!atomic_load_explicit(&p->stop, memory_order_relaxed)) {
        int r = c->poll(c->user, l->index);
        if (r < 0) break;
        if (r > 0) {
            atomic_fetch_add_explicit(&l->passes, 1, memory_order_relaxed);
            last_work = sched2_now_ns();
            continue;
        }
        atomic_fetch_add_explicit(&l->empty_polls, 1, memory_order_relaxed);
        if (c->spin_ns > 0 && sched2_now_ns() - last_work < c->spin_ns) { sched2_relax(); continue; }

        /* look once more with the wait registered: a kick from here on ends the wait at once */
        const uint32_t key = sched2_ec_prepare(&p->work);
        if (atomic_load(&p->stop)) { sched2_ec_cancel(&p->work); break; }
        r = c->poll(c->user, l->index);
        if (r != 0) {
            sched2_ec_cancel(&p->work);
            if (r < 0) break;
            atomic_fetch_add_explicit(&l->passes, 1, memory_order_relaxed);
            last_work = sched2_now_ns();
            continue;
        }
        atomic_fetch_add_explicit(&l->sleeps, 1, memory_order_relaxed);
        if (!sched2_ec_wait(&p->work, key, c->backstop_ns)) {
            atomic_fetch_add_explicit(&l->backstop_wakes, 1, memory_order_relaxed);
            if (atomic_load(&p->stop)) break;
            r = c->poll(c->user, l->index);
            if (r < 0) break;
            if (r > 0) {       /* work was there and nobody said so */
                atomic_fetch_add_explicit(&l->backstop_finds, 1, memory_order_relaxed);
                atomic_fetch_add_explicit(&l->passes, 1, memory_order_relaxed);
                last_work = sched2_now_ns();
            }
        }
    }
    return 0;
}

sched2_pool* sched2_pool_create(const sched2_config* c)
{
    if (!c || !c->poll || !c->lanes) return 0;
    sched2_pool* p = (sched2_pool*)calloc(1, sizeof *p);
    if (!p) return 0;
    p->cfg = *c;
    p->lanes = (sched2_lane*)calloc(c->lanes, sizeof *p->lanes);
    if (!p->lanes) { free(p); return 0; }
    for (unsigned i = 0; i < c->lanes; i++) {
        p->lanes[i].pool = p;
        p->lanes[i].index = i;
        if (sched2_thread_start(&p->lanes[i].thread, sched2_lane_main, &p->lanes[i])) {
            p->cfg.lanes = i;
            sched2_pool_destroy(p);
            return 0;
        }
    }
    return p;
}

void sched2_pool_destroy(sched2_pool* p)
{
    if (!p) return;
    atomic_store(&p->stop, 1);
    sched2_ec_notify(&p->work);
    sched2_ec_notify(&p->done);
    for (unsigned i = 0; i < p->cfg.lanes; i++) sched2_thread_join(p->lanes[i].thread);
    free(p->lanes);
    free(p);
}

void sched2_pool_kick(sched2_pool* p)
{
    atomic_fetch_add_explicit(&p->kicks, 1, memory_order_relaxed);
    sched2_ec_notify(&p->work);
}

void sched2_pool_done(sched2_pool* p)
{
    atomic_fetch_add_explicit(&p->dones, 1, memory_order_relaxed);
    sched2_ec_notify(&p->done);
}

int sched2_pool_wait(sched2_pool* p, int (*pred)(void*), void* arg, int64_t spin_ns, int64_t timeout_ns)
{
    const int64_t start = sched2_now_ns();
    for (;;) {
        if (pred(arg)) return 1;
        const int64_t waited = sched2_now_ns() - start;
        if (timeout_ns >= 0 && waited >= timeout_ns) return 0;
        if (spin_ns > 0 && waited < spin_ns) { sched2_relax(); continue; }
        const uint32_t key = sched2_ec_prepare(&p->done);
        if (pred(arg)) { sched2_ec_cancel(&p->done); return 1; }
        sched2_ec_wait(&p->done, key, timeout_ns < 0 ? -1 : timeout_ns - waited);
    }
}

void sched2_pool_stats(sched2_pool* p, sched2_stats* out)
{
    memset(out, 0, sizeof *out);
    for (unsigned i = 0; i < p->cfg.lanes; i++) {
        out->passes += atomic_load(&p->lanes[i].passes);
        out->empty_polls += atomic_load(&p->lanes[i].empty_polls);
        out->sleeps += atomic_load(&p->lanes[i].sleeps);
        out->backstop_wakes += atomic_load(&p->lanes[i].backstop_wakes);
        out->backstop_finds += atomic_load(&p->lanes[i].backstop_finds);
    }
    out->kicks = atomic_load(&p->kicks);
    out->dones = atomic_load(&p->dones);
}
