/* sched2.h -- the rebuild's job scheduler: worker lanes that sleep when there is nothing to do.
 *
 * The old port's SPURS kernel threads and the threads waiting on them find out about new work
 * and finished work by looking again: spin, or nap for a fixed time and look. Spinning costs a
 * core per spinner; napping adds up to a nap of latency per hand-off. Here both sides sleep on an
 * event count and are woken by the thread that changed something, so an idle lane costs nothing
 * and a hand-off costs one wake.
 *
 * Two layers:
 *   sched2_ec    the event count: "sleep unless something happened since I last looked".
 *   sched2_pool  N lanes, each calling a poll function (one pass of "is there work for me, if so
 *                do it") and sleeping between kicks; plus a second event count for threads that
 *                wait for work to finish.
 *
 * The poll function is the binding point: one pass of the SPURS kernel's workload selection for
 * that lane goes there unchanged, and every place that can make work appear calls
 * sched2_pool_kick(). See README.md.
 */
#ifndef SCHED2_H
#define SCHED2_H
#include <stdint.h>
#include "sched2_os.h"
#ifdef __cplusplus
extern "C" {
#endif

/* ---- event count ----
 * Waiter:   key = sched2_ec_prepare(ec);
 *           if (work is there) { sched2_ec_cancel(ec); ...take it... }
 *           else sched2_ec_wait(ec, key, timeout);
 * Notifier: make the work visible, then sched2_ec_notify(ec).
 * A notify that lands anywhere after prepare makes the wait return at once, so there is no
 * window in which a wake can be lost. Costs the notifier one atomic add and one load when nobody
 * sleeps. */
typedef struct sched2_ec {
    _Atomic uint32_t epoch;
    _Atomic uint32_t waiters;
} sched2_ec;

static inline uint32_t sched2_ec_prepare(sched2_ec* ec)
{
    atomic_fetch_add(&ec->waiters, 1);
    return atomic_load(&ec->epoch);
}
static inline void sched2_ec_cancel(sched2_ec* ec) { atomic_fetch_sub(&ec->waiters, 1); }
/* Returns 1 if a notify arrived, 0 if the timeout passed first (timeout_ns < 0: wait forever). */
static inline int sched2_ec_wait(sched2_ec* ec, uint32_t key, int64_t timeout_ns)
{
    int woke = 1;
    if (timeout_ns < 0) {
        while (atomic_load(&ec->epoch) == key) sched2_os_wait(&ec->epoch, key, -1);
    } else {
        const int64_t end = sched2_now_ns() + timeout_ns;
        while (atomic_load(&ec->epoch) == key) {
            const int64_t left = end - sched2_now_ns();
            if (left <= 0) { woke = 0; break; }
            sched2_os_wait(&ec->epoch, key, left);
        }
    }
    atomic_fetch_sub(&ec->waiters, 1);
    return woke;
}
static inline void sched2_ec_notify(sched2_ec* ec)
{
    atomic_fetch_add(&ec->epoch, 1);
    if (atomic_load(&ec->waiters)) sched2_os_wake(&ec->epoch, 1);
}

/* ---- lane pool ---- */
/* One pass for a lane: > 0 did some work (call again), 0 nothing to do (may sleep), < 0 lane exits. */
typedef int (*sched2_poll_fn)(void* user, unsigned lane);

typedef struct sched2_config {
    unsigned       lanes;
    sched2_poll_fn poll;
    void*          user;
    /* Called on each lane's thread before its first poll (thread naming, affinity, float mode). */
    void         (*lane_start)(void* user, unsigned lane);
    /* How long a lane keeps polling after its last work before it sleeps. A burst of jobs a few
     * microseconds apart then costs no sleep/wake at all. 0 = sleep at once. Default 20 us. */
    int64_t        spin_ns;
    /* Wake up and poll anyway after this long, in case something made work appear without a
     * kick. < 0 = never. Every such find is counted in stats.backstop_finds: that number should
     * be 0, and anything else names a missing sched2_pool_kick(). Default 2 ms. */
    int64_t        backstop_ns;
} sched2_config;

typedef struct sched2_stats {
    uint64_t passes;          /* poll calls that did work */
    uint64_t empty_polls;     /* poll calls that found nothing */
    uint64_t sleeps;          /* times a lane went to sleep */
    uint64_t backstop_wakes;  /* sleeps ended by the backstop timeout */
    uint64_t backstop_finds;  /* ...after which there was work: a kick was missing */
    uint64_t kicks, dones;
} sched2_stats;

typedef struct sched2_pool sched2_pool;

void         sched2_config_default(sched2_config* c);
sched2_pool* sched2_pool_create(const sched2_config* c);
/* Lanes finish their current pass and exit; joins them. */
void         sched2_pool_destroy(sched2_pool* p);

/* Work may have become available. Call after making it visible to the poll function. */
void sched2_pool_kick(sched2_pool* p);
/* Something a thread may be waiting for has finished. Call after making that visible. */
void sched2_pool_done(sched2_pool* p);
/* Sleep until pred(arg) is true; it is checked now and after every sched2_pool_done().
 * Returns 1 when it is true, 0 on timeout (timeout_ns < 0: none). spin_ns as for lanes. */
int  sched2_pool_wait(sched2_pool* p, int (*pred)(void* arg), void* arg, int64_t spin_ns, int64_t timeout_ns);

void sched2_pool_stats(sched2_pool* p, sched2_stats* out);

#ifdef __cplusplus
}
#endif
#endif
