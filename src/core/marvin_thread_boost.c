/*
 * Pinnacle Studio 500-USB open driver
 * Copyright (C) 2026 Jonas Cz.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU Affero General Public License
 * for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#include "marvin_thread_boost.h"

#include <string.h>
#include <stdlib.h>
#ifndef _WIN32
#include <signal.h>
#endif

#if defined(_WIN32)
#include <windows.h>
#include <avrt.h>
#elif defined(__APPLE__)
#include <pthread/qos.h>
#elif defined(__linux__)
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#if !defined(__ANDROID__)
#include <dlfcn.h>
#define HAVE_RTKIT 1
#endif
#endif

#ifdef __linux__
#ifndef SCHED_IDLE
#define SCHED_IDLE 5 /* only declared with _GNU_SOURCE */
#endif
#ifndef SCHED_RESET_ON_FORK
#define SCHED_RESET_ON_FORK 0x40000000
#endif
#endif

static volatile int g_keep_busy = MARVIN_THREAD_KEEP_BUSY_AUTO;

/* The boost in effect on this thread (between marvin_thread_boost and marvin_thread_unboost), for
 * marvin_thread_create_normal(). */
static _Thread_local const marvin_thread_boost_t *t_boost;

void marvin_thread_set_keep_busy(int mode)
{
    if (mode == MARVIN_THREAD_KEEP_BUSY_AUTO || mode == MARVIN_THREAD_KEEP_BUSY_ON ||
        mode == MARVIN_THREAD_KEEP_BUSY_OFF)
        g_keep_busy = mode;
}

int marvin_thread_get_keep_busy(void)
{
    return g_keep_busy;
}

#if defined(__linux__)
/* Keeps one core out of the idle states when /dev/cpu_dma_latency is not available (a busy
 * core is enough: every wake-up the xHCI needs is then served by a running CPU or a shallow
 * one). SCHED_IDLE, so it only ever uses time nothing else wants. */
static void *busy_main(void *arg)
{
    marvin_thread_boost_t *b = arg;
    struct sched_param sp = { .sched_priority = 0 };
    pthread_setschedparam(pthread_self(), SCHED_IDLE, &sp);
    while (!b->busy_stop)
        for (int i = 0; i < 100000; i++)
            __asm__ __volatile__("" ::: "memory");
    return NULL;
}
#endif

#if defined(HAVE_RTKIT)
/* RealtimeKit (org.freedesktop.RealtimeKit1, on most desktops for PipeWire / PulseAudio): sets a thread's
 * negative nice value for a user whose limits do not allow it (down to -15; its policy: the user at the
 * machine, not over ssh). libdbus is loaded at run time, so nothing depends on it. Its real-time call is not
 * used: that needs RLIMIT_RTTIME on the whole process, and the kernel kills a process that exceeds it. */
static struct {
    void *(*bus_get_private)(int type, void *err);
    void (*set_exit_on_disconnect)(void *conn, unsigned on);
    void (*conn_close)(void *conn);
    void (*conn_unref)(void *conn);
    void *(*new_call)(const char *dest, const char *path, const char *iface, const char *method);
    unsigned (*append_args)(void *msg, int first_type, ...);
    void *(*send_block)(void *conn, void *msg, int timeout_ms, void *err);
    void (*msg_unref)(void *msg);
    int ok;
} g_dbus;

static void dbus_load(void)
{
    void *lib = dlopen("libdbus-1.so.3", RTLD_NOW | RTLD_LOCAL);   /* stays loaded */
    if (!lib)
        return;
    unsigned (*threads_init)(void) = NULL;
    const struct { void *fn; const char *name; } f[] = {
        { &g_dbus.bus_get_private, "dbus_bus_get_private" },
        { &g_dbus.set_exit_on_disconnect, "dbus_connection_set_exit_on_disconnect" },
        { &g_dbus.conn_close, "dbus_connection_close" },
        { &g_dbus.conn_unref, "dbus_connection_unref" },
        { &g_dbus.new_call, "dbus_message_new_method_call" },
        { &g_dbus.append_args, "dbus_message_append_args" },
        { &g_dbus.send_block, "dbus_connection_send_with_reply_and_block" },
        { &g_dbus.msg_unref, "dbus_message_unref" },
        { &threads_init, "dbus_threads_init_default" },
    };
    for (size_t i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
        void *sym = dlsym(lib, f[i].name);
        if (!sym)
            return;
        memcpy(f[i].fn, &sym, sizeof(sym));
    }
    g_dbus.ok = threads_init() != 0;
}

