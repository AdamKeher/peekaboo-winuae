/*
 * threading.cpp - od-unix/threading.cpp on Windows, with semaphores of the Windows API's own.
 *
 * od-unix's uae_sem is a pthread mutex and condition variable, and MinGW's winpthreads makes a
 * condition variable's signal a kernel semaphore's release. The Denise thread waits on one for
 * each line the emulator thread queues (drawing.cpp's write_sem): ~90,000 system calls a second
 * in turbo, 7.6% of the emulator thread (ZwReleaseSemaphore, perf-pass-2026-12.md).
 *
 * Here a semaphore is a flag set and taken with interlocked operations. A waiter spins on it a
 * short while before it parks on a condition variable (SRW lock), and a post only goes near the
 * lock when a waiter is parked: a Denise thread a line ahead is never woken by the kernel. The
 * rest - the atomics, the threads, uae_end_thread's detach (README, fixes to upstream) - is
 * od-unix's as it stands. Nothing outside this file reads a uae_sem_t's fields.
 */
#include <windows.h>

#include "sysconfig.h"
#include "sysdeps.h"

#include "threaddep/thread.h"
#include "uae.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

// Capture the startup thread before any emulator workers are created.
static const pthread_t main_thread_id = pthread_self();

bool is_mainthread(void)
{
    return pthread_equal(pthread_self(), main_thread_id) != 0;
}

uae_atomic atomic_and(volatile uae_atomic *p, uae_u32 v)
{
    return __sync_fetch_and_and(p, (uae_atomic)v);
}

uae_atomic atomic_or(volatile uae_atomic *p, uae_u32 v)
{
    return __sync_fetch_and_or(p, (uae_atomic)v);
}

uae_atomic atomic_inc(volatile uae_atomic *p)
{
    return __sync_add_and_fetch(p, 1);
}

uae_atomic atomic_dec(volatile uae_atomic *p)
{
    return __sync_sub_and_fetch(p, 1);
}

uae_u32 atomic_bit_test_and_reset(volatile uae_atomic *p, uae_u32 v)
{
    uae_atomic mask = (uae_atomic)1 << v;
    uae_atomic old = __sync_fetch_and_and(p, ~mask);
    return (old & mask) != 0;
}

namespace {

// What a uae_sem_t points at here (od-unix's struct uae_unix_sem is never made on Windows).
struct WinSem
{
    volatile LONG signaled;
    LONG manual_reset;
    volatile LONG waiters; // threads parked on `cv`, or holding `lock` on their way to it
    SRWLOCK lock;
    CONDITION_VARIABLE cv;
};

WinSem *win(uae_sem_t s)
{
    return reinterpret_cast<WinSem *>(s);
}

// The semaphore taken if it is set: a manual-reset one stays set.
bool take(WinSem *s)
{
    if (s->manual_reset) {
        return InterlockedCompareExchange(&s->signaled, 1, 1) != 0;
    }
    return InterlockedCompareExchange(&s->signaled, 0, 1) == 1;
}

// How long a waiter spins before it parks: longer than the Denise thread waits for its next line
// while the emulator thread runs (11 us a line at 290 frames a second), short beside a parked
// thread's wake-up. A wait that outlasts it costs this much CPU once.
constexpr LONGLONG kSpinMicroseconds = 30;

LONGLONG qpc_now()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

LONGLONG spin_ticks()
{
    static const LONGLONG ticks = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart * kSpinMicroseconds / 1000000;
    }();
    return ticks;
}

bool spin(WinSem *s)
{
    const LONGLONG end = qpc_now() + spin_ticks();
    for (;;) {
        for (int i = 0; i < 64; i++) {
            if (s->signaled && take(s)) {
                return true;
            }
            YieldProcessor();
        }
        if (qpc_now() >= end) {
            return false;
        }
    }
}

