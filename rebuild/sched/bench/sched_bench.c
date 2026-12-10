/* A frame-shaped load on three ways of waiting. Build: cc -O2 -pthread -I.. sched_bench.c ../sched2.c -o sched_bench
 *
 * Each frame the main thread hands out a burst of jobs, waits until all are done, then is busy
 * elsewhere until the next frame. The same lanes and jobs run three ways:
 *   spin   lanes and the waiting thread look again in a pause loop (a core each, always)
 *   nap    lanes look, and sleep a fixed 250 us when there is nothing; the waiter does the same
 *   sleep  sched2: lanes and the waiter sleep on an event count and are woken by the kick / the finish
 * Reported: how long a burst takes from hand-out to all done, and the CPU time the process used.
 * This is a model of the shape of the problem, not the game's job mix.
 *
 * usage: sched_bench [lanes 3] [jobs per frame 12] [job us 100] [frame us 4000] [frames 400]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sched2.h"
#if !defined(_WIN32)
#include <sys/resource.h>
#endif

typedef struct { _Atomic int64_t avail, done; int64_t job_ns; sched2_pool* pool; _Atomic int stop; int mode; } world;
static world W;

static void burn(int64_t ns) { const int64_t end = sched2_now_ns() + ns; while (sched2_now_ns() < end) sched2_relax(); }
static int take(void)
{
    int64_t a = atomic_load(&W.avail);
    while (a > 0) if (atomic_compare_exchange_weak(&W.avail, &a, a - 1)) { burn(W.job_ns); atomic_fetch_add(&W.done, 1); return 1; }
    return 0;
}
static int poll_fn(void* u, unsigned lane) { (void)u; (void)lane; if (take()) { sched2_pool_done(W.pool); return 1; } return 0; }
static void nap(int64_t ns) { sched2_ec e = { 0, 0 }; sched2_ec_wait(&e, sched2_ec_prepare(&e), ns); }
static sched2_thread_ret SCHED2_THREAD_CALL lane_main(void* arg)
{
    (void)arg;
    while (!atomic_load(&W.stop)) {
        if (take()) continue;
        if (W.mode == 0) sched2_relax(); else nap(250000);
    }
    return 0;
}
static int64_t target;
static int all_done(void* a) { (void)a; return atomic_load(&W.done) >= target; }
static double cpu_seconds(void)
{
#if defined(_WIN32)
    return 0;
#else
    struct rusage u; getrusage(RUSAGE_SELF, &u);
    return u.ru_utime.tv_sec + u.ru_stime.tv_sec + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
#endif
}
static int cmp64(const void* a, const void* b) { int64_t x = *(const int64_t*)a, y = *(const int64_t*)b; return (x > y) - (x < y); }

int main(int argc, char** argv)
{
    const unsigned lanes = argc > 1 ? (unsigned)atoi(argv[1]) : 3;
    const int jobs = argc > 2 ? atoi(argv[2]) : 12;
    const int64_t job_ns = (argc > 3 ? atoi(argv[3]) : 100) * 1000ll, frame_ns = (argc > 4 ? atoi(argv[4]) : 4000) * 1000ll;
    const int frames = argc > 5 ? atoi(argv[5]) : 400;
    static const char* const names[] = { "spin", "nap", "sleep" };
    int64_t* lat = (int64_t*)malloc(sizeof(int64_t) * (size_t)frames);
    printf("%u lanes, %d jobs of %lld us per frame, %lld us frames, %d frames; a burst cannot take less than %lld us\n", lanes, jobs,
           (long long)job_ns / 1000, (long long)frame_ns / 1000, frames, (long long)(job_ns * ((jobs + (int)lanes - 1) / (int)lanes)) / 1000);
    for (int mode = 0; mode < 3; mode++) {
        memset(&W, 0, sizeof W); W.job_ns = job_ns; W.mode = mode; target = 0;
        sched2_thread th[64];
        if (mode == 2) {
            sched2_config c; sched2_config_default(&c); c.lanes = lanes; c.poll = poll_fn;
            W.pool = sched2_pool_create(&c);
        } else for (unsigned i = 0; i < lanes; i++) sched2_thread_start(&th[i], lane_main, 0);
        nap(20000000);
        const double c0 = cpu_seconds(); const int64_t t0 = sched2_now_ns();
        for (int f = 0; f < frames; f++) {
            const int64_t start = sched2_now_ns();
            target += jobs;
            atomic_fetch_add(&W.avail, jobs);
            if (mode == 2) { sched2_pool_kick(W.pool); sched2_pool_wait(W.pool, all_done, 0, 20000, -1); }
            else while (!all_done(0)) { if (mode == 0) sched2_relax(); else nap(250000); }
            lat[f] = sched2_now_ns() - start;
            /* the rest of the frame: the main thread is busy with its own work */
            const int64_t left = frame_ns - (sched2_now_ns() - start);
            if (left > 0) burn(left);
        }
        const double cpu = cpu_seconds() - c0; const double wall = (sched2_now_ns() - t0) / 1e9;
        sched2_stats st; memset(&st, 0, sizeof st);
        if (mode == 2) { sched2_pool_stats(W.pool, &st); sched2_pool_destroy(W.pool); }
        else { atomic_store(&W.stop, 1); for (unsigned i = 0; i < lanes; i++) sched2_thread_join(th[i]); }
        qsort(lat, (size_t)frames, sizeof *lat, cmp64);
        int64_t sum = 0; for (int f = 0; f < frames; f++) sum += lat[f];
        printf("  %-5s burst: mean %5lld us, median %5lld us, 99%% %5lld us   CPU %.2f s over %.2f s (%.2f cores)",
               names[mode], (long long)(sum / frames / 1000), (long long)lat[frames / 2] / 1000, (long long)lat[frames * 99 / 100] / 1000,
               cpu, wall, cpu / wall);
        if (mode == 2) printf("   %llu sleeps, %llu missed kicks", (unsigned long long)st.sleeps, (unsigned long long)st.backstop_finds);
        printf("\n");
    }
    free(lat);
    return 0;
}