/* The calling thread's nice value through RealtimeKit; 0, -1 refused or not there. */
static int rtkit_nice(int nice)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, dbus_load);
    if (!g_dbus.ok)
        return -1;
    void *conn = g_dbus.bus_get_private(1 /* DBUS_BUS_SYSTEM */, NULL);
    if (!conn)
        return -1;
    g_dbus.set_exit_on_disconnect(conn, 0);
    int rc = -1;
    void *msg = g_dbus.new_call("org.freedesktop.RealtimeKit1", "/org/freedesktop/RealtimeKit1",
                                "org.freedesktop.RealtimeKit1", "MakeThreadHighPriority");
    uint64_t tid = (uint64_t)syscall(SYS_gettid);
    int32_t prio = nice;
    if (msg && g_dbus.append_args(msg, 't', &tid, 'i', &prio, 0)) {
        void *reply = g_dbus.send_block(conn, msg, 500, NULL);   /* NULL: an error reply or none in time */
        if (reply) {
            rc = 0;
            g_dbus.msg_unref(reply);
        }
    }
    if (msg)
        g_dbus.msg_unref(msg);
    g_dbus.conn_close(conn);
    g_dbus.conn_unref(conn);
    return rc;
}
#elif defined(__linux__)
static int rtkit_nice(int nice)
{
    (void)nice;
    return -1;
}
#endif

void marvin_thread_boost(marvin_thread_boost_t *b)
{
    memset(b, 0, sizeof(*b));
#if defined(_WIN32)
    DWORD task = 0;
    HANDLE h = AvSetMmThreadCharacteristicsW(L"Capture", &task);
    b->mmcss = h;
    if (h) {
        b->raised = 1;
        return;
    }
    b->old_priority = GetThreadPriority(GetCurrentThread());
    b->raised = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST) != 0;
#elif defined(__APPLE__)
    /* The closest thing to MMCSS: the top QoS class (user-interactive). */
    b->old_qos = (int)qos_class_self();
    b->raised = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0) == 0;
    if (b->raised)
        t_boost = b;
#elif defined(__linux__)
    /* Idle states: on a quiet machine, wake-ups from deep package C-states stall the xHCI for
     * 15-35 ms now and then, which cuts frames short (any busy core stopped it). A PM QoS
     * request of 0 us keeps the CPUs out of them for as long as the descriptor stays open.
     * /dev/cpu_dma_latency is root-only by default, so this works only where a udev rule or
     * the user's privileges allow it. */
    int keep_busy = g_keep_busy;
#if defined(__ANDROID__)
    /* An app cannot open it (SELinux; Termux without root neither), so AUTO means the
     * keep-busy thread there. Not even tried: every attempt would log an SELinux denial. */
    b->pmqos_fd = -1;
    if (keep_busy == MARVIN_THREAD_KEEP_BUSY_AUTO)
        keep_busy = MARVIN_THREAD_KEEP_BUSY_ON;
#else
    b->pmqos_fd = open("/dev/cpu_dma_latency", O_WRONLY);
    if (b->pmqos_fd >= 0) {
        int32_t zero = 0;
        if (write(b->pmqos_fd, &zero, sizeof(zero)) != (ssize_t)sizeof(zero)) {
            close(b->pmqos_fd);
            b->pmqos_fd = -1;
        }
    }
