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

/*
 * Raises the calling thread for time-critical USB work (the libusb event loop
 * that reaps and resubmits the capture transfers) and lowers it again.
 *
 *   Windows  MMCSS "Capture" class, else THREAD_PRIORITY_HIGHEST
 *   macOS    the user-interactive QoS class
 *   Linux    SCHED_FIFO 10 if RLIMIT_RTPRIO allows, else nice -10 if RLIMIT_NICE
 *            does, else nice -10 through RealtimeKit; plus a PM QoS request of 0 us on /dev/cpu_dma_latency (when
 *            the node is writable) so the CPUs stay out of deep idle states
 *            for the duration, or a keep-busy thread instead (see
 *            marvin_thread_set_keep_busy); docs/reference/analog.md, "Power saving and
 *            capture reliability".
 *
 * Failing any of it is not an error: the thread just stays as it was.
 */
#ifndef MARVIN_THREAD_BOOST_H
#define MARVIN_THREAD_BOOST_H

#include <pthread.h>
#if defined(__linux__)
#include <sched.h>
#endif

typedef struct {
    int raised;                 /* priority was raised */
#if defined(_WIN32)
    void *mmcss;                /* MMCSS handle, or NULL */
    int old_priority;
#elif defined(__APPLE__)
    int old_qos;                /* qos_class_t before the boost */
#elif defined(__linux__)
    int rt, niced;              /* which of SCHED_FIFO / nice took effect */
    int rtkit;                  /* the nice value came from RealtimeKit */
    int old_policy, old_nice;
    struct sched_param old_param;
    int pmqos_fd;               /* open /dev/cpu_dma_latency, or -1 */
    int busy;                   /* the keep-busy thread is running (pmqos was refused) */
    pthread_t busy_thread;
    volatile int busy_stop;
#endif
} marvin_thread_boost_t;

void marvin_thread_boost(marvin_thread_boost_t *b);
void marvin_thread_unboost(marvin_thread_boost_t *b);
/* "raised (SCHED_FIFO)", "raised (nice -10)", "raised (nice -10, RealtimeKit)", "raised" or "normal" */
const char *marvin_thread_boost_desc(const marvin_thread_boost_t *b);
/* The CPU idle-state limit of a boosted thread for the log: "set", "not available, keeping a
 * core busy instead", ... */
const char *marvin_thread_boost_latency_desc(const marvin_thread_boost_t *b);

/* Raises the calling thread that has a deadline but is not a USB thread: the one that serves the 1394 bus
 * (the session's worker while the DV link is up, the DV playout's pump) and the playouts' producers.
 * Always below the USB threads:
 *   Windows  THREAD_PRIORITY_HIGHEST
 *   macOS    the user-interactive QoS class, relative priority -5
 *   Linux    SCHED_FIFO 5, else nice -8 (Android: always this one), each only where the limits allow it,
 *            else nice -8 through RealtimeKit
 * Threads it creates start at normal priority: on Linux by SCHED_RESET_ON_FORK (FFmpeg's too), on macOS
 * those made with marvin_thread_create_normal(). An FCP write response is a chain of EP1 round
 * trips, each a wake-up of this thread; at normal priority on a loaded PC they added up to more than
 * the camera's 100 ms (docs/reference/core-runtime.md, "Deadlines and priorities"). end() on another thread than begin()'s changes nothing. */
typedef struct {
    int raised;
    pthread_t thread;
#if defined(_WIN32)
    int old_priority;
#elif defined(__APPLE__)
    marvin_thread_boost_t boost;  /* what marvin_thread_create_normal() and the end go by */
#elif defined(__linux__)
    int old_policy, old_nice;
    struct sched_param old_param;
#endif
} marvin_thread_serve_t;

void marvin_thread_serve_begin(marvin_thread_serve_t *s);
void marvin_thread_serve_end(marvin_thread_serve_t *s);

/* pthread_create(t, NULL, fn, arg) for a thread that must run at normal priority (writers,
 * encoders, the closer), whichever thread creates it. On Linux a new thread inherits
 * SCHED_FIFO and the nice value, and on macOS the QoS class, so one created from the boosted
 * USB thread (a file opened from the read loop's callback) would otherwise compete with the
 * USB thread and starve the GUI: it gets the creator's priority from before the boost.
 * Windows threads always start at normal priority. Same return value as pthread_create. */
int marvin_thread_create_normal(pthread_t *t, void *(*fn)(void *), void *arg);

/* pthread_create(t, NULL, fn, arg) for a thread that must not take the process's termination
 * signals (SIGINT, SIGTERM, SIGHUP, SIGQUIT are blocked in it), so only the main thread handles
 * them. marvin_thread_create_normal() does the same. No-op difference on Windows. */
int marvin_thread_create_masked(pthread_t *t, void *(*fn)(void *), void *arg);

/* Process-wide keep-busy mode for the Linux read loops (marvin_api.h's marvin_set_cpu_keep_busy(),
 * same values): AUTO keeps a core busy only when /dev/cpu_dma_latency cannot be held (always
 * on Android, where apps cannot open it), ON always, OFF never. Takes effect at the next
 * marvin_thread_boost(). Other values are ignored. No effect on Windows and macOS. */
enum {
    MARVIN_THREAD_KEEP_BUSY_AUTO = 0,
    MARVIN_THREAD_KEEP_BUSY_ON = 1,
    MARVIN_THREAD_KEEP_BUSY_OFF = 2,
};
void marvin_thread_set_keep_busy(int mode);
int marvin_thread_get_keep_busy(void);

#endif
