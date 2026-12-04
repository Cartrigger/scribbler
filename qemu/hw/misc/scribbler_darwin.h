/*
 * scribbler: an emulator's timing on macOS.  Nothing here exists on Linux or Windows.
 *
 * macOS puts off the end of a wait ("timer coalescing") by a share of the time asked for, and
 * the share goes by a tier the process was given by whoever started it - not by anything the
 * emulator does.  A program started from a launchd job waits 8 times the time asked longer (1 ms
 * asked: up to 9; seen on GitHub's runner, 2026-12-03); one started by an application that is
 * not in front, or that macOS has put down for a nap, the same or worse; one of an application
 * in front, a quarter of the time asked.  QEMU's main loop also waits in whole milliseconds
 * here (there is no ppoll: g_poll).  A printer's chip sleeps between timers a millisecond and
 * less apart: every wake-up late by milliseconds, which the printer's emulators take for a busy
 * host and slow time for (printer_boards.c lag_tick(): "keeping chips in sync", up to 20
 * times), and the chips' signs of life come more than 8 ms apart (stall_beat).
 *
 * What an emulator can do about it, each part switched by a letter in SCRIBBLER_MAC_TIMING (not set:
 * MAC_TIMING_DEFAULT, "wr"; "0": nothing, as before).  Measured on GitHub's runner (macOS 26.7, a
 * virtual machine; `scribbler timing --emulators`, two chips at rest): started from the runner's
 * shell (a launchd job's child: timer tier 3, class of service clamped to "utility") the chips ran
 * at 0.09 of real time before, at 1.00 with w; started by the application at 0.84 before (the
 * whole milliseconds alone), at 1.00 with w.  q, i, t and a changed nothing by themselves in
 * either place (the clamp and the tier are not the process's to lift) and are not in the default;
 * they stay for a Mac where they may matter.  r: a 1 ms sleeper on the strict timer still came
 * over 8 ms apart now and then on the runner (2 to 4 times in 2 s), never under the real-time policy.
 *   q  every thread at the "user interactive" class of service (pthread_set_qos_class_self_np),
 *   i  ... or at "user initiated" (q wins if both)
 *   t  the process's own timer and throughput tiers at their best (task_policy_set)
 *   a  an activity told to the system: started by the user, "latency critical" - no nap, no
 *      coalescing (NSProcessInfo, reached without linking Foundation)
 *   w  waits that end when asked: the main loop's time to wait as a timer among what it waits
 *      for, and threads' sleeps on such a timer (kqueue EVFILT_TIMER with NOTE_CRITICAL and no
 *      leeway), not poll()'s whole milliseconds and nanosleep()
 *   r  the threads that only keep time (the chips' sign of life, the board's watch) under the
 *      real-time policy that audio threads have (THREAD_TIME_CONSTRAINT_POLICY)
 * `scribbler timing --emulators` measures each on the computer at hand.
 */
#ifndef HW_MISC_SCRIBBLER_DARWIN_H
#define HW_MISC_SCRIBBLER_DARWIN_H

#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <mach/task_policy.h>
#include <pthread/qos.h>
#include <sys/event.h>
#include <dlfcn.h>

#define MAC_TIMING_DEFAULT      "wr"
#define MAC_WAIT_BELOW_NS       1000000000LL    /* longer waits may end late */

static inline bool scribbler_mac(char part)
{
    static const char *parts;

    if (!parts) {
        const char *e = getenv("SCRIBBLER_MAC_TIMING");

        parts = e ? e : MAC_TIMING_DEFAULT;
    }
    return strchr(parts, part) != NULL;
}

/* at the start of every thread of the emulator's */
static inline void scribbler_mac_thread(void)
{
    if (scribbler_mac('q')) {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    } else if (scribbler_mac('i')) {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    }
}

/*
 * A thread that only keeps time - wakes, writes a word, sleeps: every period_ns it needs the
 * processor for a few microseconds, and soon.  (The least the kernel takes for the work is some
 * 50 us; a thread that works longer than it said is put back among the others.)
 */
