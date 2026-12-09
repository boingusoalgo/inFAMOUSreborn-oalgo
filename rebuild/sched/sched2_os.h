/* sched2_os.h -- the few OS services the scheduler needs: wait on a 32-bit word, wake its
 * waiters, threads, a clock. Linux (futex) and Windows (WaitOnAddress). */
#ifndef SCHED2_OS_H
#define SCHED2_OS_H
#include <stdint.h>
#include <stdatomic.h>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
#  include <immintrin.h>
#  define sched2_relax() _mm_pause()
#else
#  define sched2_relax() ((void)0)
#endif

#if defined(_WIN32)
/* declared here so this header does not pull in <windows.h> */
#ifdef __cplusplus
extern "C" {
#endif
__declspec(dllimport) int __stdcall WaitOnAddress(volatile void* addr, void* compare, size_t size, unsigned long ms);
__declspec(dllimport) void __stdcall WakeByAddressAll(void* addr);
__declspec(dllimport) void __stdcall WakeByAddressSingle(void* addr);
__declspec(dllimport) int __stdcall QueryPerformanceCounter(int64_t* v);
__declspec(dllimport) int __stdcall QueryPerformanceFrequency(int64_t* v);
__declspec(dllimport) void* __stdcall CreateThread(void* sa, size_t stack, unsigned long (__stdcall* fn)(void*), void* arg, unsigned long flags, unsigned long* id);
__declspec(dllimport) unsigned long __stdcall WaitForSingleObject(void* h, unsigned long ms);
__declspec(dllimport) int __stdcall CloseHandle(void* h);
#ifdef __cplusplus
}
#endif
#pragma comment(lib, "synchronization.lib")

typedef void* sched2_thread;
typedef unsigned long sched2_thread_ret;
#define SCHED2_THREAD_CALL __stdcall

static inline int64_t sched2_now_ns(void)
{
    static int64_t freq;
    int64_t c;
    if (!freq) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (int64_t)((c / freq) * 1000000000ll + (c % freq) * 1000000000ll / freq);
}
/* Sleep while *addr == expect, at most timeout_ns (< 0: no limit). May return early. */
static inline void sched2_os_wait(_Atomic uint32_t* addr, uint32_t expect, int64_t timeout_ns)
{
    unsigned long ms = 0xFFFFFFFFul;                         /* INFINITE */
    if (timeout_ns >= 0) { ms = (unsigned long)((timeout_ns + 999999) / 1000000); if (!ms) ms = 1; }
    WaitOnAddress((volatile void*)addr, &expect, sizeof expect, ms);
}
static inline void sched2_os_wake(_Atomic uint32_t* addr, int all)
{ if (all) WakeByAddressAll((void*)addr); else WakeByAddressSingle((void*)addr); }
static inline int sched2_thread_start(sched2_thread* t, sched2_thread_ret (SCHED2_THREAD_CALL* fn)(void*), void* arg)
{ *t = CreateThread(0, 0, fn, arg, 0, 0); return *t ? 0 : -1; }
static inline void sched2_thread_join(sched2_thread t) { WaitForSingleObject(t, 0xFFFFFFFFul); CloseHandle(t); }

#else  /* Linux */
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/futex.h>

typedef pthread_t sched2_thread;
typedef void* sched2_thread_ret;
#define SCHED2_THREAD_CALL

static inline int64_t sched2_now_ns(void)
{ struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec; }
static inline void sched2_os_wait(_Atomic uint32_t* addr, uint32_t expect, int64_t timeout_ns)
{
    struct timespec ts, *tp = 0;
    if (timeout_ns >= 0) { ts.tv_sec = timeout_ns / 1000000000ll; ts.tv_nsec = timeout_ns % 1000000000ll; tp = &ts; }
    syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, expect, tp, 0, 0);
}
static inline void sched2_os_wake(_Atomic uint32_t* addr, int all)
{ syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, all ? INT_MAX : 1, 0, 0, 0); }
static inline int sched2_thread_start(sched2_thread* t, sched2_thread_ret (*fn)(void*), void* arg)
{ return pthread_create(t, 0, fn, arg); }
static inline void sched2_thread_join(sched2_thread t) { pthread_join(t, 0); }
#endif

#endif