#endif
    /* AUTO: the busy core is only the fallback for a refused latency request. ON runs it
     * even next to a granted one (for a machine where the request alone is not enough);
     * OFF never (saves the power and heat of a busy core, at the risk of lost frames). */
    int want_busy = keep_busy == MARVIN_THREAD_KEEP_BUSY_ON ||
                    (keep_busy == MARVIN_THREAD_KEEP_BUSY_AUTO && b->pmqos_fd < 0);
    if (want_busy && pthread_create(&b->busy_thread, NULL, busy_main, b) == 0)
        b->busy = 1;
    /* Real-time FIFO if RLIMIT_RTPRIO / CAP_SYS_NICE allow it (a low priority is enough: the
     * thread sleeps in poll() between completions); otherwise a negative nice value, which
     * needs RLIMIT_NICE; otherwise that nice value through RealtimeKit. Without any of them the thread
     * stays at normal priority. */
    struct sched_param sp = { .sched_priority = 10 };
    pthread_t self = pthread_self();
    if (pthread_getschedparam(self, &b->old_policy, &b->old_param) == 0 &&
        pthread_setschedparam(self, SCHED_FIFO, &sp) == 0) {
        b->rt = b->raised = 1;
        t_boost = b;
        return;
    }
    pid_t tid = (pid_t)syscall(SYS_gettid);
    errno = 0;
    int old = getpriority(PRIO_PROCESS, (id_t)tid);
    if (errno == 0) {
        b->old_nice = old;
        int ok = setpriority(PRIO_PROCESS, (id_t)tid, -10) == 0;
        if (!ok)
            ok = b->rtkit = rtkit_nice(-10) == 0;
        if (ok) {
            b->niced = b->raised = 1;
            t_boost = b;
        }
    }
#endif
}

void marvin_thread_unboost(marvin_thread_boost_t *b)
{
    if (t_boost == b)
        t_boost = NULL;
#if defined(_WIN32)
    if (b->mmcss)
        AvRevertMmThreadCharacteristics((HANDLE)b->mmcss);
    else if (b->raised)
        SetThreadPriority(GetCurrentThread(), b->old_priority);
#elif defined(__APPLE__)
    if (b->raised)
        pthread_set_qos_class_self_np((qos_class_t)b->old_qos, 0);
#elif defined(__linux__)
    if (b->rt)
        pthread_setschedparam(pthread_self(), b->old_policy, &b->old_param);
    else if (b->niced)
        setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), b->old_nice);
    if (b->pmqos_fd >= 0)
        close(b->pmqos_fd);
    b->pmqos_fd = -1;
    if (b->busy) {
        b->busy_stop = 1;
        pthread_join(b->busy_thread, NULL);
        b->busy = 0;
    }
#endif
    b->raised = 0;
}

void marvin_thread_serve_begin(marvin_thread_serve_t *s)
{
    if (s->raised)
        return;
    s->thread = pthread_self();
#if defined(_WIN32)
    s->old_priority = GetThreadPriority(GetCurrentThread());
    s->raised = s->old_priority != THREAD_PRIORITY_ERROR_RETURN &&
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST) != 0;
#elif defined(__APPLE__)
    memset(&s->boost, 0, sizeof(s->boost));
    s->boost.old_qos = (int)qos_class_self();
    s->raised = s->boost.raised = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, -5) == 0;
    if (s->raised)
        t_boost = &s->boost;
#elif defined(__linux__)
    /* 0 = the calling thread. Without CAP_SYS_NICE the kernel does not let SCHED_RESET_ON_FORK be
     * taken off again, so it stays on after the end (harmless: it only concerns new threads). */
    int policy = sched_getscheduler(0);
    if (policy < 0 || sched_getparam(0, &s->old_param) != 0)
        return;
    s->old_policy = policy | SCHED_RESET_ON_FORK;
    id_t tid = (id_t)syscall(SYS_gettid);
    errno = 0;
    s->old_nice = getpriority(PRIO_PROCESS, tid);
    if (errno != 0)
        return;
    struct sched_param sp = { .sched_priority = 5 };
    if (sched_setscheduler(0, SCHED_FIFO | SCHED_RESET_ON_FORK, &sp) == 0)
        s->raised = 1;
    else if (sched_setscheduler(0, s->old_policy, &s->old_param) == 0 &&
             (setpriority(PRIO_PROCESS, tid, -8) == 0 || rtkit_nice(-8) == 0))
        s->raised = 1;
#endif
}

void marvin_thread_serve_end(marvin_thread_serve_t *s)
{
    if (s->raised && pthread_equal(s->thread, pthread_self())) {
#if defined(_WIN32)
        SetThreadPriority(GetCurrentThread(), s->old_priority);
#elif defined(__APPLE__)
        marvin_thread_unboost(&s->boost);
#elif defined(__linux__)
        sched_setscheduler(0, s->old_policy, &s->old_param);
        setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), s->old_nice);