static inline void scribbler_mac_thread_keeps_time(int64_t period_ns)
{
    mach_timebase_info_data_t tb;
    thread_time_constraint_policy_data_t p;

    if (!scribbler_mac('r') || mach_timebase_info(&tb) != KERN_SUCCESS || !tb.numer) {
        return;
    }
    p.period = period_ns * tb.denom / tb.numer;
    p.computation = 100000LL * tb.denom / tb.numer;
    p.constraint = MAX(period_ns / 2, 200000LL) * tb.denom / tb.numer;
    p.preemptible = TRUE;
    thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                      (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}

/* once, in the thread that runs the main loop */
static inline void scribbler_mac_process(void)
{
    scribbler_mac_thread();
    if (scribbler_mac('t')) {
        struct task_qos_policy q = { LATENCY_QOS_TIER_0, THROUGHPUT_QOS_TIER_0 };

        task_policy_set(mach_task_self(), TASK_BASE_QOS_POLICY, (task_policy_t)&q, TASK_QOS_POLICY_COUNT);
        task_policy_set(mach_task_self(), TASK_OVERRIDE_QOS_POLICY, (task_policy_t)&q, TASK_QOS_POLICY_COUNT);
    }
    if (scribbler_mac('a') && dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", RTLD_LAZY)) {
        /* [[NSProcessInfo processInfo] beginActivityWithOptions:reason:], kept for as long as the emulator runs */
        void *(*get_class)(const char *) = (void *(*)(const char *))dlsym(RTLD_DEFAULT, "objc_getClass");
        void *(*selector)(const char *) = (void *(*)(const char *))dlsym(RTLD_DEFAULT, "sel_registerName");
        void *send = dlsym(RTLD_DEFAULT, "objc_msgSend");

        if (get_class && selector && send && get_class("NSProcessInfo") && get_class("NSString")) {
            void *info = ((void *(*)(void *, void *))send)(get_class("NSProcessInfo"), selector("processInfo"));
            void *why = ((void *(*)(void *, void *, const char *))send)(get_class("NSString"), selector("stringWithUTF8String:"),
                                                                       "an emulated printer keeps its chips' time");
            /* NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical: the computer may still go to sleep */
            void *activity = info && why ? ((void *(*)(void *, void *, uint64_t, void *))send)(info, selector("beginActivityWithOptions:reason:"),
                                                                                              0x00EFFFFFULL | 0xFF00000000ULL, why) : NULL;
            if (activity) {
                ((void *(*)(void *, void *))send)(activity, selector("retain"));
            }
        }
    }
}

/* A timer of this thread's own that ends when asked (-1: none to be had). */
static inline int scribbler_mac_timer(void)
{
    static __thread int kq = -2;

    if (kq == -2) {
        kq = scribbler_mac('w') ? kqueue() : -1;
    }
    return kq;
}

static inline bool scribbler_mac_timer_set(int kq, int64_t ns, bool on)
{
    struct kevent64_s ev = {
        .ident = 1, .filter = EVFILT_TIMER, .flags = on ? EV_ADD | EV_ONESHOT : EV_DELETE,
        .fflags = on ? NOTE_NSECONDS | NOTE_CRITICAL | NOTE_LEEWAY : 0, .data = on ? MAX(ns, 1) : 0,
    };

    return kevent64(kq, &ev, 1, NULL, 0, 0, NULL) == 0;
}

/* a thread's sleep; false: not slept, sleep as before */
static inline bool scribbler_mac_sleep_ns(int64_t ns)
{
    int kq = scribbler_mac_timer();
    struct kevent64_s got;
    struct timespec most = { (ns + 100000000) / 1000000000, (ns + 100000000) % 1000000000 };
    int n;

    if (kq < 0 || ns <= 0 || !scribbler_mac_timer_set(kq, ns, true)) {
        return false;
    }
    do {
        n = kevent64(kq, NULL, 0, &got, 1, 0, &most);
    } while (n < 0 && errno == EINTR);
    if (n != 1) {
        scribbler_mac_timer_set(kq, 0, false);
    }
    return true;
}

/*
 * The main loop's wait: its time as a timer among the descriptors waited for.  -2: not done
 * here (wait as before); else what g_poll() gives.  Should a timer ever not end the wait - the
 * wait's own time, 100 ms more, ran out instead - this is said once and left for good.
 */
static inline int scribbler_mac_poll_ns(GPollFD *fds, guint nfds, int64_t timeout)
{
    static bool failed;
    int kq, ret;
    GPollFD *all;

    if (failed || timeout <= 0 || timeout >= MAC_WAIT_BELOW_NS || nfds > 1000) {
        return -2;
    }
    kq = scribbler_mac_timer();
    if (kq < 0 || !scribbler_mac_timer_set(kq, timeout, true)) {
        return -2;
    }
    all = g_newa(GPollFD, nfds + 1);
    memcpy(all, fds, nfds * sizeof(GPollFD));
    all[nfds] = (GPollFD){ .fd = kq, .events = G_IO_IN };
    ret = g_poll(all, nfds + 1, (timeout + 999999) / 1000000 + 100);
    if (ret == 0) {
        failed = true;
        fprintf(stderr, "scribbler: a timer did not end the main loop's wait on this macOS; waiting in whole milliseconds from now on\n");
    }
    scribbler_mac_timer_set(kq, 0, false);      /* (not there any more if it has been taken; ended or not, gone now) */
    if (ret > 0 && all[nfds].revents) {
        struct kevent64_s got;
        struct timespec none = { 0, 0 };

        kevent64(kq, NULL, 0, &got, 1, 0, &none);
        ret--;
    }
    memcpy(fds, all, nfds * sizeof(GPollFD));
    return ret;
}
#endif /* __APPLE__ */

#endif
