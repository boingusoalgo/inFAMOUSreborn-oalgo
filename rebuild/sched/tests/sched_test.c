/* Scheduler tests. Build: cc -O2 -pthread -I.. sched_test.c ../sched2.c -o sched_test
 *
 * 1. no lost wake-ups: producers add work and kick at random moments while lanes go to sleep and
 *    wake; the backstop is off, so a single lost wake-up hangs the test (caught by the deadline).
 * 2. waiters: threads waiting for a count to be reached are all released.
 * 3. an idle pool uses no CPU.
 * 4. the backstop finds work that was added without a kick, and counts it.
 * 5. a pool can be destroyed while its lanes sleep.
 */
#include <stdio.h>
#include <stdlib.h>
#include "sched2.h"
#if !defined(_WIN32)
#include <sys/resource.h>
#endif

typedef struct {
    sched2_pool* pool;
    _Atomic int64_t avail, taken, target;
    char pad[64];
} world;

static int take(void* user, unsigned lane)
{
    world* w = (world*)user; (void)lane;
    int64_t a = atomic_load(&w->avail);
    while (a > 0) {
        if (atomic_compare_exchange_weak(&w->avail, &a, a - 1)) {
            atomic_fetch_add(&w->taken, 1);
            sched2_pool_done(w->pool);
            return 1;
        }
    }
    return 0;
}
static int all_taken(void* arg) { world* w = (world*)arg; return atomic_load(&w->taken) >= atomic_load(&w->target); }

static uint64_t rs = 88172645463325252ull;
typedef struct { world* w; int n; uint64_t seed; } prod;
static sched2_thread_ret SCHED2_THREAD_CALL producer(void* arg)
{
    prod* p = (prod*)arg; uint64_t s = p->seed;
    for (int i = 0; i < p->n; i++) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        const unsigned k = (unsigned)(s >> 20) & 1023u;
        if (k < 8) { const int64_t end = sched2_now_ns() + (int64_t)(k + 1) * 30000; while (sched2_now_ns() < end) sched2_relax(); }
        else for (unsigned j = 0; j < (k & 63u); j++) sched2_relax();
        atomic_fetch_add(&p->w->avail, 1);
        sched2_pool_kick(p->w->pool);
    }
    return 0;
}
static sched2_thread_ret SCHED2_THREAD_CALL waiter(void* arg)
{
    world* w = (world*)arg;
    return (sched2_thread_ret)(intptr_t)!sched2_pool_wait(w->pool, all_taken, w, 0, 30ll * 1000000000ll);
}

static double cpu_seconds(void)
{
#if defined(_WIN32)
    return 0;
#else
    struct rusage u; getrusage(RUSAGE_SELF, &u);
    return u.ru_utime.tv_sec + u.ru_stime.tv_sec + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
#endif
}
static void sleep_ns(int64_t ns) { sched2_ec e = { 0, 0 }; sched2_ec_wait(&e, sched2_ec_prepare(&e), ns); }

#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); return 1; } } while (0)

int main(int argc, char** argv)
{
    const int per = argc > 1 ? atoi(argv[1]) : 200000;
    (void)rs;
    /* 1 + 2 */
    for (int round = 0; round < 3; round++) {
        static world w; atomic_store(&w.avail, 0); atomic_store(&w.taken, 0);
        const unsigned lanes = round == 0 ? 1 : round == 1 ? 3 : 6;
        const int nprod = 3, nwait = 4;
        atomic_store(&w.target, (int64_t)per * nprod);
        sched2_config c; sched2_config_default(&c);
        c.lanes = lanes; c.poll = take; c.user = &w; c.backstop_ns = -1; c.spin_ns = round == 2 ? 0 : 2000;
        w.pool = sched2_pool_create(&c);
        CHECK(w.pool, "pool create");
        sched2_thread pt[3], wt[4]; prod pa[3];
        for (int i = 0; i < nwait; i++) sched2_thread_start(&wt[i], waiter, &w);
        for (int i = 0; i < nprod; i++) { pa[i] = (prod){ &w, per, 0x9E3779B97F4A7C15ull * (uint64_t)(i + 1 + round * 7) }; sched2_thread_start(&pt[i], producer, &pa[i]); }
        const int got = sched2_pool_wait(w.pool, all_taken, &w, 0, 60ll * 1000000000ll);
        sched2_stats st; sched2_pool_stats(w.pool, &st);
        CHECK(got, "lost wake-up: %lld of %lld taken with %u lanes (sleeps %llu)", (long long)atomic_load(&w.taken),
              (long long)atomic_load(&w.target), lanes, (unsigned long long)st.sleeps);
        for (int i = 0; i < nprod; i++) sched2_thread_join(pt[i]);
        for (int i = 0; i < nwait; i++) sched2_thread_join(wt[i]);
        CHECK(atomic_load(&w.taken) == (int64_t)per * nprod && atomic_load(&w.avail) == 0, "count mismatch");
        CHECK(st.backstop_wakes == 0, "backstop fired while off");
        printf("ok   %u lanes: %lld items, %llu sleeps, %llu kicks\n", lanes, (long long)atomic_load(&w.taken),
               (unsigned long long)st.sleeps, (unsigned long long)st.kicks);
        sched2_pool_destroy(w.pool);
    }
    /* 3 + 5 */
    {
        static world w; atomic_store(&w.avail, 0);
        sched2_config c; sched2_config_default(&c);
        c.lanes = 6; c.poll = take; c.user = &w; c.backstop_ns = -1;
        w.pool = sched2_pool_create(&c);
        sleep_ns(50000000);
        const double c0 = cpu_seconds();
        sleep_ns(500000000);
        const double used = cpu_seconds() - c0;
        sched2_stats st; sched2_pool_stats(w.pool, &st);
        sched2_pool_destroy(w.pool);
        CHECK(used < 0.02, "idle pool used %.3f s of CPU in 0.5 s", used);
        printf("ok   6 idle lanes for 0.5 s: %.4f s of CPU, destroyed while asleep\n", used);
    }
    /* 4 */
    {
        static world w; atomic_store(&w.avail, 0); atomic_store(&w.taken, 0); atomic_store(&w.target, 5);
        sched2_config c; sched2_config_default(&c);
        c.lanes = 2; c.poll = take; c.user = &w; c.backstop_ns = 1000000; c.spin_ns = 0;
        w.pool = sched2_pool_create(&c);
        for (int i = 0; i < 5; i++) { sleep_ns(20000000); atomic_fetch_add(&w.avail, 1); /* no kick */ }
        const int got = sched2_pool_wait(w.pool, all_taken, &w, 0, 5ll * 1000000000ll);
        sched2_stats st; sched2_pool_stats(w.pool, &st);
        sched2_pool_destroy(w.pool);
        CHECK(got, "backstop did not find unkicked work");
        CHECK(st.backstop_finds == 5, "backstop_finds %llu, expected 5", (unsigned long long)st.backstop_finds);
        printf("ok   backstop found 5 of 5 items added without a kick\n");
    }
    printf("ALL PASSED\n");
    return 0;
}