// 0 once taken; -1 when `ms` (0 not at all, negative for ever) passes first.
int wait(WinSem *s, int ms)
{
    if (take(s)) {
        return 0;
    }
    if (ms == 0) {
        return -1;
    }
    if (spin(s)) {
        return 0;
    }
    const ULONGLONG deadline = ms > 0 ? GetTickCount64() + ULONGLONG(ms) : 0;
    int result = -1;
    AcquireSRWLockExclusive(&s->lock);
    // Counted before the flag is read again (interlocked, both): a post that set it before this
    // is seen here, and one after sees a waiter and wakes it through the lock, which is held
    // until the sleep lets go of it.
    InterlockedIncrement(&s->waiters);
    for (;;) {
        if (take(s)) {
            result = 0;
            break;
        }
        DWORD left = INFINITE;
        if (ms > 0) {
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                break;
            }
            left = DWORD(deadline - now);
        }
        SleepConditionVariableSRW(&s->cv, &s->lock, left, 0);
    }
    InterlockedDecrement(&s->waiters);
    ReleaseSRWLockExclusive(&s->lock);
    return result;
}

} // namespace

void uae_sem_init(uae_sem_t *sem, int manual_reset, int initial_state)
{
    if (!sem) {
        return;
    }
    if (*sem) {
        WinSem *s = win(*sem);
        AcquireSRWLockExclusive(&s->lock);
        s->manual_reset = manual_reset ? 1 : 0;
        InterlockedExchange(&s->signaled, initial_state ? 1 : 0);
        ReleaseSRWLockExclusive(&s->lock);
        if (initial_state) {
            WakeAllConditionVariable(&s->cv);
        }
        return;
    }
    WinSem *s = (WinSem *)calloc(1, sizeof(WinSem));
    if (!s) {
        abort();
    }
    InitializeSRWLock(&s->lock);
    InitializeConditionVariable(&s->cv);
    s->manual_reset = manual_reset ? 1 : 0;
    s->signaled = initial_state ? 1 : 0;
    *sem = reinterpret_cast<uae_sem_t>(s);
}

void uae_sem_destroy(uae_sem_t *sem)
{
    if (!sem || !*sem) {
        return;
    }
    free(win(*sem));
    *sem = NULL;
}

void uae_sem_post(uae_sem_t *sem)
{
    if (!sem || !*sem) {
        return;
    }
    WinSem *s = win(*sem);
    InterlockedExchange(&s->signaled, 1);
    if (InterlockedCompareExchange(&s->waiters, 0, 0) > 0) {
        // A waiter between its count and its sleep holds the lock: the wake waits for the sleep.
        AcquireSRWLockExclusive(&s->lock);
        ReleaseSRWLockExclusive(&s->lock);
        if (s->manual_reset) {
            WakeAllConditionVariable(&s->cv);
        } else {
            WakeConditionVariable(&s->cv);
        }
    }
}

void uae_sem_unpost(uae_sem_t *sem)
{
    if (!sem || !*sem) {
        return;
    }
    InterlockedExchange(&win(*sem)->signaled, 0);
}

void uae_sem_wait(uae_sem_t *sem)
{
    if (!sem || !*sem) {
        return;
    }
    wait(win(*sem), -1);
}

int uae_sem_trywait(uae_sem_t *sem)
{
    return uae_sem_trywait_delay(sem, 0);
}

int uae_sem_trywait_delay(uae_sem_t *sem, int ms)
{
    if (!sem || !*sem) {
        return -1;
    }
    return wait(win(*sem), ms);
}

struct thread_start_data {
    uae_thread_function fn;
    void *arg;
};

static void *thread_entry(void *data)
{
    thread_start_data *tsd = (thread_start_data*)data;
    uae_thread_function fn = tsd->fn;
    void *arg = tsd->arg;
    free(tsd);
    fn(arg);
    return NULL;
}

int uae_start_thread(const TCHAR *, uae_thread_function f, void *arg, uae_thread_id *thread)
{
    thread_start_data *tsd = (thread_start_data*)calloc(1, sizeof(*tsd));
    tsd->fn = f;
    tsd->arg = arg;
    pthread_t tid;
    if (pthread_create(&tid, NULL, thread_entry, tsd) != 0) {
        free(tsd);
        return 0;
    }
    if (thread) {
        *thread = tid;
    } else {
        pthread_detach(tid);
    }
    return 1;
}

int uae_start_thread_fast(uae_thread_function f, void *arg, uae_thread_id *thread)
{
    return uae_start_thread(NULL, f, arg, thread);
}

void uae_end_thread(uae_thread_id *thread)
{
    if (thread) {
        if (*thread) {
            pthread_detach(*thread);
        }
        *thread = 0;
    }
}

void uae_set_thread_priority(uae_thread_id *, int)
{
}

uae_thread_id uae_thread_get_id(void)
{
    return pthread_self();
}