#endif
    }
    s->raised = 0;
}

#if defined(__linux__)
struct normal_start {
    void *(*fn)(void *);
    void *arg;
    int nice;
};

/* Runs first on a thread created by a niced one: back to the creator's old nice value. */
static void *normal_start_main(void *p)
{
    struct normal_start ns = *(struct normal_start *)p;
    free(p);
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), ns.nice);
    return ns.fn(ns.arg);
}
#endif

static int create_normal(pthread_t *t, void *(*fn)(void *), void *arg)
{
    const marvin_thread_boost_t *b = t_boost;
#if defined(__APPLE__)
    if (b && b->raised) {
        pthread_attr_t a;
        if (pthread_attr_init(&a) == 0) {
            int rc = -1;
            if (pthread_attr_set_qos_class_np(&a, (qos_class_t)b->old_qos, 0) == 0)
                rc = pthread_create(t, &a, fn, arg);
            pthread_attr_destroy(&a);
            if (rc == 0)
                return 0;
        }
    }
#elif defined(__linux__)
    if (b && b->rt) {
        pthread_attr_t a;
        if (pthread_attr_init(&a) == 0) {
            int rc = -1;
            if (pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED) == 0 &&
                pthread_attr_setschedpolicy(&a, b->old_policy) == 0 &&
                pthread_attr_setschedparam(&a, &b->old_param) == 0)
                rc = pthread_create(t, &a, fn, arg);
            pthread_attr_destroy(&a);
            if (rc == 0)
                return 0;
        }
    } else if (b && b->niced) {
        struct normal_start *ns = malloc(sizeof(*ns));
        if (ns) {
            ns->fn = fn;
            ns->arg = arg;
            ns->nice = b->old_nice;
            int rc = pthread_create(t, NULL, normal_start_main, ns);
            if (rc != 0)
                free(ns);
            return rc;
        }
    }
#else
    (void)b;
#endif
    return pthread_create(t, NULL, fn, arg);
}

int marvin_thread_create_masked(pthread_t *t, void *(*fn)(void *), void *arg)
{
#ifdef _WIN32
    return pthread_create(t, NULL, fn, arg);
#else
    /* The new thread inherits the creator's signal mask. A Ctrl+C or kill is meant for the main
     * thread; on any other thread it would interrupt a USB transfer or a file write. */
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGHUP);
    sigaddset(&block, SIGQUIT);
    int masked = pthread_sigmask(SIG_BLOCK, &block, &old) == 0;
    int rc = pthread_create(t, NULL, fn, arg);
    if (masked)
        pthread_sigmask(SIG_SETMASK, &old, NULL);
    return rc;
#endif
}

int marvin_thread_create_normal(pthread_t *t, void *(*fn)(void *), void *arg)
{
#ifdef _WIN32
    return create_normal(t, fn, arg);
#else
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGHUP);
    sigaddset(&block, SIGQUIT);
    int masked = pthread_sigmask(SIG_BLOCK, &block, &old) == 0;
    int rc = create_normal(t, fn, arg);
    if (masked)
        pthread_sigmask(SIG_SETMASK, &old, NULL);
    return rc;
#endif
}

const char *marvin_thread_boost_desc(const marvin_thread_boost_t *b)
{
#if defined(__linux__)
    if (b->rt)
        return "raised (SCHED_FIFO)";
    if (b->niced)
        return b->rtkit ? "raised (nice -10, RealtimeKit)" : "raised (nice -10)";
    return "normal";
#else
    return b->raised ? "raised" : "normal";
#endif
}

const char *marvin_thread_boost_latency_desc(const marvin_thread_boost_t *b)
{
#if defined(__linux__)
    if (b->pmqos_fd >= 0)
        return b->busy ? "set, and keeping a core busy as well (keep-busy on)" : "set";
    if (b->busy)
        return "not available, keeping a core busy instead";
    return g_keep_busy == MARVIN_THREAD_KEEP_BUSY_OFF ? "not available (keep-busy off)" : "not available";
#else
    (void)b;
    return "not used on this platform";
#endif
}
