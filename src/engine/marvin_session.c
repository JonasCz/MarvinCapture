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

#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* dladdr / Dl_info on glibc */
#endif
#include "marvin_session_priv.h"
#include "marvin_session.h"
#include "dv_subcode.h"
#include "dv_audio.h"
#include "hdv_aux.h"
#include "dv_error.h"
#include "hdv_error.h"
#include "marvin_estimate.h"
#include "marvin_signal_gap.h"
#include "marvin_freeprobe.h"
#include "marvin_handover.h"
#include "marvin_devwait.h"
#include "marvin_devsel.h"
#include "marvin_av_level.h"
#include "marvin_format_opts.h"
#include "marvin_stop.h"
#include "marvin_keepup.h"
#include "marvin_vidfmt.h"
#include "marvin_ui_text.h"
#include "marvin_deck_modes.h"
#include "marvin_naming.h"
#include "marvin_settings.h"
#include "marvin_controls.h"
#include "marvin_exe_dir.h"
#include "../core/marvin_thread_boost.h"
#include "../core/marvin_hw_enum.h"
#include "../core/marvin_hw_cfg.h"
#include "../core/marvin_str.h"
#include "../core/marvin_log.h"
#include "../core/marvin_fs.h"
#include "marvin_swdec.h"
#include "marvin_fpkt.h"
#include "marvin_dvsynth.h"
#include "marvin_dvcap.h"
#include "marvin_asrc_anacap.h"
#include "marvin_colstd.h"
#include "marvin_rawsamples.h"
#include "../core/marvin_hw_mode.h"
#include "../core/p1394_transport.h"

/* a software decoder option as the user set it (session locked) */
#define SW_OPT(s, c) ((s)->sw_opts[(c) - MARVIN_CTL_DECODER])
static marvin_anacap_policy_t session_policy_locked(const marvin_session_t *s);
#include "../sinks/sinks_internal.h"
#include "../sinks/marvin_stdout.h"
#include "../sinks/marvin_hwenc.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h> /* strcasecmp */
#include <time.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h> /* dladdr */
#include <sys/statvfs.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <sys/vfs.h>
#include <linux/magic.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h> /* _NSGetExecutablePath */
#include <sys/mount.h>   /* statfs, f_fstypename */
#endif
#include <unistd.h>
#endif

/* ========================================================================
 * time / small helpers
 * ==================================================================== */

/* The analog source (marvin_asrc.h): registered once for the process, taken by each session at open.
 * NULL: no analog input in this build. */
static const marvin_asrc_ops_t *volatile g_asrc;

void marvin_session_set_analog_source(const marvin_asrc_ops_t *ops)
{
    g_asrc = ops;
}

int marvin_session_analog_available(void)
{
    return g_asrc != NULL;
}

const char *marvin_session_analog_unavailable_text(void)
{
    /* only without a registered source (marvin_api.c registers marvin_asrc_anacap at library init) */
    return "Analog capture is not available in this build (it has no analog source)";
}

/* An analog source op on the open source; MARVIN_HW_ERR_NOT_READY when there is none. */
#define ASRC(s, op, ...)                                                                            \
    ((s)->asrc && (s)->asrc->op && (s)->asrc_ctx ? (s)->asrc->op((s)->asrc_ctx, __VA_ARGS__)         \
                                                 : MARVIN_HW_ERR_NOT_READY)

double marvin_session_now(void)
{
#if defined(_WIN32)
    static LARGE_INTEGER freq;
    static int have_freq;
    if (!have_freq) { QueryPerformanceFrequency(&freq); have_freq = 1; }
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
#endif
}

static void sleep_ms(int ms)
{
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

#define LOCK_LOG_S 0.5

void marvin_session_lock_at(marvin_session_t *s, const char *where)
{
    if (pthread_mutex_trylock(&s->mtx) != 0) {
        const char *holder = s->mtx_where;   /* who had it when we began to wait (may move on) */
        double t0 = marvin_session_now();
        pthread_mutex_lock(&s->mtx);
        double waited = marvin_session_now() - t0;
        if (waited >= LOCK_LOG_S)
            marvin_logf(MARVIN_LOG_WARN, "diag: %s waited %.0f ms for the session lock (held by %s)\n",
                        where, waited * 1000.0, holder ? holder : "the worker");
    }
    s->mtx_where = where;
    s->mtx_t0 = marvin_session_now();
}

void marvin_session_unlock(marvin_session_t *s)
{
    const char *where = s->mtx_where;
    double held = where ? marvin_session_now() - s->mtx_t0 : 0;
    s->mtx_where = NULL;
    pthread_mutex_unlock(&s->mtx);
    if (held >= LOCK_LOG_S)
        marvin_logf(MARVIN_LOG_WARN, "diag: %s held the session lock for %.0f ms\n", where, held * 1000.0);
}

/* ========================================================================
 * event queue
 * ==================================================================== */

/* Process-wide events (s == NULL): the core's log lines, which marvin_log
 * routes here through marvin_api.c's sink whether or not a session is open. */
static marvin_event_t g_evq[MARVIN_EVQ_CAP];
static unsigned g_evq_head, g_evq_count;
static unsigned g_evq_log_dropped;   /* log lines pushed out of the full queue, not yet announced */
static pthread_mutex_t g_evq_mtx = PTHREAD_MUTEX_INITIALIZER;

static void evq_push(marvin_event_t *q, unsigned *head, unsigned *count, pthread_mutex_t *mtx,
                     unsigned *log_dropped, marvin_event_kind_t kind, int32_t a, const char *text)
{
    pthread_mutex_lock(mtx);
    if (*count == MARVIN_EVQ_CAP) {
        /* drop the oldest LOG event if any, else the oldest event of any kind */
        unsigned victim = *head;
        for (unsigned i = 0; i < *count; i++) {
            unsigned idx = (*head + i) % MARVIN_EVQ_CAP;
            if (q[idx].kind == MARVIN_EVT_LOG) { victim = idx; break; }
        }
        if (log_dropped && q[victim].kind == MARVIN_EVT_LOG)
            (*log_dropped)++;
        /* Close the gap: everything older than the victim moves up one
         * slot, keeping its order, and the freed head slot is dropped. */
        for (unsigned i = victim; i != *head; ) {
            unsigned prev = (i + MARVIN_EVQ_CAP - 1) % MARVIN_EVQ_CAP;
            q[i] = q[prev];
            i = prev;
        }
        *head = (*head + 1) % MARVIN_EVQ_CAP;
        (*count)--;
    }
    unsigned tail = (*head + *count) % MARVIN_EVQ_CAP;
    marvin_event_t *e = &q[tail];
    e->size = sizeof(*e);
    e->kind = kind;
    e->a = a;
    e->text[0] = 0;
    if (text) {
        strncpy(e->text, text, sizeof(e->text) - 1);
        e->text[sizeof(e->text) - 1] = 0;
    }
    (*count)++;
    pthread_mutex_unlock(mtx);
}

static int evq_poll(marvin_event_t *q, unsigned *head, unsigned *count, pthread_mutex_t *mtx,
                    unsigned *log_dropped, marvin_event_t *out)
{
    /* a caller built against an older, shorter marvin_event_t gets those fields only (0: no size set) */
    size_t n = out->size;
    if (n == 0 || n > sizeof(*out))
        n = sizeof(*out);
    if (n < sizeof(uint32_t))
        return 0;
    pthread_mutex_lock(mtx);
    if (log_dropped && *log_dropped) {
        /* one marker for the lines that did not fit, so a reader of the log knows it has gaps */
        marvin_event_t m;
        memset(&m, 0, sizeof(m));
        m.size = sizeof(m);
        m.kind = MARVIN_EVT_LOG;
        m.a = (int32_t)MARVIN_LOG_WARN;
        snprintf(m.text, sizeof(m.text), "%u log lines dropped", *log_dropped);
        *log_dropped = 0;
        memcpy(out, &m, n);
        out->size = (uint32_t)n;
        pthread_mutex_unlock(mtx);
        return 1;
    }
    if (*count == 0) {
        pthread_mutex_unlock(mtx);
        return 0;
    }
    memcpy(out, &q[*head], n);
    out->size = (uint32_t)n;
    *head = (*head + 1) % MARVIN_EVQ_CAP;
    (*count)--;
    pthread_mutex_unlock(mtx);
    return 1;
}

void marvin_session_push_event(marvin_session_t *s, marvin_event_kind_t kind, int32_t a, const char *text)
{
    if (!s)
        evq_push(g_evq, &g_evq_head, &g_evq_count, &g_evq_mtx, &g_evq_log_dropped, kind, a, text);
    else
        evq_push(s->evq, &s->evq_head, &s->evq_count, &s->evq_mtx, NULL, kind, a, text);
}

int marvin_session_poll_event(marvin_session_t *s, marvin_event_t *out)
{
    if (!s)
        return evq_poll(g_evq, &g_evq_head, &g_evq_count, &g_evq_mtx, &g_evq_log_dropped, out);
    return evq_poll(s->evq, &s->evq_head, &s->evq_count, &s->evq_mtx, NULL, out);
}

/* How long a bring-up took last time, per input kind (DV, analog): the
 * progress bar is elapsed time over this, since the steps differ too much in
 * length (and mostly have no measurable size) for a per-step percentage. */
static double g_prepare_expected_s[2] = { 7.0, 4.0 };

static void rate_persist(marvin_session_t *s);

/* The state the API reports. A requested capture that has not begun yet (after
 * the rewind: PLAY sent, waiting for the first frame / the stream kind) is
 * internally READY, but it is a running capture to the caller: it must not
 * look idle, or a UI would offer "start" for three seconds and a script would
 * think the capture was over. */
static marvin_state_t visible_state(const marvin_session_t *s)
{
    return s->state == MARVIN_STATE_READY && s->capture_want_start ? MARVIN_STATE_CAPTURING : s->state;
}

static void set_state(marvin_session_t *s, marvin_state_t st)
{
    int kind = s->input == MARVIN_INPUT_DV ? 0 : 1;
    /* A bring-up that worked clears the back-off of the device (marvin_handover.h; failures are
     * counted by set_init_error()). */
    if (!s->is_replay && st == MARVIN_STATE_READY && s->state != MARVIN_STATE_READY)
        marvin_handover_succeeded(s->device_id);
    if (st == MARVIN_STATE_PREPARING && s->state != MARVIN_STATE_PREPARING) {
        s->prepare_start_s = marvin_session_now();
    } else if (s->state == MARVIN_STATE_PREPARING && st == MARVIN_STATE_READY && s->prepare_start_s > 0) {
        double took = marvin_session_now() - s->prepare_start_s;
        if (took > 0.5 && took < 60)
            g_prepare_expected_s[kind] = took;
        s->prepare_start_s = 0;
    }
    if (s->state == MARVIN_STATE_CAPTURING && st != MARVIN_STATE_CAPTURING &&
        s->stream_kind == MARVIN_KIND_ANALOG && s->active_format == MARVIN_FMT_ANALOG_FFV1_MKV)
        rate_persist(s);
    if (st != s->state) {
        static const char *const names[] = { "closed", "preparing", "ready", "capturing",
                                              "stopping", "rewinding", "error" };
        marvin_logf(MARVIN_LOG_DEBUG, "session: state %s\n",
                    (unsigned)st < sizeof(names) / sizeof(names[0]) ? names[st] : "?");
    }
    s->state = st;
    if (s->lock) {
        marvin_hw_lock_state_t ls = MARVIN_HW_LOCK_READY;
        if (st == MARVIN_STATE_PREPARING || st == MARVIN_STATE_REWINDING)
            ls = MARVIN_HW_LOCK_PREPARING;
        else if (st == MARVIN_STATE_CAPTURING || st == MARVIN_STATE_STOPPING)
            ls = MARVIN_HW_LOCK_CAPTURING;
        marvin_hw_lock_update(s->lock, ls, s->dev.guid_hi, s->dev.guid_lo);
    }
    marvin_session_push_event(s, MARVIN_EVT_STATE, (int32_t)visible_state(s), NULL);
}

static void set_error(marvin_session_t *s, marvin_status_t err, const char *msg)
{
    s->last_error = err;
    strncpy(s->error_text, msg ? msg : marvin_error_text(err), sizeof(s->error_text) - 1);
    s->error_text[sizeof(s->error_text) - 1] = 0;
    set_state(s, MARVIN_STATE_ERROR);
    marvin_session_push_event(s, MARVIN_EVT_ERROR, (int32_t)err, s->error_text);
}

static int capture_active(const marvin_session_t *s);
static void capture_end(marvin_session_t *s, marvin_stop_reason_t why, const char *detail, uint16_t deck_node);
static uint64_t test_seam(const char *name);

/* An input switch or close is waiting for the worker: what it is bringing up or running is no
 * longer wanted, and its READY or error must not replace the PREPARING marvin_session_set_input()
 * already shows. Caller holds the lock. */
static int superseded(const marvin_session_t *s)
{
    return s->worker_stop ||
           (s->cmd.pending && (s->cmd.kind == MARVIN_CMD_SET_INPUT || s->cmd.kind == MARVIN_CMD_CLOSE));
}

/* The worker cannot go on: a capture still running (or waiting to start) is ended first, so the
 * session never sits in ERROR with a file open or a capture that nothing will finish. Caller
 * holds the lock. */
static void fail_locked(marvin_session_t *s, marvin_status_t err, const char *msg)
{
    if (capture_active(s)) {
        capture_end(s, MARVIN_STOP_ERROR, NULL, 0);
        if (s->state == MARVIN_STATE_ERROR)
            return; /* ending it failed on its own and said why */
    }
    set_error(s, err, msg);
}

/* fail_locked() from the worker without the lock; nothing if an input switch or close
 * supersedes the input that failed. */
static void worker_error(marvin_session_t *s, marvin_status_t err, const char *msg)
{
    marvin_session_lock(s);
    if (!superseded(s))
        fail_locked(s, err, msg);
    marvin_session_unlock(s);
}

/* The worker's input is up: READY, unless an input switch or close supersedes it. */
static void worker_ready(marvin_session_t *s)
{
    marvin_session_lock(s);
    if (!superseded(s))
        set_state(s, MARVIN_STATE_READY);
    marvin_session_unlock(s);
}

/* Bring-up progress from the core (marvin_hw_device_t.progress). */
static void session_progress(void *user, const char *step, int percent)
{
    marvin_session_t *s = user;
    marvin_session_lock(s);
    strncpy(s->step_text, step, sizeof(s->step_text) - 1);
    s->step_text[sizeof(s->step_text) - 1] = 0;
    s->progress_pct = percent;
    marvin_session_unlock(s);
}

/* ========================================================================
 * firmware directory
 * ==================================================================== */

static char g_firmware_dir[MARVIN_PATH_MAX];
static pthread_mutex_t g_fw_mtx = PTHREAD_MUTEX_INITIALIZER;

marvin_status_t marvin_session_set_app_dirs(const char *config_dir, const char *runtime_dir,
                                            const char *temp_dir)
{
    /* Each module keeps its own directory (settings, lock files, sinks). All or nothing:
     * 511 bytes fit every one of the three. */
    const char *dirs[3] = { config_dir, runtime_dir, temp_dir };
    for (int i = 0; i < 3; i++)
        if (dirs[i] && strlen(dirs[i]) > 511)
            return MARVIN_ERR_ARG;
    marvin_settings_set_dir(config_dir);
    marvin_hw_lock_set_dir(runtime_dir);
    marvin_sink_set_temp_dir(temp_dir);
    return MARVIN_OK;
}

marvin_status_t marvin_session_set_firmware_dir(const char *utf8_dir)
{
    pthread_mutex_lock(&g_fw_mtx);
    if (!utf8_dir) {
        g_firmware_dir[0] = 0;
    } else {
        strncpy(g_firmware_dir, utf8_dir, sizeof(g_firmware_dir) - 1);
        g_firmware_dir[sizeof(g_firmware_dir) - 1] = 0;
    }
    pthread_mutex_unlock(&g_fw_mtx);
    return MARVIN_OK;
}

/* ========================================================================
 * replay (virtual device) source -- process-global, see marvin_api.h's
 * marvin_set_replay_file(). Replaces the old settings key "replay.file";
 * MARVIN_REPLAY (used by ctest) is still read directly by every caller and
 * takes precedence, exactly as before.
 * ==================================================================== */

static char g_replay_file[MARVIN_PATH_MAX];
static pthread_mutex_t g_replay_mtx = PTHREAD_MUTEX_INITIALIZER;

void marvin_session_set_replay_file(const char *path)
{
    pthread_mutex_lock(&g_replay_mtx);
    if (!path) {
        g_replay_file[0] = 0;
    } else {
        strncpy(g_replay_file, path, sizeof(g_replay_file) - 1);
        g_replay_file[sizeof(g_replay_file) - 1] = 0;
    }
    pthread_mutex_unlock(&g_replay_mtx);
}

int marvin_session_get_replay_file(char *out, size_t out_size)
{
    pthread_mutex_lock(&g_replay_mtx);
    int have = g_replay_file[0] != 0;
    if (have) {
        marvin_str_copy(out, out_size, g_replay_file);
    }
    pthread_mutex_unlock(&g_replay_mtx);
    return have ? 0 : -1;
}

/* Directory of the module that contains this code: the marvin-core
 * DLL / .so / .dylib, or the executable when the core is linked in
 * statically (tests). */
static int lib_dir(char *out, size_t cap)
{
#if defined(_WIN32)
    HMODULE mod = NULL;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)(void *)&lib_dir, &mod))
        return -1;
    return marvin_module_dir(mod, out, cap);
#else
    Dl_info info;
    if (!dladdr((void *)&lib_dir, &info) || !info.dli_fname)
        return -1;
    char path[4096];
    if (!realpath(info.dli_fname, path))
        return -1;
    char *slash = strrchr(path, '/');
    if (!slash || (size_t)(slash - path) + 1 > cap)
        return -1;
    memcpy(out, path, (size_t)(slash - path));
    out[slash - path] = 0;
    return 0;
#endif
}

#if defined(_WIN32)
#define DIR_SEP "\\"
#else
#define DIR_SEP "/"
#endif

const struct marvin_swdec *marvin_session_swdec(char *why, size_t why_cap)
{
    char dir[MARVIN_PATH_MAX];
    return marvin_swdec_load(lib_dir(dir, sizeof(dir)) == 0 ? dir : NULL, why, why_cap);
}

/* Where our FPGA images are looked for, in order: the marvin_set_firmware_dir() dir, the settings key
 * Paths/firmware_dir, firmware/ next to the core library, firmware/ next to the executable (each
 * image by its manifest file name, e.g. dv.rbf; marvin_hw_mode_find_file), then in a development build
 * the source tree at the manifest path (MARVIN_SOURCE_DIR). Returns the number of directories. */
#define MARVIN_IMAGE_DIRS 4
static unsigned image_dirs(char dirs[MARVIN_IMAGE_DIRS][MARVIN_PATH_MAX])
{
    unsigned ndirs = 0;
    pthread_mutex_lock(&g_fw_mtx);
    if (g_firmware_dir[0])
        snprintf(dirs[ndirs++], MARVIN_PATH_MAX, "%s", g_firmware_dir);
    pthread_mutex_unlock(&g_fw_mtx);
    {
        char settings_path[MARVIN_PATH_MAX];
        marvin_settings_t st;
        marvin_settings_init(&st);
        if (marvin_settings_default_path(settings_path, sizeof(settings_path)) == 0 &&
            marvin_settings_load(&st, settings_path) == 0) {
            const char *o = marvin_settings_get_string(&st, "Paths", "firmware_dir", "");
            if (o[0])
                snprintf(dirs[ndirs++], MARVIN_PATH_MAX, "%s", o);
        }
        marvin_settings_free(&st);
    }
    char base[MARVIN_PATH_MAX];
    if (lib_dir(base, sizeof(base)) == 0) {
        int fn = snprintf(dirs[ndirs], MARVIN_PATH_MAX, "%s" DIR_SEP "firmware", base);
        if (fn > 0 && fn < MARVIN_PATH_MAX)
            ndirs++;
    }
    if (marvin_exe_dir(base, sizeof(base)) == 0) {
        char d[MARVIN_PATH_MAX];
        int dn = snprintf(d, sizeof(d), "%s" DIR_SEP "firmware", base);
        int dup = dn <= 0 || dn >= (int)sizeof(d);
        for (unsigned i = 0; i < ndirs; i++)
            dup |= strcmp(dirs[i], d) == 0;
        if (!dup)
            snprintf(dirs[ndirs++], MARVIN_PATH_MAX, "%s", d);
    }
    return ndirs;
}

static const char *image_source_dir(void)
{
#ifdef MARVIN_SOURCE_DIR
    return MARVIN_SOURCE_DIR;
#else
    return NULL;
#endif
}

/* The USB stream queue of a mode (marvin_hw_mode_usbq: the core's table), with the settings'
 * overrides [USB] <mode>_transfer_bytes and <mode>_queued_ms (0 / absent: the table's): the DV link,
 * the analog source (marvin_asrc) and the analog playout (marvin_aplayout). */
void marvin_session_usbq(marvin_hw_mode_t mode, marvin_hw_usbq_t *q)
{
    unsigned bytes = 0, ms = 0;
    char settings_path[MARVIN_PATH_MAX];
    marvin_settings_t st;
    marvin_settings_init(&st);
    if (marvin_settings_default_path(settings_path, sizeof(settings_path)) == 0 &&
        marvin_settings_load(&st, settings_path) == 0) {
        char key[48];
        snprintf(key, sizeof(key), "%s_transfer_bytes", marvin_hw_mode_name(mode));
        int v = marvin_settings_get_int(&st, "USB", key, 0);
        bytes = v > 0 ? (unsigned)v : 0;
        snprintf(key, sizeof(key), "%s_queued_ms", marvin_hw_mode_name(mode));
        v = marvin_settings_get_int(&st, "USB", key, 0);
        ms = v > 0 ? (unsigned)v : 0;
    }
    marvin_settings_free(&st);
    marvin_hw_mode_usbq(mode, marvin_hw_platform_build(), bytes, ms, q);
    marvin_logf(MARVIN_LOG_INFO, "session: USB queue for %s: %u x %u B per endpoint, ~%u ms at %u kB/s (asked %u ms%s%s%s)\n",
                marvin_hw_mode_name(mode), q->transfers, q->transfer_bytes, q->queued_ms, q->rate_kBps, q->target_ms,
                bytes || ms ? ", settings override" : "", q->capped ? "; capped: " : "", q->capped ? q->capped : "");
}

void marvin_session_bringup_init(marvin_hw_bringup_t *bu, marvin_hw_device_t *dev, marvin_hw_lock_t *lock)
{
    marvin_hw_bringup_init(bu, dev, lock);
    char settings_path[MARVIN_PATH_MAX];
    marvin_settings_t st;
    marvin_settings_init(&st);
    if (marvin_settings_default_path(settings_path, sizeof(settings_path)) == 0 &&
        marvin_settings_load(&st, settings_path) == 0)
        bu->deluxe_i2c_khz = marvin_settings_deluxe_i2c_khz(&st);
    marvin_settings_free(&st);
}

/* The session's unit: our firmware on it (once per session; a unit our firmware already runs on
 * answers at once). Worker thread, without the lock. */
static marvin_hw_status_t session_bringup_open(marvin_session_t *s)
{
    if (s->bu_open)
        return MARVIN_HW_OK;
    marvin_session_bringup_init(&s->bu, &s->dev, s->lock);
    marvin_hw_status_t st = marvin_hw_bringup_open(&s->bu);
    if (st == MARVIN_HW_OK) {
        s->bu_open = 1;
        marvin_hw_lock_update(s->lock, MARVIN_HW_LOCK_PREPARING, s->dev.guid_hi, s->dev.guid_lo);
    }
    return st;
}

/* The mode's image, unless it runs already: marvin_hw_bringup_ensure reads the running image's identity
 * (registers 00-03) and loads the mode's image when another one runs. Worker thread. */
static marvin_hw_status_t session_load_mode(marvin_session_t *s, marvin_hw_mode_t mode)
{
    marvin_hw_status_t st = session_bringup_open(s);
    if (st != MARVIN_HW_OK)
        return st;
    return marvin_session_load_image(&s->bu, mode);
}

marvin_hw_status_t marvin_session_load_image(marvin_hw_bringup_t *bu, marvin_hw_mode_t mode)
{
    char dirs[MARVIN_IMAGE_DIRS][MARVIN_PATH_MAX];
    const char *dp[MARVIN_IMAGE_DIRS];
    unsigned n = image_dirs(dirs);
    for (unsigned i = 0; i < n; i++)
        dp[i] = dirs[i];
    return marvin_hw_bringup_ensure(bu, mode, dp, n, image_source_dir());
}

/* Error for a failed bring-up (our firmware, the mode's image: marvin_hw_bringup.h; its message in
 * s->bu.msg). Worker thread, without the lock (worker_error()). */
static void set_init_error(marvin_session_t *s, marvin_hw_status_t pst)
{
    char msg[MARVIN_TEXT_MAX];
    if (pst == MARVIN_HW_ERR_CANCELLED) {
        /* left for a newer input switch or the close, which the worker handles next: no error */
        marvin_logf(MARVIN_LOG_INFO, "session: bring-up cancelled\n");
        return;
    }
    /* the unit did not come up: the next session on it waits a little first (back-off); an
     * unplugged unit or one in use elsewhere fails before this and is not held back */
    marvin_handover_failed(s->device_id, marvin_session_now());
    if (pst == MARVIN_HW_ERR_FD_REENUMERATE)
        snprintf(msg, sizeof(msg), "%s: %s", s->dev.model ? s->dev.model->name : "This model",
                 marvin_hw_strerror(pst));
    else if (s->bu.msg[0])
        snprintf(msg, sizeof(msg), "Device initialisation failed: %.200s", s->bu.msg);
    else
        snprintf(msg, sizeof(msg), "Device initialisation failed: %s", marvin_hw_strerror(pst));
    /* FD_REENUMERATE: not a USB fault; the model cannot be driven from "fd:N" (yet) */
    worker_error(s, pst == MARVIN_HW_ERR_BITSTREAM_READ || pst == MARVIN_HW_ERR_NO_FX2_FIRMWARE ? MARVIN_ERR_FIRMWARE
                 : pst == MARVIN_HW_ERR_FD_REENUMERATE ? MARVIN_ERR_ARG : MARVIN_ERR_USB, msg);
}

/* ========================================================================
 * device id resolution (also used by marvin_api.c's marvin_enumerate)
 * ==================================================================== */

/* "a path to an existing file" (marvin_api.h's marvin_open()) -- fopen, like
 * every other existing-file check in this codebase (replay_run(),
 * marvin_settings.c), rather than stat()/S_ISREG, whose portable form differs
 * enough between MinGW and POSIX to not be worth it here. */
static int path_is_existing_file(const char *path)
{
    FILE *f = marvin_fs_fopen(path, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

/* A free unit's 16 hex char serial (marvin_device_info_t.serial) for the lookup a marvin_open() by
 * serial needs: marvin_devsel_probe_serial, the listing's cache and its PASSIVE read (no
 * SET_CONFIGURATION to a configured unit, no PA3 change: a unit another process left running
 * keeps running), the unit held (lock as a hand-over, open, claim) only for that read. Returns 0
 * and fills serial[17] on success, 1 if the unit is busy (its lock or its USB interface held by
 * someone else: worth asking again), -1 if the GUID could not be read. */
static int probe_serial_once(const marvin_hw_enum_entry_t *e, char *serial)
{
    int r = marvin_devsel_probe_serial(e, serial);
    if (r == 1)
        marvin_logf(MARVIN_LOG_DEBUG, "marvin_open: %s is open elsewhere\n", e->id);
    else if (r < 0)
        marvin_logf(MARVIN_LOG_DEBUG, "marvin_open: could not read the serial of %s\n", e->id);
    return r;
}

/* The serial a unit's lock record states (its holder published the GUID), without touching
 * USB: 1 and serial[17] filled, 0 when the unit is free; -1 when held without a GUID (being
 * probed, or a session not that far yet: ask again). */
static int serial_from_lock(const char *id, char *serial)
{
    marvin_hw_lock_info_t li;
    if (marvin_hw_lock_query(id, &li) != MARVIN_HW_OK || !li.held)
        return 0;
    if (!li.guid_known)
        return -1;
    snprintf(serial, 17, "%08X%08X", (unsigned)li.guid_hi, (unsigned)li.guid_lo);
    return 1;
}

/* Finds the unit with serial or user label want (marvin_devsel_unit_matches()). Other processes
 * may be looking up their units at the same moment (several MarvinCaptureCLI -d <serial> started together) and hold a unit for a
 * moment each: so this waits a start delay derived from the serial first, takes the serials
 * units' holders published before opening anything, opens each free unit only once, and asks
 * a busy unit again until MARVIN_DEVWAIT_LOOKUP_S (marvin_devwait.h). 0 and out filled when found;
 * -1 not found (no unit was busy); -2 not found but some unit stayed busy throughout (it may
 * be the one). */
static int resolve_serial(const char *want, char *out, size_t out_size)
{
    unsigned delay = marvin_devwait_start_delay_ms(want);
    if (delay) {
        marvin_logf(MARVIN_LOG_DEBUG, "marvin_open: looking for serial or label %s in %u ms (start slot %u of %d, "
                    "so lookups of other units started at the same moment do not meet)\n", want,
                    delay, marvin_devwait_slot(want), MARVIN_DEVWAIT_SLOTS);
        sleep_ms((int)delay);
    }

    enum { MAXU = 16 };
    struct { char id[MARVIN_HW_ENUM_ID_MAX]; char serial[17]; int logged_busy, failed; } seen[MAXU];
    int nseen = 0;
    char busy_ids[256];
    double t0 = marvin_session_now();
    for (;;) {
        marvin_hw_enum_entry_t entries[MAXU];
        int n = marvin_hw_enumerate(entries, MAXU);
        if (n > MAXU) n = MAXU;
        int busy = 0;
        busy_ids[0] = 0;
        for (int i = 0; i < n; i++) {
            const marvin_hw_enum_entry_t *e = &entries[i];
            if (e->state == MARVIN_HW_ENUM_UNSUPPORTED || e->state == MARVIN_HW_ENUM_NO_DRIVER ||
                e->state == MARVIN_HW_ENUM_NO_PERMISSION)
                continue;
            int k = 0;
            while (k < nseen && strcmp(seen[k].id, e->id) != 0)
                k++;
            if (k == nseen && nseen < MAXU) {
                memset(&seen[k], 0, sizeof(seen[k]));
                marvin_str_copy(seen[k].id, sizeof(seen[k].id), e->id);
                nseen++;
            }
            char serial[17] = "";
            int st;   /* 1 known, 0 not, -1 busy */
            if (k < nseen && seen[k].serial[0]) {
                memcpy(serial, seen[k].serial, sizeof(serial));
                st = 1;
            } else {
                st = serial_from_lock(e->id, serial);
                if (st == 0) {
                    if (k < nseen && seen[k].failed) {
                        st = 0;    /* did not answer: not opened again in this lookup */
                    } else if (e->state == MARVIN_HW_ENUM_READY) {
                        int r = probe_serial_once(e, serial);
                        st = r == 0 ? 1 : r == 1 ? -1 : 0;
                        if (r < 0 && k < nseen)
                            seen[k].failed = 1;
                    } else {
                        st = -1;   /* IN_USE without a lock record: opened by someone right now */
                    }
                }
                if (st == 1 && k < nseen)
                    memcpy(seen[k].serial, serial, sizeof(serial));
            }
            /* a unit without a serial may still be labelled by its id */
            if (st >= 0 && marvin_devsel_unit_matches(st == 1 ? serial : "", e->id, want)) {
                marvin_logf(MARVIN_LOG_DEBUG, "marvin_open: serial or label %s is %s\n", want, e->id);
                marvin_str_copy(out, out_size, e->id);
                return 0;
            }
            if (st < 0) {
                busy = 1;
                size_t bl = strlen(busy_ids);
                snprintf(busy_ids + bl, sizeof(busy_ids) - bl, "%s%s", bl ? ", " : "", e->id);
                if (k < nseen && !seen[k].logged_busy) {
                    seen[k].logged_busy = 1;
                    marvin_logf(MARVIN_LOG_DEBUG, "marvin_open: %s is busy (held by another process or "
                                "thread); asking it again\n", e->id);
                }
            }
        }
        double elapsed = marvin_session_now() - t0;
        if (!marvin_devwait_again(elapsed, MARVIN_DEVWAIT_LOOKUP_S, busy)) {
            if (busy) {
                marvin_logf(MARVIN_LOG_WARN, "marvin_open: no free unit has serial or label %s; %s stayed in use "
                            "for %.1f s, so its serial could not be read\n", want, busy_ids, elapsed);
                return -2;
            }
            /* the labels too: with none, this process may be reading another settings file than the app
             * (another user, or a packaged Windows app's own copy of AppData): name the file really opened */
            int labels = 0;
            char label[256], path[MARVIN_PATH_MAX] = "", opened[MARVIN_PATH_MAX] = "";
            for (int i = 0; i < nseen; i++)
                labels += marvin_devsel_label(seen[i].serial, seen[i].id, label, sizeof(label));
            marvin_settings_default_path(path, sizeof(path));
            marvin_settings_opened_path(path, opened, sizeof(opened));
            marvin_logf(MARVIN_LOG_DEBUG, "marvin_open: no unit has serial or label %s (%d of %d units have a "
                        "label in %s)\n", want, labels, nseen, opened);
            return -1;
        }
        sleep_ms(MARVIN_DEVWAIT_STEP_MS);
    }
}

/* out = "replay:" + path, cut to fit (the id of a replay file, see marvin_api.h) */
static void replay_id(char *out, size_t out_size, const char *path)
{
    static const char prefix[] = "replay:";
    if (out_size <= sizeof(prefix)) {
        marvin_str_copy(out, out_size, prefix);
        return;
    }
    memcpy(out, prefix, sizeof(prefix) - 1);
    marvin_str_copy(out + sizeof(prefix) - 1, out_size - (sizeof(prefix) - 1), path);
}

static int resolve_device_id(const char *want, char *out, size_t out_size)
{
    if (marvin_hw_parse_fd_id(want, NULL) > 0) {
        /* "fd:N": a descriptor the caller opened (marvin_session_open() checked it); never a
         * file name, an enumerated id or a serial */
        snprintf(out, out_size, "%s", want);
        return 0;
    }
    if (want && strncmp(want, "replay:", 7) == 0) {
        /* marvin_enumerate() lists the replay device as "replay:<file name>"
         * because marvin_device_info_t.id is short; map that back to the full
         * path it was configured with (MARVIN_REPLAY, else the process-global
         * marvin_set_replay_file() source). A full path is used as is. */
        const char *name = want + 7;
        char cfg[MARVIN_PATH_MAX] = { 0 };
        const char *full = getenv("MARVIN_REPLAY");
        if ((!full || !full[0]) && marvin_session_get_replay_file(cfg, sizeof(cfg)) == 0)
            full = cfg;
        if (full && full[0]) {
            const char *base = full;
            for (const char *p = full; *p; p++)
                if (*p == '/' || *p == '\\')
                    base = p + 1;
            if (strcmp(base, name) == 0) {
                replay_id(out, out_size, full);
                return 0;
            }
        }
        marvin_str_copy(out, out_size, want);
        return 0;
    }
    if (want && want[0] && strcmp(want, "first") != 0) {
        /* A path to an existing file: adopt it as the replay source (same
         * as calling marvin_set_replay_file() first), per marvin_api.h's
         * marvin_open(). Checked before id/serial matching since a file path
         * would never collide with either ("usb:..." ids and 16-hex-char
         * serials are never valid file names in this form). */
        if (path_is_existing_file(want)) {
            marvin_session_set_replay_file(want);
            replay_id(out, out_size, want);
            return 0;
        }

        /* Anything but a serial or a label is used as given (an enumerated id; or an id of a unit that
         * just unplugged, which then fails with a clear error at the hardware open). So a GUI
         * opening by id enumerates nothing here: marvin_open() on its UI thread stays quick. */
        if (!marvin_devsel_is_explicit_id(want)) {
            marvin_hw_enum_entry_t entries[16];
            int n = marvin_hw_enumerate(entries, 16);
            if (n > 16) n = 16;
            for (int i = 0; i < n; i++) {
                if (strcmp(entries[i].id, want) == 0) {
                    marvin_str_copy(out, out_size, want);
                    return 0;
                }
            }
            int r = resolve_serial(want, out, out_size);
            if (r == 0 || r == -2)
                return r;   /* -2: marvin_session_open() says "in use" */
        }
        /* Neither: hand it through unresolved (e.g. an id for a device that
         * just unplugged) so the later hardware open fails with a clear,
         * specific error instead of this function guessing. */
        marvin_str_copy(out, out_size, want);
        return 0;
    }
    const char *env_replay = getenv("MARVIN_REPLAY");
    if (env_replay && env_replay[0]) {
        replay_id(out, out_size, env_replay);
        return 0;
    }
    char global_replay[MARVIN_PATH_MAX];
    if (marvin_session_get_replay_file(global_replay, sizeof(global_replay)) == 0) {
        replay_id(out, out_size, global_replay);
        return 0;
    }
    marvin_hw_enum_entry_t entries[16];
    int n = marvin_hw_enumerate(entries, 16);
    if (n > 16) n = 16;
    for (int i = 0; i < n; i++) {
        if (entries[i].state == MARVIN_HW_ENUM_READY) {
            strncpy(out, entries[i].id, out_size - 1);
            out[out_size - 1] = 0;
            return 0;
        }
    }
    return -1;
}

/* ========================================================================
 * scene-split hold-back FIFO (marvin_holdback.h) and split lookahead (marvin_split.h)
 * ==================================================================== */

static double unit_seconds(const marvin_session_t *s);
static int unit_is_frame(const uint8_t *data, size_t len);
static void uncount_frame(marvin_session_t *s);
static void count_lost_frames(marvin_session_t *s, uint64_t n);
static void log_drop(marvin_session_t *s, marvin_drop_cause_t cause, uint64_t n, const char *where,
                     const char *detail);
static int capture_active(const marvin_session_t *s);
#define DROP_LOG_MAX 200        /* lines about dropped frames per capture; the summary counts all */

static void writer_commit(void *user, const uint8_t *data, size_t len)
{
    marvin_session_t *s = user;
    if (!s->writer)
        return;
    if (!marvin_writer_push(s->writer, MARVIN_UNIT_RAW, s->unit_index++, data, len) &&
        unit_is_frame(data, len)) {
        /* counted on arrival, but it never reached the file: a dropped frame instead. Units
         * that are no frame (PAT / PMT / SDT, a DV unit no sink takes) were never counted. */
        uncount_frame(s);
        s->write_dropped++;
        s->clip_write_dropped++;
    }
}

static void open_sink_for_scene(marvin_session_t *s);
static void deck_send(marvin_session_t *s, uint16_t node, marvin_deck_cmd_t cmd);
static void capture_report_end(marvin_session_t *s, marvin_stop_reason_t why, const char *detail);
static void status_fill_locked(marvin_session_t *s, marvin_status_snapshot_t *out);

/* Notes the FFV1 rate of the running capture (average of the last 10 minutes)
 * to be saved into the core settings as core.ffv1_bytes_per_hour, when it has
 * run long enough (30 s) to mean something. Caller holds the lock; the file is
 * written by rate_flush(), off the lock (a slow settings drive must not stall
 * the status calls and the USB callbacks). */
static void rate_persist(marvin_session_t *s)
{
    double bps = marvin_rate_bytes_per_s(&s->rate_win, 30.0);
    if (bps <= 0) return;
    /* kept as the "fast" level's rate, so a later capture at another level scales it */
    s->rate_save_bph = bps * 3600.0 / marvin_est_ffv1_factor(MARVIN_FFV1_SMALLEST);
}

/* Writes what rate_persist() noted. Caller does NOT hold the lock. */
static void rate_flush(marvin_session_t *s)
{
    marvin_session_lock(s);
    double bph = s->rate_save_bph;
    s->rate_save_bph = 0;
    marvin_session_unlock(s);
    if (bph <= 0)
        return;
    char path[MARVIN_PATH_MAX];
    if (marvin_settings_default_path(path, sizeof(path)) != 0 || marvin_est_store_ffv1(path, bph) != 0) {
        marvin_logf(MARVIN_LOG_WARN, "session: could not save the learned FFV1 rate to the settings\n");
        return;
    }
    marvin_session_lock(s);
    s->ffv1_learned_bph = bph;
    s->ffv1_learned_loaded = 1;
    marvin_session_unlock(s);
}

/* The learned FFV1 rate, read from the settings once per session. */
static double learned_ffv1_bph(marvin_session_t *s)
{
    if (!s->ffv1_learned_loaded) {
        s->ffv1_learned_loaded = 1;
        char path[MARVIN_PATH_MAX];
        if (marvin_settings_default_path(path, sizeof(path)) == 0)
            s->ffv1_learned_bph = marvin_est_load_ffv1(path);
    }
    return s->ffv1_learned_bph;
}

/* Folds what the closed files had beyond their hand-over counts into the
 * capture's totals; from every tick, so a multi-file capture's totals (bytes, the rate window,
 * HDV MOV / MKV frame counts) follow its files as they close. Not the failures: those
 * capture_guard() asks the closer for, and closer_collect() takes at the end. Caller holds the
 * lock. */
static void closer_collect_counts(marvin_session_t *s)
{
    int64_t bytes, units;
    marvin_closer_frames_t fr;
    marvin_closer_take(s->closer, &bytes, &units, &fr);
    s->bytes_closed = (uint64_t)((int64_t)s->bytes_closed + bytes);
    s->units_total = (uint64_t)((int64_t)s->units_total + units);
    s->sinkf_error = (uint64_t)((int64_t)s->sinkf_error + fr.error);
    s->sinkf_error_v = (uint64_t)((int64_t)s->sinkf_error_v + fr.error_video);
    s->sinkf_error_a = (uint64_t)((int64_t)s->sinkf_error_a + fr.error_audio);
    s->sinkf_repeated = (uint64_t)((int64_t)s->sinkf_repeated + fr.repeated);
    s->files_closed += (uint64_t)marvin_closer_take_files(s->closer);
}

/* closer_collect_counts(), and the files whose close failed. Caller holds the lock. */
static void closer_collect(marvin_session_t *s)
{
    closer_collect_counts(s);
    marvin_status_t fst = MARVIN_OK;
    char fpath[MARVIN_PATH_MAX];
    fpath[0] = 0;
    unsigned nfail = marvin_closer_take_failure(s->closer, &fst, fpath, sizeof(fpath));
    if (nfail) {
        if (s->close_failed == 0) {
            s->close_fail_status = fst;
            snprintf(s->close_fail_path, sizeof(s->close_fail_path), "%s", fpath);
        }
        s->close_failed += nfail;
    }
}

/* Serves the FireWire bus for up to ms, for the worker while it waits for something: the camera waits ~100 ms for our
 * write responses, and the device switches its FireWire side off after 2 s without us. -1: no link, or not
 * the worker (nothing was done, no time has passed). The lock may be held. */
static int serve_link(marvin_session_t *s, unsigned ms)
{
    if (!s->dvlink || !s->worker_started || !pthread_equal(pthread_self(), s->worker_thread) ||
        !marvin_dvlink_is_up(s->dvlink) || marvin_dvlink_failure(s->dvlink))
        return -1;
    return marvin_dvlink_service(s->dvlink, ms) < 0 ? -1 : 0;
}

typedef struct {
    void (*fn)(void *arg);
    void *arg;
    int done;   /* __atomic */
} off_thread_t;

static void *off_thread_main(void *p)
{
    off_thread_t *o = p;
    o->fn(o->arg);
    __atomic_store_n(&o->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* Runs fn, which may wait for a drive (one that spins up takes 10 s), on a thread of its own and returns when it is
 * done; the link is served meanwhile. The caller may hold the lock: fn has the session to itself then, and must
 * not take the lock. */
static void off_thread(marvin_session_t *s, void (*fn)(void *arg), void *arg)
{
    off_thread_t o = { fn, arg, 0 };
    pthread_t th;
    if (marvin_thread_create_normal(&th, off_thread_main, &o) != 0) {
        fn(arg);
        return;
    }
    while (!__atomic_load_n(&o.done, __ATOMIC_ACQUIRE) && serve_link(s, 2) == 0)
        ;
    pthread_join(th, NULL);
}

static void closer_wait_fn(void *arg)
{
    marvin_closer_wait(arg);
}

/* Every file handed over is closed and counted. Caller holds the lock (the
 * closer never takes it). */
static void closer_drain(marvin_session_t *s)
{
    if (marvin_closer_busy(s->closer))
        off_thread(s, closer_wait_fn, s->closer);
    closer_collect(s);
}

/* Waits for the closer with the lock released, in MARVIN_STATE_STOPPING
 * ("Finalizing..."): a long writer queue can take a while, and status calls (the
 * GUI) must not wait that long. Only where nothing is half done under the
 * lock (capture_end(), from a tick, a command or a loop exit); a command
 * posted meanwhile stays pending for the next tick. The caller sets the next
 * state. */
static void closer_drain_unlocked(marvin_session_t *s)
{
    if (!marvin_closer_busy(s->closer))
        return;
    set_state(s, MARVIN_STATE_STOPPING);
    marvin_session_unlock(s);
    off_thread(s, closer_wait_fn, s->closer);
    marvin_session_lock(s);
}

/* The closer thread, after each file: it is announced once it has a unit
 * (a file shorter than one status tick was not yet), and reported closed
 * unless it was never created. */
static void file_closed(void *user, const marvin_closer_done_t *d)
{
    marvin_session_t *s = user;
    if (d->units > 0 && !d->announced)
        marvin_session_push_event(s, MARVIN_EVT_FILE_OPENED, 0, d->path);
    if (d->units > 0 || d->status != MARVIN_OK)
        marvin_session_push_event(s, MARVIN_EVT_FILE_CLOSED, (int32_t)d->status, d->path);
}

static void adopt_renumbered_file(marvin_session_t *s);

/* Hands the open file (writer and sink) to the closer, which drains and
 * finalises it on its own thread, so the capture can go on into the next
 * file at once. What it has written so far goes into the capture's totals
 * now (bytes_written in the status is per file, total_bytes_written sums the
 * closed files plus the open one); the rest when it is closed. Caller holds
 * the lock (or the worker has ended). */
static void hand_over_file(marvin_session_t *s)
{
    if (!s->sink)
        return;
    adopt_renumbered_file(s);
    marvin_sink_status_t sst;
    memset(&sst, 0, sizeof(sst));
    if (s->sink->get_status)
        s->sink->get_status(s->sink, &sst);
    else
        sst.bytes_written = s->bytes_written;
    s->bytes_closed += sst.bytes_written;
    s->units_total += sst.units_written;
    if (sst.units_written > 0)
        s->files_closed++;      /* else the closer counts it if its queue brings a unit */
    /* The file now counts in bytes_closed; until the next tick the new file would be added
     * on top of the old one's bytes_written in the total. */
    s->bytes_written = 0;
    marvin_writer_stats_t wst;
    memset(&wst, 0, sizeof(wst));
    if (s->writer)
        marvin_writer_get_stats(s->writer, &wst);
    /* A queue that overflowed ends its file where it overflowed, which is the normal DISK_SLOW
     * end. A cut (scene, size, format) that hands the file over before capture_guard() saw the
     * overflow would go on in a new file with the refused units missing between the two: the
     * capture ends instead. A pipe cannot cut; its overflow is PIPE_SLOW. */
    if (wst.overflowed && !wst.failed && !marvin_path_is_stdout(s->capture_opts.path))
        s->disk_slow_pending = 1;
    uint64_t reserve = wst.backlog_bytes;
    /* a file that counts its own frames (HDV MOV / MKV): what it has counted so far is the
     * session's from now on; the closer adds what the close still brings */
    s->sinkf_error += sst.frames_error;
    s->sinkf_error_v += sst.frames_error_video;
    s->sinkf_error_a += sst.frames_error_audio;
    s->sinkf_repeated += sst.frames_repeated;
    marvin_closer_frames_t fr = { (int64_t)sst.frames_out, (int64_t)sst.frames_error,
                               (int64_t)sst.frames_error_video, (int64_t)sst.frames_error_audio,
                               (int64_t)sst.frames_repeated };
    marvin_closer_submit(s->closer, s->writer, s->sink, s->current_file, s->file_announced,
                         sst.bytes_written, sst.units_written, reserve, &fr);
    s->writer = NULL;
    s->sink = NULL;
}

/* Feeds the 10-minute rate window (measured bytes/s) and, once a minute, saves
 * an FFV1 capture's rate as the next estimate. Caller holds the lock, capture
 * running. */
static void rate_sample(marvin_session_t *s)
{
    if (s->state != MARVIN_STATE_CAPTURING || s->capture_start_s <= 0)
        return;
    double now = marvin_session_now();
    /* slow motion: bytes per second of tape, like the time shown */
    /* (with a retry too: nothing new is written while it winds back and re-reads, and that clock stands still then) */
    marvin_rate_add(&s->rate_win, s->capture_opts.slow_play || s->retry ? now - s->capture_start_s : now,
                    s->bytes_closed + s->bytes_written);
    if (s->stream_kind == MARVIN_KIND_ANALOG && s->active_format == MARVIN_FMT_ANALOG_FFV1_MKV &&
        now - s->rate_saved_s > 60.0) {
        s->rate_saved_s = now;
        rate_persist(s);
    }
}

/* The content split commits: close the current file, open the next. Called
 * by the split lookahead (marvin_split.h) once the new segment is long and big
 * enough to deserve its own file. */
static void split_do(void *user)
{
    marvin_session_t *s = user;
    hand_over_file(s);
    s->scene_index++;
    s->open_fail_defer = 1;
    open_sink_for_scene(s);
    s->open_fail_defer = 0;
    /* no new file (the capture ends, open_failed()): no new scene */
    if (s->sink)
        marvin_session_push_event(s, MARVIN_EVT_SCENE, (int32_t)s->scene_index, NULL);
}

static void split_ensure(marvin_session_t *s)
{
    if (!s->split.commit)
        marvin_split_init(&s->split, writer_commit, split_do, s);
}

/* HDV: the frame rate the stream's sequence header (and extension) gives,
 * 29.97 until one has been seen. Caller holds the lock. */
static void hdv_frame_rate(const marvin_session_t *s, int *num, int *den)
{
    if (s->hdv_fps_num > 0 && s->hdv_fps_den > 0) {
        *num = s->hdv_fps_num;
        *den = s->hdv_fps_den;
    } else {
        *num = 30000;
        *den = 1001;
    }
}

/* HDV: interlaced or not, from the sequence extension (by the height until
 * one has been seen). Caller holds the lock. */
static int hdv_interlaced(const marvin_session_t *s)
{
    return marvin_vidfmt_hdv_interlaced(s->hdv_seq_h ? s->hdv_seq_h : 1080,
                                        s->hdv_seqext_seen ? s->hdv_progressive : -1);
}

/* Seconds one new frame_index adds to a pending segment: a DV frame, or an
 * HDV picture (frame_index counts pictures) at the stream's own rate. */
static double unit_seconds(const marvin_session_t *s)
{
    if (s->stream_kind == MARVIN_KIND_HDV) {
        int num, den;
        hdv_frame_rate(s, &num, &den);
        return (double)den / num;
    }
    return s->is_60hz ? 1001.0 / 30000.0 : 0.04;
}

/* The kind of a DV / HDV unit by its bytes: an HDV unit is whole TS packets that start with
 * the sync byte; a DV frame (120,000 / 144,000 bytes, a header block 0x1F first) never is. */
static marvin_kind_t unit_kind(const uint8_t *data, size_t len)
{
    return len && len % HDV_TS_PACKET_SIZE == 0 && data[0] == HDV_TS_SYNC_BYTE ? MARVIN_KIND_HDV
                                                                                 : MARVIN_KIND_DV;
}

/* HDV: the PID of the unit's first TS packet if that starts a video PES (a picture, as the
 * reassembler and the TS replay cut them), else -1 (PAT/PMT and what precedes a stream's
 * first picture). */
static int hdv_picture_pid(const uint8_t *d, size_t len)
{
    if (len < HDV_TS_PACKET_SIZE || d[0] != HDV_TS_SYNC_BYTE || !(d[1] & 0x40) || !(d[3] & 0x10))
        return -1;
    size_t po = (d[3] & 0x20) ? 5u + d[4] : 4u;
    if (po + 4 > HDV_TS_PACKET_SIZE || d[po] || d[po + 1] || d[po + 2] != 1 || (d[po + 3] & 0xF0) != 0xE0)
        return -1;
    return ((d[1] & 0x1F) << 8) | d[2];
}

/* A unit that count_frame() counted when it arrived: a DV frame of 10 or 12 whole sequences (the
 * only ones a sink writes, see marvin_dvunits.h) or an HDV picture. Decided by the bytes, as the
 * file gets them: PAT / PMT units travel with the index of the picture after them. */
static int unit_is_frame(const uint8_t *data, size_t len)
{
    if (unit_kind(data, len) == MARVIN_KIND_HDV)
        return hdv_picture_pid(data, len) >= 0;
    return len == (size_t)DV_SEQ_SIZE * DV_SEQ_COUNT_NTSC || len == (size_t)DV_SEQ_SIZE * DV_SEQ_COUNT_PAL;
}

/* HDV: the picture carries a sequence header, so a file may start with it (decoders need one
 * before the first picture). */
static int hdv_unit_opens_gop(const uint8_t *d, size_t len)
{
    int pid = hdv_picture_pid(d, len);
    return pid >= 0 && hdv_unit_has_seq_header(d, len / HDV_TS_PACKET_SIZE, pid);
}

static void commit_unit(marvin_session_t *s, const uint8_t *data, size_t len);

static void commit_push(marvin_session_t *s, const uint8_t *data, size_t len, long frame_index);

/* An HDV transport stream (.m2t / .ts, or HDV on standard output) with a title: it gets the
 * title as its own DVB SDT (hdv_emit_psi()), and the SDT packets the stream may send itself are
 * left out (commit_unit_fi()), so the title is the file's only service name. Without a title the
 * stream is written as it came. HDV MOV / MKV store the title themselves. */
static int hdv_ts_titled(const marvin_session_t *s)
{
    return s->file_kind == MARVIN_KIND_HDV && marvin_fmt_is_hdv_ts(s->active_format) &&
           s->capture_opts.title[0];
}

/* HDV: the latest PAT and PMT, so what follows decodes from its first packet. A titled raw
 * transport stream (hdv_ts_titled()) then gets its title as a DVB SDT packet (hdv_sdt_packet()),
 * the TS's own place for one: ffprobe shows it as the program's service_name, MediaInfo as
 * "Service name", VLC takes the provider, so that is the title too. Behind the PAT, where MediaInfo looks for it; once per file is enough for both. */
static void hdv_emit_psi(marvin_session_t *s)
{
    /* with retry the units reach the file well after they arrived: the PAT/PMT the file has seen
     * so far, so their continuity counters go on from these */
    const hdv_psi_t *psi = s->retry && s->hdv_psi_out.pat_valid ? &s->hdv_psi_out : &s->hdv_psi;
    if (psi->pat_valid) commit_unit(s, psi->pat, HDV_TS_PACKET_SIZE);
    if (psi->pmt_valid) commit_unit(s, psi->pmt, HDV_TS_PACKET_SIZE);
    uint8_t sdt[HDV_TS_PACKET_SIZE];
    if (s->sink && hdv_ts_titled(s) &&
        hdv_sdt_packet(psi, s->capture_opts.title, s->hdv_sdt_cc, sdt)) {
        s->hdv_sdt_cc = (s->hdv_sdt_cc + 1) & 0x0F;
        commit_push(s, sdt, sizeof(sdt), -1); /* not commit_unit(), which leaves SDTs out */
    }
}

/* HDV file gate: a file opens at an arbitrary picture (a capture start, a pass, a format
 * change), but a transport stream must start on a GOP (sequence header) or decoders reject
 * the first pictures. Returns 1 if the unit may be written; when it opens, it first writes
 * the latest PAT/PMT, so the file decodes from its first packet. Live and replay alike. */
static int hdv_write_gate(marvin_session_t *s, const uint8_t *data, size_t len)
{
    if (!s->hdv_await_gop)
        return 1;
    /* the same test as the cut flag (dv_on_unit()), so a cut never lands on a picture the gate
     * then refuses */
    if (!hdv_unit_opens_gop(data, len)) {
        if (hdv_picture_pid(data, len) >= 0) {
            /* a picture counted on arrival that no file gets. At a capture's or a pass's start it
             * is from before the capture began (the file starts at the first GOP); after a
             * format change it is lost, a dropped frame. */
            uncount_frame(s);
            if (s->hdv_gate_lossy) {
                count_lost_frames(s, 1);
                log_drop(s, MARVIN_DROP_HDV_GATE, 1, NULL, NULL);
            }
        }
        return 0;
    }
    s->hdv_await_gop = 0;
    hdv_emit_psi(s);
    return 1;
}

static void commit_unit_fi(marvin_session_t *s, const uint8_t *data, size_t len, long frame_index);

/* HDV: while the open file waits for its first GOP (hdv_write_gate()) and nothing is held for
 * it, a unit that cannot open one would only be dropped at the gate once released, so it goes
 * there at once. Held, it would count in file_bytes_due() for a file it never reaches (the
 * provisional format hold, marvin_fmtwatch_hold_from(), keeps up to three GOPs), and a small file
 * size limit could end the capture before its first cut. Returns 1 if the unit was handled.
 * Caller holds the lock. */
static int hdv_gate_now(marvin_session_t *s, const uint8_t *data, size_t len)
{
    if (!s->hdv_await_gop || s->hold.count || s->file_kind != MARVIN_KIND_HDV ||
        unit_kind(data, len) != MARVIN_KIND_HDV || hdv_unit_opens_gop(data, len))
        return 0;
    commit_unit_fi(s, data, len, -1);
    return 1;
}

/* Every unit that reaches a file goes through here (so a pending content
 * split can hold it). frame_index < 0: carries no time (PAT/PMT, raw). Units of
 * another kind than the open file's (DV <-> HDV) are dropped: a stray one, or
 * one of a change that is cut elsewhere (a new file, or the end of a pipe). */
static void commit_unit_fi(marvin_session_t *s, const uint8_t *data, size_t len, long frame_index)
{
    if (!s->sink)
        return;
    if (unit_kind(data, len) != s->file_kind) {
        if (unit_is_frame(data, len))
            uncount_frame(s);   /* counted on arrival, but in no file */
        return;
    }
    if (s->file_kind == MARVIN_KIND_HDV && !hdv_write_gate(s, data, len))
        return;
    size_t n = len / HDV_TS_PACKET_SIZE;
    if (hdv_ts_titled(s) && hdv_ts_count_pid(data, n, HDV_SDT_PID)) {
        /* the stream's own SDT: the title's replaces it (hdv_emit_psi()); out of memory, the
         * unit goes as it came */
        if (s->hdv_unit_cap < len) {
            uint8_t *b = realloc(s->hdv_unit_buf, len);
            if (b) {
                s->hdv_unit_buf = b;
                s->hdv_unit_cap = len;
            }
        }
        if (s->hdv_unit_cap >= len) {
            len = hdv_ts_drop_pid(data, n, HDV_SDT_PID, s->hdv_unit_buf) * HDV_TS_PACKET_SIZE;
            data = s->hdv_unit_buf;
            if (!len)
                return;
        }
    }
    commit_push(s, data, len, frame_index);
}

/* commit_unit_fi() past its checks: to the split lookahead (marvin_split_push() writes or copies
 * it before it returns), then the file. */
static void commit_push(marvin_session_t *s, const uint8_t *data, size_t len, long frame_index)
{
    split_ensure(s);
    marvin_split_push(&s->split, data, len, frame_index, unit_seconds(s));
}

static void commit_unit(marvin_session_t *s, const uint8_t *data, size_t len)
{
    commit_unit_fi(s, data, len, -1);
}

static void hold_commit(void *user, const uint8_t *data, size_t len, long frame_index)
{
    commit_unit_fi(user, data, len, frame_index);
}

/* Holds one unit back (marvin_holdback.h); what the caller releases goes to
 * commit_unit_fi(). */
static void hold_push(marvin_session_t *s, const uint8_t *data, size_t len, long frame_index,
                      unsigned flags)
{
    if (!s->hold.commit)
        marvin_holdback_init(&s->hold, hold_commit, s);
    marvin_holdback_push(&s->hold, data, len, frame_index, flags);
}

/* The new segment of a scene cut begins here (marvin_holdback_cut()): the units
 * before it went to the current file. HDV: a new file starts with the PAT and
 * PMT, then the cut picture (which opens a GOP). */
static void scene_cut_begin(void *user, long index)
{
    marvin_session_t *s = user;
    (void)index;
    if (marvin_split_begin(&s->split) && s->file_kind == MARVIN_KIND_HDV)
        hdv_emit_psi(s);
}

/* A scene cut was confirmed at cut_frame_index. Units before it belong to
 * the old scene; the cut itself only becomes a new file once the new segment
 * is real (marvin_split.h): until then its units are held, and a second cut or
 * the end of the capture merges them back into the current file (the PAT/PMT
 * in front of the cut picture then just sit in the middle of it, as a stream's
 * periodic PAT/PMT do). */
static void scene_cut(marvin_session_t *s, long cut_frame_index)
{
    split_ensure(s);
    /* a still-pending earlier split never made it: its units stay in the old file */
    marvin_split_cancel(&s->split);
    /* nothing written to this file yet and what came before the cut is too short to be a file
     * of its own (a stale frame or two the deck sends before the tape's own): dropped, so the
     * file starts on the cut instead of keeping them in front of the next scene (marvin_split.h) */
    if (s->split.file_units == 0) {
        long frames = 0;
        size_t bytes = marvin_holdback_before(&s->hold, cut_frame_index, &frames);
        if (frames > 0 &&
            (bytes < s->split.min_bytes || frames * unit_seconds(s) < s->split.min_seconds)) {
            marvin_holdback_drop_before(&s->hold, cut_frame_index);
            marvin_logf(MARVIN_LOG_INFO, "session: dropped %ld frame(s) before the first scene cut of %s "
                                   "(too short for a file of their own)\n", frames, s->current_file);
        }
    }
    marvin_holdback_cut(&s->hold, cut_frame_index, scene_cut_begin, s);
}

static void file_format_for_stream(marvin_session_t *s);

/* The aspect the user chose for files of this kind: aspect_hdv for HDV, aspect for DV and
 * analog. Every file open (start, scene split, format change, FAT32 cut, pass) takes its own
 * kind's, whichever kind the capture started on. */
static marvin_aspect_t file_aspect(const marvin_capture_opts_t *o, marvin_kind_t kind)
{
    return kind == MARVIN_KIND_HDV ? o->aspect_hdv : o->aspect;
}

/* A format change's new file begins here (marvin_holdback_cut()): the units before it went
 * to the old one. It is a hard cut, never merged back like a scene split's: the old file
 * is finished and the next one opened with the new format (kind, format and extension,
 * geometry, aspect, audio), numbered like a scene: "name-0002" after "name" without scene
 * split. A file that got nothing yet (a pass that began on the old format's last
 * frames) is replaced under its own name. HDV: the file starts on a GOP with PAT/PMT
 * (hdv_write_gate()). Caller holds the lock. */
static int scene_split_on(const marvin_session_t *s);

static void format_cut_begin(void *user, long index)
{
    marvin_session_t *s = user;
    (void)index;
    int empty = s->split.file_units == 0;
    hand_over_file(s);
    if (!empty) {
        s->scene_index++;
        if (!scene_split_on(s))
            s->fmt_numbered = 1;
    }
    file_format_for_stream(s);
    s->hdv_gate_lossy = 1;  /* the stream ran on into this file: what the gate drops is lost */
    s->scene_det_ready = 0; /* the scene detector starts over at the new frame rate */
    s->open_fail_defer = 1;
    open_sink_for_scene(s);
    s->open_fail_defer = 0;
}

/* A change of the stream's format was confirmed (marvin_fmtwatch.h) during a capture, its
 * first unit at index start (held, with what followed it). What it does to the open file
 * is marvin_format_change_action()'s. Caller holds the lock. */
static void capture_format_change(marvin_session_t *s, const marvin_stream_fmt_t *old, long start)
{
    const marvin_stream_fmt_t *nf = &s->fmtw.cur;
    int to_stdout = marvin_path_is_stdout(s->capture_opts.path);
    marvin_fmtchg_t act = marvin_format_change_action(s->active_format, to_stdout,
                                                      file_aspect(&s->capture_opts, s->file_kind) != MARVIN_ASPECT_AUTO,
                                                      old, nf);
    if (act == MARVIN_FMTCHG_KEEP)
        return; /* the open file carries it (a scene cut waiting for this goes ahead) */
    s->scene_cut_deferred = 0; /* this is the cut */
    if (act == MARVIN_FMTCHG_STOP) {
        /* a pipe carries one kind: what came before the change still goes out, the new
         * kind never does; capture_guard() ends the capture */
        marvin_holdback_flush(&s->hold);
        if (!s->fmt_stop) {
            s->fmt_stop = 1;
            marvin_format_change_stop_text(old->kind, nf->kind, s->fmt_stop_text, sizeof(s->fmt_stop_text));
        }
        return;
    }
    /* a pending scene split is settled first, by its own rule: still too short to be a file
     * of its own, so its units stay in the current one */
    split_ensure(s);
    marvin_split_cancel(&s->split);
    marvin_holdback_cut(&s->hold, start, format_cut_begin, s);
}

/* ========================================================================
 * writer consume callback -> sink
 * ==================================================================== */

/* Test seam MARVIN_TEST_SINK_DELAY_MS (test_seams_read()): a slow drive. */
static int g_test_sink_delay_ms;

static int writer_consume(marvin_unit_kind_t kind, uint64_t index, const uint8_t *data, size_t len,
                           void *user)
{
    /* its own sink, not s->sink: a file handed to the closer still drains
     * while the next one is open */
    marvin_sink_t *sink = user;
    (void)index;
    if (!sink)
        return 0;
    if (g_test_sink_delay_ms > 0)
        sleep_ms(g_test_sink_delay_ms);
    marvin_status_t st;
    if (kind == MARVIN_UNIT_VIDEO)
        st = sink->write_video(sink, data, len);
    else if (kind == MARVIN_UNIT_AUDIO)
        st = sink->write_audio(sink, (const int16_t *)data, len / 4);
    else
        st = sink->write_unit(sink, data, len);
    return st == MARVIN_OK ? 0 : -1;
}

/* ========================================================================
 * output naming / sink open
 * ==================================================================== */

/* ---- format table (marvin_api.h's marvin_formats()/marvin_format_info()) --------- */

/* The analog default: uncompressed AVI everywhere but Android, where 75 GB per hour is more
 * than phone storage keeps up with or holds for long (marvin_session_format_warning() says so if
 * the user picks it anyway), so lossless FFV1 is the default there. marvin_capture_opts_defaults()
 * (marvin_api.c) follows the same rule. */
#if defined(__ANDROID__)
#define ANALOG_DEFAULT_IS_AVI 0
#else
#define ANALOG_DEFAULT_IS_AVI 1
#endif

/* supports_title / supports_aspect: what each sink writes. sink_raw (raw .dv, raw .m2t / .ts, and
 * DV / HDV on standard output) writes the stream as it came: no aspect flag of its own (the DV
 * frames carry the camera's, the MPEG-2 sequence headers the stream's) and no title in a raw .dv
 * (DV has no field for one that players or MediaInfo read). A raw .m2t / .ts has its title in a
 * DVB SDT packet the session puts behind the PAT/PMT at each file start (hdv_emit_psi(),
 * hdv_ts_titled()). sink_avi (OpenDML vprp), sink_ffv1, sink_rewrap (DV AVI / MOV, HDV MOV / MKV)
 * and sink_hwenc store both the title and the aspect (the sample aspect ratio); so does sink_nut
 * (analog on standard output). */
static const marvin_format_info_t g_formats[MARVIN_FMT_COUNT] = {
    [MARVIN_FMT_ANALOG_AVI] = { .format = MARVIN_FMT_ANALOG_AVI, .kind = MARVIN_KIND_ANALOG,
        .label = "Uncompressed AVI (YUY2)", .extension = "avi",
        .supports_title = 1, .supports_scene_split = 0, .supports_retry = 0, .is_default = ANALOG_DEFAULT_IS_AVI,
        .supports_aspect = 1 },
    [MARVIN_FMT_ANALOG_FFV1_MKV] = { .format = MARVIN_FMT_ANALOG_FFV1_MKV, .kind = MARVIN_KIND_ANALOG,
        .label = "FFV1 + FLAC lossless (MKV)", .extension = "mkv",
        .supports_title = 1, .supports_scene_split = 0, .supports_retry = 0, .is_default = !ANALOG_DEFAULT_IS_AVI,
        .supports_aspect = 1 },
    [MARVIN_FMT_DV_RAW] = { .format = MARVIN_FMT_DV_RAW, .kind = MARVIN_KIND_DV,
        .label = "Raw DV stream", .extension = "dv",
        .supports_title = 0, .supports_scene_split = 1, .supports_retry = 1, .is_default = 1,
        .supports_aspect = 0 },
    [MARVIN_FMT_DV_AVI] = { .format = MARVIN_FMT_DV_AVI, .kind = MARVIN_KIND_DV,
        .label = "DV in AVI (type 2)", .extension = "avi",
        .supports_title = 1, .supports_scene_split = 1, .supports_retry = 1, .is_default = 0,
        .supports_aspect = 1 },
    [MARVIN_FMT_DV_MOV] = { .format = MARVIN_FMT_DV_MOV, .kind = MARVIN_KIND_DV,
        .label = "DV in MOV (QuickTime)", .extension = "mov",
        .supports_title = 1, .supports_scene_split = 1, .supports_retry = 1, .is_default = 0,
        .supports_aspect = 1 },
    [MARVIN_FMT_HDV_TS] = { .format = MARVIN_FMT_HDV_TS, .kind = MARVIN_KIND_HDV,
        .label = "Raw transport stream", .extension = "m2t",
        .supports_title = 1, .supports_scene_split = 1, .supports_retry = 1, .is_default = 1,
        .supports_aspect = 0 },
    [MARVIN_FMT_HDV_TS_REPAIR] = { .format = MARVIN_FMT_HDV_TS_REPAIR, .kind = MARVIN_KIND_HDV,
        .label = "Repaired transport stream", .extension = "m2t",
        .supports_title = 1, .supports_scene_split = 1, .supports_retry = 1, .is_default = 0,
        .supports_aspect = 0 },
    [MARVIN_FMT_HDV_MOV] = { .format = MARVIN_FMT_HDV_MOV, .kind = MARVIN_KIND_HDV,
        .label = "HDV in MOV (QuickTime)", .extension = "mov",
        .supports_title = 1, .supports_scene_split = 1, .supports_retry = 1, .is_default = 0,
        .supports_aspect = 1, .scene_split_forced = 1 },
    [MARVIN_FMT_HDV_MKV] = { .format = MARVIN_FMT_HDV_MKV, .kind = MARVIN_KIND_HDV,
        .label = "HDV in MKV (Matroska)", .extension = "mkv",
        .supports_title = 1, .supports_scene_split = 1, .supports_retry = 1, .is_default = 0,
        .supports_aspect = 1, .scene_split_forced = 1 },
    [MARVIN_FMT_ANALOG_H264_MKV] = { .format = MARVIN_FMT_ANALOG_H264_MKV, .kind = MARVIN_KIND_ANALOG,
        .label = "H.264 in MKV (hardware encoder)", .extension = "mkv",
        .supports_title = 1, .supports_scene_split = 0, .supports_retry = 0, .is_default = 0,
        .supports_aspect = 1 },
    [MARVIN_FMT_ANALOG_HEVC_MKV] = { .format = MARVIN_FMT_ANALOG_HEVC_MKV, .kind = MARVIN_KIND_ANALOG,
        .label = "HEVC in MKV (hardware encoder)", .extension = "mkv",
        .supports_title = 1, .supports_scene_split = 0, .supports_retry = 0, .is_default = 0,
        .supports_aspect = 1 },
    [MARVIN_FMT_DV_H264_MKV] = { .format = MARVIN_FMT_DV_H264_MKV, .kind = MARVIN_KIND_DV,
        .label = "H.264 in MKV (hardware encoder)", .extension = "mkv",
        .supports_title = 1, .supports_scene_split = 1, .supports_retry = 1, .is_default = 0,
        .supports_aspect = 1 },
    [MARVIN_FMT_DV_HEVC_MKV] = { .format = MARVIN_FMT_DV_HEVC_MKV, .kind = MARVIN_KIND_DV,
        .label = "HEVC in MKV (hardware encoder)", .extension = "mkv",
        .supports_title = 1, .supports_scene_split = 1, .supports_retry = 1, .is_default = 0,
        .supports_aspect = 1 },
};

/* Scene split for the open file: the option, or always for a format that needs it
 * (scene_split_forced: HDV to MOV / MKV, whose files must not run across a jump of the camera
 * clock). Never to standard output (the option is cleared there). */
static int scene_split_on(const marvin_session_t *s)
{
    if (s->capture_opts.scene_split)
        return 1;
    if (marvin_path_is_stdout(s->capture_opts.path) || (unsigned)s->active_format >= MARVIN_FMT_COUNT)
        return 0;
    return marvin_fmt_always_splits(s->active_format) && g_formats[s->active_format].kind == s->file_kind;
}

int marvin_session_format_available(marvin_format_t f)
{
    if (!marvin_fmt_is_hwenc(f))
        return (unsigned)f < MARVIN_FMT_COUNT;
    return marvin_hwenc_available(marvin_fmt_is_hevc(f) ? MARVIN_HWENC_HEVC : MARVIN_HWENC_H264);
}

/* Formats this platform does not offer: marvin_formats() leaves them out, marvin_format_info() and
 * a capture still take them. The H.264 / HEVC formats only where their encoder opened (a
 * capture refuses them elsewhere). HDV to MOV / MKV everywhere, Android too: a phone that
 * cannot keep up with decoding every GOP (or with the repairs) ends the capture with an error
 * (sink_hdvmux.c, reencode_behind), as a computer would. */
static int format_offered(marvin_format_t f)
{
    if (marvin_fmt_is_hwenc(f))
        return marvin_session_format_available(f);
    return 1;
}

void marvin_session_format_warning(marvin_format_t f, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    if (marvin_fmt_is_hwenc(f)) {
        marvin_fmt_hwenc_warning(f, out, cap);
        return;
    }
#if defined(__ANDROID__)
    /* the rates of marvin_estimate.c: YUY2 720x576 at 25 fps + PCM is 20.9 MB/s, 75 GB/h */
    if (f == MARVIN_FMT_ANALOG_AVI)
        snprintf(out, cap, "Uncompressed video takes about 75 GB per hour (21 MB/s). Phone storage "
                 "may be too slow to keep up with that, or fill up quickly; FFV1 (lossless, about "
                 "30 GB per hour) is the safer choice.");
#else
    (void)f;
#endif
}

/* ---- the GUIs' help texts ----------------------------------------------- */

/* format_offered() without running the encoder probe (a GUI asks for these texts on its UI
 * thread): an H.264 / HEVC format only once a probe found its encoder. */
static int format_offered_known(marvin_format_t f)
{
    if (marvin_fmt_is_hwenc(f))
        return marvin_hwenc_known_available(marvin_fmt_is_hevc(f) ? MARVIN_HWENC_HEVC : MARVIN_HWENC_H264);
    return format_offered(f);
}

void marvin_session_format_title_help(marvin_input_t input, marvin_format_t format, marvin_format_t format_hdv,
                                      char *out, size_t cap)
{
    (void)format;
    (void)format_hdv;
    if (!out || cap == 0)
        return;
    if (input == MARVIN_INPUT_DV)
        snprintf(out, cap, "Base file name for DV/HDV, a number suffix (name-0001, name-0002...) is "
                 "appended. Also stored as the title in the file metadata (formats other than .dv).");
    else
        snprintf(out, cap, "Base file name, a number suffix (name-0001, name-0002...) is appended. "
                 "Also stored as the title in the file metadata.");
}

void marvin_session_format_kind_help(marvin_kind_t kind, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    /* AVI and MOV get their index, sizes and moov only when the file is closed; an unclean end
     * (kill, power loss, pulled drive, full disk) leaves one that many players cannot open. */
    if (kind == MARVIN_KIND_ANALOG)
        snprintf(out, cap, "If the computer crashes or loses power during a capture, the AVI file may not open "
                 "afterwards; an MKV stays playable up to that point.");
    else if (kind == MARVIN_KIND_DV)
        /* DV has an MKV format only where a hardware encoder is */
        snprintf(out, cap, "If the computer crashes or loses power during a capture, the AVI or MOV file may not "
                 "open afterwards; %s playable up to that point.",
                 format_offered_known(MARVIN_FMT_DV_H264_MKV) || format_offered_known(MARVIN_FMT_DV_HEVC_MKV)
                     ? "MKV and the raw .dv stay" : "the raw .dv stays");
    else if (kind == MARVIN_KIND_HDV)
        snprintf(out, cap, "If the computer crashes or loses power during a capture, the MOV file may not open "
                 "afterwards; MKV and .m2t files stay playable up to that point. A repaired transport stream has its "
                 "damaged frames re-encoded, everything else stays exactly as on the tape. It works better in editing "
                 "programs, but is not lossless and hides where the damage was.");
}

void marvin_session_format_scene_split_help(marvin_format_t f, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    if ((unsigned)f >= MARVIN_FMT_COUNT)
        return;
    const marvin_format_info_t *fi = &g_formats[f];
    if (!fi->supports_scene_split) {
        snprintf(out, cap, "Analog captures are not split into scenes.");
        return;
    }
    snprintf(out, cap, "%sCreate a new numbered file for each recording on the tape, when the timecode "
             "or recording date jumps.",
             !fi->scene_split_forced ? ""
             : f == MARVIN_FMT_HDV_MOV ? "Required for HDV in MOV. " : "Required for HDV in MKV. ");
}

void marvin_session_format_aspect_help(marvin_format_t f, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = 0;
    if ((unsigned)f >= MARVIN_FMT_COUNT)
        return;
    const marvin_format_info_t *fi = &g_formats[f];
    if (fi->supports_aspect)
        snprintf(out, cap, "Marks the file as 4:3 or 16:9, so that players show it in the right shape. "
                 "Choose 16:9 if a widescreen recording looks squeezed.");
    else
        snprintf(out, cap, "Not possible to set the aspect ratio for .%s files.", fi->extension);
}

int marvin_session_formats(marvin_kind_t kind, marvin_format_info_t *out, int max)
{
    int n = 0;
    for (int k = 0; k < MARVIN_FMT_COUNT; k++) {
        /* in the order of the enum, the repaired transport stream (appended there) behind the raw one */
        int i = k <= MARVIN_FMT_HDV_TS ? k : k == MARVIN_FMT_HDV_TS + 1 ? MARVIN_FMT_HDV_TS_REPAIR : k - 1;
        /* the kind first: listing HDV formats needs no encoder probe */
        if (g_formats[i].kind != kind || !format_offered((marvin_format_t)i))
            continue;
        if (out && n < max) {
            out[n] = g_formats[i];
            out[n].size = sizeof(out[n]);
        }
        n++;
    }
    return n;
}

marvin_status_t marvin_session_format_info(marvin_format_t f, marvin_format_info_t *out)
{
    if ((unsigned)f >= MARVIN_FMT_COUNT || !out)
        return MARVIN_ERR_ARG;
    *out = g_formats[f];
    out->size = sizeof(*out);
    return MARVIN_OK;
}

/* The file name extension of format f for these options: the format's own, except
 * that a raw HDV transport stream keeps the user's .ts when they asked for it (default .m2t). */
static void format_ext(const marvin_capture_opts_t *o, marvin_format_t f, char *out, size_t out_size)
{
    marvin_format_info_t fi;
    if (marvin_fmt_is_hdv_ts(f) && o && o->ts_extension[0])
        snprintf(out, out_size, "%.7s", o->ts_extension);
    else if (marvin_session_format_info(f, &fi) == MARVIN_OK)
        marvin_str_copy(out, out_size, fi.extension);
    else
        marvin_str_copy(out, out_size, "dat");
}

static unsigned first_scene_number(const marvin_session_t *s)
{
    return s->capture_opts.first_number ? s->capture_opts.first_number : 1;
}

/* Zeroes the capture-total counters (a capture or input switch begins, or the user asks). */
static void reset_frame_counters(marvin_session_t *s)
{
    s->frames = s->frames_dropped = s->frames_damaged = s->lost_blocks = s->ts_errors = 0;
    s->captured_s = 0;
    s->write_dropped = s->audio_write_dropped = 0;
    s->frames_error = s->frames_error_v = s->frames_error_a = 0;
    s->clip_frames_error_v = s->clip_frames_error_a = 0;
    memset(s->head_blocks, 0, sizeof(s->head_blocks));
    memset(s->head_bad, 0, sizeof(s->head_bad));
    memset(s->clip_head_blocks, 0, sizeof(s->clip_head_blocks));
    memset(s->clip_head_bad, 0, sizeof(s->clip_head_bad));
    s->clip_frames = s->clip_frames_error = s->clip_frames_dropped = s->clip_write_dropped = 0;
    s->frames_unlocked = s->clip_frames_unlocked = 0;
    s->frames_unlocked_rep = s->frames_lost_transfer = s->hdv_lost = 0;
    s->test_units = 0;
    s->rescue_path[0] = 0;
    s->audio_fill_total = s->audio_jumps_total = 0;
    s->counters_frozen = s->counters_reset = 0;
    s->counters_t0 = marvin_session_now();
    memset(s->errwin_f, 0, sizeof(s->errwin_f));
    memset(s->errwin_e, 0, sizeof(s->errwin_e));
    memset(s->errwin_ev, 0, sizeof(s->errwin_ev));
    memset(s->errwin_ea, 0, sizeof(s->errwin_ea));
    s->errwin_head = 0;
    s->sinkf_error = s->sinkf_error_v = s->sinkf_error_a = s->sinkf_repeated = 0;
    s->err_video_blocks = s->err_audio_blocks = s->err_missing_blocks = 0;
    memset(&s->drops, 0, sizeof(s->drops));
    s->drop_lines = 0;
    s->err_lines = 0;
    memset(&s->err_run, 0, sizeof(s->err_run));
    marvin_playdir_reset(&s->playdir);
    s->cnt_log_frames = s->cnt_log_err = s->cnt_log_drop = 0;
    s->cnt_log_t = 0;
    s->hdv_err_reset = 1;
    marvin_mute_reset(&s->mute);
}

/* Whether what arrives now counts. During a capture only what has a file to go to does (not
 * what arrives between two passes, during a rewind, or before the file opens); with no capture
 * running everything does, so the totals say what the input brings since it was selected; once a
 * capture has ended nothing does: its totals stay as they were (counters_frozen) until the next
 * capture or input switch. Caller holds the lock. */
static int counting(const marvin_session_t *s)
{
    return s->sink || (!capture_active(s) && !s->counters_frozen);
}

/* The device-buffer window (marvin_devbuf.h): starts over when the source kind or the frame rate
 * changes; count = the frame counter it follows (it may restart: then it goes on from there). Returns
 * the frame position for the next feed. Caller holds the lock. */
static uint64_t devbuf_begin(marvin_session_t *s, int kind, uint64_t count)
{
    int hz60 = kind == 1 ? marvin_hw_std_is_60hz(s->analog_cfg.standard) : s->is_60hz;
    if (s->devbuf_kind != kind || s->devbuf_60hz != hz60) {
        marvin_devbuf_reset(&s->devbuf, marvin_devbuf_window_frames(hz60));
        s->devbuf_kind = kind;
        s->devbuf_60hz = hz60;
        s->devbuf_pos = 0;
        s->devbuf_count = count;
        marvin_rate_reset(&s->usb_rate);
    }
    s->devbuf_pos += count >= s->devbuf_count ? count - s->devbuf_count : count;
    s->devbuf_count = count;
    s->devbuf_t = marvin_session_now();
    return s->devbuf_pos;
}

/* The bytes read from the unit so far, for the USB bandwidth; a total going back is a new stream.
 * Caller holds the lock. */
static void usb_rate_feed(marvin_session_t *s, uint64_t bytes)
{
    if (s->usb_rate.have_latest && bytes < s->usb_rate.latest_b)
        marvin_rate_reset(&s->usb_rate);
    marvin_rate_add(&s->usb_rate, marvin_session_now(), bytes);
}

/* One video unit (DV frame / HDV picture / analog frame) arrived. err_v, err_a: which kind of error
 * (DV / HDV; analog 0). Caller holds the lock. */
static void count_frame(marvin_session_t *s, int err, int err_v, int err_a, int dropped)
{
    if (!counting(s))
        return;
    s->frames++;
    s->clip_frames++;
    /* the length is summed per unit, at the rate it came in: a tape can change from PAL to NTSC,
     * and a unit that arrives with no file open (after a pass ended, before the rewind took
     * effect) is not in any file */
    if (s->sink)
        s->captured_s += unit_seconds(s);
    if (err) { s->frames_error++; s->clip_frames_error++; }
    if (err_v) { s->frames_error_v++; s->clip_frames_error_v++; }
    if (err_a) { s->frames_error_a++; s->clip_frames_error_a++; }
    if (dropped) { s->frames_dropped++; s->clip_frames_dropped++; }
    /* the rolling window of the last frames (marvin_status_snapshot_t.window_frames) */
    if (s->errwin_f[s->errwin_head] >= MARVIN_ERRWIN_BUCKET) {
        s->errwin_head = (s->errwin_head + 1) % MARVIN_ERRWIN_BUCKETS;
        s->errwin_f[s->errwin_head] = s->errwin_e[s->errwin_head] = 0;
        s->errwin_ev[s->errwin_head] = s->errwin_ea[s->errwin_head] = 0;
    }
    s->errwin_f[s->errwin_head]++;
    if (err) s->errwin_e[s->errwin_head]++;
    if (err_v) s->errwin_ev[s->errwin_head]++;
    if (err_a) s->errwin_ea[s->errwin_head]++;
}

/* Frames that are not in the output at all (lost in transit, a DV unit no sink can take, an HDV
 * picture lost at a file's gate): dropped ones, not in `frames`. Caller holds the lock. */
static void count_lost_frames(marvin_session_t *s, uint64_t n)
{
    if (!counting(s))
        return;
    s->frames_dropped += n;
    s->clip_frames_dropped += n;
}

/* A unit count_frame() counted on arrival did not reach its file after all (the writer queue
 * refused it, the HDV gate). It is taken out of `frames` and the captured length; the caller
 * counts it as dropped where it was lost. Never below zero: a new file or capture may have
 * reset the counters since it arrived. Caller holds the lock. */
static void uncount_frame(marvin_session_t *s)
{
    if (s->frames) s->frames--;
    if (s->clip_frames) s->clip_frames--;
    s->captured_s -= unit_seconds(s);
    if (s->captured_s < 0)
        s->captured_s = 0;
}

/* What one DV frame / HDV picture adds to the error counters; applied once the unit has a file
 * (apply_unit_counts()). */
typedef struct {
    int err, dropped;
    int err_v, err_a;            /* the kinds of err: video, audio (one of them at least) */
    int unparsed;                /* a DV unit of neither 10 nor 12 sequences: no sink writes it */
    int hdv;                     /* an HDV picture: into HDV MOV / MKV the file counts instead */
    uint64_t video, audio, missing;
    unsigned head_blocks[2][2], head_bad[2][2];     /* DV: per drum head (dv_error.h) */
} unit_counts_t;

/* A DV frame's errors as its counts. */
static void unit_counts_dv(unit_counts_t *uc, const dv_frame_errors_t *e)
{
    uc->err = e->frame_error;
    uc->err_v = e->video_error;
    uc->err_a = e->audio_error;
    uc->dropped = e->frame_dropped;
    uc->video = e->video_err + e->video_concealed;
    uc->audio = e->audio_err;
    uc->missing = e->missing_blocks;
    memcpy(uc->head_blocks, e->head_blocks, sizeof(uc->head_blocks));
    memcpy(uc->head_bad, e->head_bad, sizeof(uc->head_bad));
}

#define ERR_RUN_GOOD 12     /* so many good frames in a row end a run of frames with errors */

/* The run of frames with errors that is over, for the log. */
static void log_err_run(marvin_session_t *s)
{
    const err_run_t r = s->err_run;
    memset(&s->err_run, 0, sizeof(s->err_run));
    if (!r.frames || s->err_lines >= DROP_LOG_MAX)
        return;
    s->err_lines++;
    const int one = r.frames == 1;
    marvin_logf(MARVIN_LOG_INFO, "session: %llu frame(s) with errors written %s%s%s: %llu video, %llu audio, %llu missing DIF "
                "block(s), %llu in the worst frame%s; %llu error frame(s) in the capture now%s\n",
                (unsigned long long)r.frames, r.from, one ? "" : " to ", one ? "" : strncmp(r.to, "at ", 3) ? r.to : r.to + 3,
                (unsigned long long)r.video, (unsigned long long)r.audio, (unsigned long long)r.missing,
                (unsigned long long)r.worst, r.empty ? ", some nearly empty" : "", (unsigned long long)s->frames_error,
                s->err_lines == DROP_LOG_MAX ? " (no more lines about error frames)" : "");
}

static void apply_unit_counts(marvin_session_t *s, const unit_counts_t *uc, const char *where)
{
    if (!counting(s))
        return;
    if (uc->unparsed) {
        /* not in the output, so not in `frames` (nor the captured length): a dropped one */
        s->frames_damaged++;
        count_lost_frames(s, 1);
        log_drop(s, MARVIN_DROP_UNPARSED, 1, where, NULL);
        return;
    }
    int file_counts = uc->hdv && s->sink && s->file_kind == MARVIN_KIND_HDV &&
                      marvin_fmt_hdv_repairs(s->active_format);
    count_frame(s, !file_counts && uc->err, !file_counts && uc->err_v, !file_counts && uc->err_a, uc->dropped);
    for (int k = 0; k < 2; k++)
        for (int h = 0; h < 2; h++) {
            s->head_blocks[k][h] += uc->head_blocks[k][h];
            s->head_bad[k][h] += uc->head_bad[k][h];
            s->clip_head_blocks[k][h] += uc->head_blocks[k][h];
            s->clip_head_bad[k][h] += uc->head_bad[k][h];
        }
    if (uc->err && !file_counts && s->sink) {
        /* what went into the file with errors (with retry: after every re-read of it), a line per run */
        err_run_t *r = &s->err_run;
        if (!r->frames++)
            snprintf(r->from, sizeof(r->from), "%s", where && where[0] ? where : "(no timecode)");
        snprintf(r->to, sizeof(r->to), "%s", where && where[0] ? where : "(no timecode)");
        r->good = 0;
        r->video += uc->video;
        r->audio += uc->audio;
        r->missing += uc->missing;
        r->empty += uc->dropped != 0;
        uint64_t all = uc->video + uc->audio + uc->missing;
        r->worst = all > r->worst ? all : r->worst;
    } else if (s->err_run.frames && ++s->err_run.good > ERR_RUN_GOOD) {
        log_err_run(s);
    }
    if (uc->dropped) {
        char d[48];
        snprintf(d, sizeof(d), "%llu DIF blocks missing", (unsigned long long)uc->missing);
        log_drop(s, MARVIN_DROP_EMPTY, 1, where, d);
    }
    s->err_video_blocks += uc->video;
    s->err_audio_blocks += uc->audio;
    s->err_missing_blocks += uc->missing;
}

/* Numbered output: the names after a taken one, for the lazy sink (sink_lazy.c, "Taken names":
 * Android shared storage can hold files of this name that the app cannot see). Owned by the
 * sink, which may use it on the writer thread after the session moved on, hence the copy. */
typedef struct {
    char base[MARVIN_PATH_MAX];
    char ext[16];
    marvin_naming_opts_t nopts;
} renumber_ctx_t;

static int renumber_next(void *ctx, unsigned k, char *out, size_t cap)
{
    const renumber_ctx_t *c = ctx;
    marvin_naming_opts_t o = c->nopts;
    o.scene_index += k;
    return marvin_naming_build(c->base, &o, c->ext, out, cap) == 0 ? 0 : -1;
}

/* Takes over the name the lazy sink moved the open file to, if it had to skip a taken number:
 * current_file (status, events, the closer) and scene_index (the next scene counts on from
 * it). Caller holds the lock. */
static void adopt_renumbered_file(marvin_session_t *s)
{
    char path[MARVIN_PATH_MAX];
    unsigned k = s->sink ? marvin_sink_lazy_renumbered(s->sink, path, sizeof(path)) : 0;
    if (k == 0 || strcmp(path, s->current_file) == 0)
        return;     /* none, or already taken over */
    snprintf(s->current_file, sizeof(s->current_file), "%s", path);
    s->scene_index += k;
}

/* A file could not be opened: for a capture (its first file, a scene split, the next pass)
 * that ends the capture and stops the deck, which has been sent PLAY by then; then the
 * session is in ERROR. s->sink is NULL here. Caller holds the lock.
 * Inside a cut (open_fail_defer) the hold-back / split code is still in the middle of its
 * callbacks: ending the capture there would release the lock (closer_drain_unlocked()) with
 * their state half updated, and they would go on with a capture that has ended. Only the
 * failure is noted; with no file open no unit goes anywhere, and capture_guard() ends the
 * capture at the next tick (open_fail_finish()). */
static void open_failed(marvin_session_t *s, marvin_status_t st, const char *text)
{
    if (s->open_fail_defer && s->capture_began) {
        if (!s->open_fail_pending) {
            s->open_fail_pending = 1;
            s->open_fail_status = st;
            snprintf(s->open_fail_text, sizeof(s->open_fail_text), "%s", text);
        }
        return;
    }
    if (s->capture_began) {
        /* The earlier files may still be draining to a slow disk: waiting for them with the
         * lock held would freeze every status call meanwhile. */
        closer_drain_unlocked(s);
        capture_report_end(s, MARVIN_STOP_WRITE_ERROR,
                           s->opening_first_file ? "the output file could not be created"
                                                 : "the next output file could not be created");
        if (s->capture_opts.start_deck && s->dev.camera_node)
            deck_send(s, s->dev.camera_node, MARVIN_DECK_CMD_STOP);
    }
    set_error(s, st, text);
}

typedef struct {
    marvin_sink_t *sink;
    const char *path;
    const marvin_sink_params_t *params;
    marvin_status_t st;
} sink_open_t;

/* The sink looks at the folder (the file itself is made on the writer's thread, marvin_sink_lazy). */
static void sink_open_fn(void *arg)
{
    sink_open_t *o = arg;
    o->st = o->sink->open(o->sink, o->path, o->params);
}

/* What the file says about where it is from, for an archive. Caller holds the lock. */
static void add_tags(const marvin_session_t *s, marvin_kind_t kind, marvin_sink_params_t *p)
{
    char v[64];
    marvin_sink_tag_add(p, "MARVINCAPTURE_VERSION", MARVIN_APP_VERSION);
    marvin_sink_tag_add(p, "MARVINCAPTURE_INPUT", kind == MARVIN_KIND_HDV ? "HDV" : kind == MARVIN_KIND_DV ? "DV"
                                                 : s->input == MARVIN_INPUT_SVIDEO ? "S-Video" : "Composite");
    if (s->is_replay)
        return;                 /* no capture: no device, no deck, and the same file every time */
    const time_t t = time(NULL);
    const struct tm *tm = localtime(&t);
    if (tm && strftime(v, sizeof(v), "%Y-%m-%dT%H:%M:%S%z", tm) > 0)
        marvin_sink_tag_add(p, "MARVINCAPTURE_CAPTURE_DATE", v);
    if (s->dev.model && s->dev.model->name)
        marvin_sink_tag_add(p, "MARVINCAPTURE_DEVICE", s->dev.model->name);
    if (s->dev.have_guid) {
        snprintf(v, sizeof(v), "%08X%08X", (unsigned)s->dev.guid_hi, (unsigned)s->dev.guid_lo);
        marvin_sink_tag_add(p, "MARVINCAPTURE_DEVICE_SERIAL", v);
    }
    if (kind == MARVIN_KIND_ANALOG || !s->dev.camera_node)
        return;
    if (s->dev.camera_guid_hi || s->dev.camera_guid_lo) {
        snprintf(v, sizeof(v), "%08X%08X", (unsigned)s->dev.camera_guid_hi, (unsigned)s->dev.camera_guid_lo);
        marvin_sink_tag_add(p, "MARVINCAPTURE_DECK_GUID", v);
    }
    const char *vendor = s->dev.camera_vendor[0] ? s->dev.camera_vendor : marvin_ui_camera_vendor_name(s->dev.camera_vendor_id);
    marvin_sink_tag_add(p, "MARVINCAPTURE_DECK_MANUFACTURER", vendor);
    marvin_sink_tag_add(p, "MARVINCAPTURE_DECK_MODEL_NO", s->dev.camera_model);
    marvin_sink_tag_add(p, "MARVINCAPTURE_ERROR_RETRY", s->capture_opts.retry ? "on" : "off");
}

static void open_sink_for_scene(marvin_session_t *s)
{
    /* numbered: scene split, a first number, or the files after a format change */
    marvin_naming_opts_t nopts = {
        .scene_split = scene_split_on(s),
        .always_number = s->capture_opts.first_number != 0 || s->fmt_numbered,
        .scene_index = s->scene_index,
    };
    char path[MARVIN_PATH_MAX];
    const int to_stdout = marvin_path_is_stdout(s->capture_opts.path);
    if (to_stdout) {
        snprintf(path, sizeof(path), "-");
    } else if (marvin_naming_build(s->naming_base, &nopts, s->naming_ext, path, sizeof(path)) != 0) {
        open_failed(s, MARVIN_ERR_ARG, "output path too long");
        return;
    }

    /* a file is created by its first video unit (marvin_sink_lazy): no video, no file */
    s->sink = to_stdout ? marvin_sink_create_stdout(s->file_kind)
                        : marvin_sink_lazy(marvin_sink_create(s->active_format));
    if (!s->sink) {
        open_failed(s, MARVIN_ERR_ARG, "unsupported output format");
        return;
    }
    if (!to_stdout && s->capture_opts.first_number != 0) {
        renumber_ctx_t *rc = calloc(1, sizeof(*rc));
        if (rc) {
            snprintf(rc->base, sizeof(rc->base), "%s", s->naming_base);
            snprintf(rc->ext, sizeof(rc->ext), "%s", s->naming_ext);
            rc->nopts = nopts;
            marvin_sink_lazy_set_renumber(s->sink, renumber_next, rc, free);
        }
    }

    marvin_sink_params_t params;
    memset(&params, 0, sizeof(params));
    /* the open file's kind; its format is the stream's confirmed one (dv_on_unit()) */
    const marvin_kind_t kind = s->file_kind;
    params.kind = kind;
    marvin_str_copy(params.title, sizeof(params.title), s->capture_opts.title);
    /* The file's kind's aspect (aspect_hdv for HDV, aspect for DV and analog: a tape that
     * switches kind gives each file its own). AUTO resolves to the stream's own detected aspect (DV: VAUX 16:9
     * flag via dv_on_unit(); analog: fixed 4:3; HDV: the sequence header's
     * aspect_ratio_information, 16:9 until one was seen) -- see the
     * coordinator's "Default AUTO = stream's own". Wider than 4:3 is 16:9. */
    marvin_aspect_t effective_aspect = file_aspect(&s->capture_opts, kind);
    if (effective_aspect == MARVIN_ASPECT_AUTO)
        effective_aspect = s->dar_num * 3 > s->dar_den * 4 ? MARVIN_ASPECT_16_9 : MARVIN_ASPECT_4_3;
    params.aspect = effective_aspect;

    int is_pal = s->detected_std != MARVIN_STD_NTSC && s->detected_std != MARVIN_STD_NTSC_443 &&
                 s->detected_std != MARVIN_STD_NTSC_J;
    /* Analog: "PAL" here means 625/50, which PAL-M and PAL-60 are not. */
    if (kind == MARVIN_KIND_ANALOG)
        is_pal = !marvin_hw_std_is_60hz(s->analog_cfg.standard);
    if (kind == MARVIN_KIND_ANALOG) {
        params.width = (int)s->analog_width;
        params.height = (int)s->analog_height;
        params.fps_num = is_pal ? 25 : 30000;
        params.fps_den = is_pal ? 1 : 1001;
        params.interlaced = 1;
        params.top_field_first = !s->analog_bff;   /* the order the source was opened with */
        params.audio_rate = 48000;
        params.audio_channels = 2;
    } else if (kind == MARVIN_KIND_DV) {
        params.width = 720;
        params.height = is_pal ? 576 : 480;
        params.fps_num = is_pal ? 25 : 30000;
        params.fps_den = is_pal ? 1 : 1001;
        params.interlaced = 1;
        params.top_field_first = 0; /* DV: BFF, per the plan */
        /* the audio the stream's AAUX says (the DV sinks also read it from the first frame) */
        params.audio_rate = s->fmtw.cur.audio_rate > 0 ? s->fmtw.cur.audio_rate : 48000;
        params.audio_channels = s->fmtw.cur.audio_channels > 0 ? s->fmtw.cur.audio_channels : 2;
    } else { /* HDV: what the stream says (dv_on_unit()); 1080i29.97 TFF until it is known */
        params.width = s->hdv_seq_w ? s->hdv_seq_w : 1440;
        params.height = s->hdv_seq_h ? s->hdv_seq_h : 1080;
        hdv_frame_rate(s, &params.fps_num, &params.fps_den);
        params.interlaced = hdv_interlaced(s);
        params.top_field_first = params.interlaced && !s->hdv_bff;
        params.audio_rate = 48000;
        params.audio_channels = 2;
    }
    marvin_sink_sar_for(kind, is_pal, params.aspect, params.width, params.height,
                      &params.sample_aspect_num, &params.sample_aspect_den);
    params.colour_matrix = kind == MARVIN_KIND_HDV ? MARVIN_MATRIX_BT709 : MARVIN_MATRIX_BT601;
    params.deinterlace = marvin_fmt_clamp_deinterlace(s->capture_opts.deinterlace);
    params.video_quality = marvin_fmt_clamp_quality(s->capture_opts.video_quality);
    params.pcm_audio = marvin_fmt_pcm_audio(s->active_format, s->capture_opts.pcm_audio);
    params.timecode_track = s->capture_opts.timecode_track;
    params.ffv1_compression = MARVIN_FFV1_SMALLEST;  /* always; marvin_capture_opts_t.ffv1_compression is ignored */

    add_tags(s, kind, &params);

    sink_open_t so = { s->sink, path, &params, MARVIN_OK };
    off_thread(s, sink_open_fn, &so);
    marvin_status_t st = so.st;
    s->files_opened++;
    if (st == MARVIN_OK && s->test_open_fail && s->files_opened == s->test_open_fail)
        st = MARVIN_ERR_IO;  /* test seam MARVIN_TEST_OPEN_FAIL: the drive refuses this file */
    if (st != MARVIN_OK) {
        s->sink->close(s->sink); /* never opened: nothing to count */
        s->sink = NULL;
        open_failed(s, st, "failed to open output");
        return;
    }
    /* A full queue ends the capture (PIPE_SLOW / DISK_SLOW, capture_guard()):
     * the file then stops before the first lost unit instead of going on
     * with a hole that the sinks, counting frames, would not show. */
    size_t cap = to_stdout ? MARVIN_WRITER_PIPE_CAPACITY
               : kind == MARVIN_KIND_ANALOG ? MARVIN_WRITER_ANALOG_CAPACITY : 0;
    if (s->test_writer_queue)
        cap = (size_t)s->test_writer_queue;
    /* analog: the stand-ins for lost frames go in as repeats of the frame before, which take no
     * room in the queue, so a long gap filled at once cannot overflow it */
    s->writer_cap = cap;
    s->writer = marvin_writer_start_ex(cap, writer_consume, s->sink,
                                       MARVIN_WRITER_OVERFLOW_FATAL |
                                        (kind == MARVIN_KIND_ANALOG ? MARVIN_WRITER_REPEATS : 0));
    s->writer_gen++;
    s->av_frames = s->av_samples = 0;
    if (!s->writer) {
        /* no memory for the queue (or no thread): without a writer every unit would be
         * skipped and the capture would "run" without a file */
        s->sink->close(s->sink);
        s->sink = NULL;
        open_failed(s, MARVIN_ERR_NOMEM, "not enough memory to write the output file");
        return;
    }
    marvin_str_copy(s->current_file, sizeof(s->current_file), path);
    s->encoder_behind_logged = 0;
    marvin_split_new_file(&s->split);
    /* the clip counters restart with every file (frames still held back by a
     * pending split were counted into the previous clip: at most ~1 s) */
    s->clip_frames = s->clip_frames_error = s->clip_frames_dropped = s->clip_write_dropped = 0;
    s->clip_no++;
    s->clip_frames_error_v = s->clip_frames_error_a = 0;
    memset(s->clip_head_blocks, 0, sizeof(s->clip_head_blocks));
    memset(s->clip_head_bad, 0, sizeof(s->clip_head_bad));
    s->clip_frames_unlocked = 0;
    /* a file is announced when its first unit has been written; stdout has no file to wait for */
    s->file_announced = to_stdout;
    if (to_stdout)
        marvin_session_push_event(s, MARVIN_EVT_FILE_OPENED, 0, path);
}

/* Sends MARVIN_EVT_FILE_OPENED once the open file has received its first video
 * unit (it does not exist before). Caller holds the lock. */
static void file_announce(marvin_session_t *s)
{
    if (!s->sink || s->file_announced || !s->sink->get_status)
        return;
    marvin_sink_status_t sst;
    memset(&sst, 0, sizeof(sst));
    s->sink->get_status(s->sink, &sst);
    if (sst.units_written > 0) {
        adopt_renumbered_file(s);
        s->file_announced = 1;
        marvin_session_push_event(s, MARVIN_EVT_FILE_OPENED, 0, s->current_file);
    }
}

/* ========================================================================
 * audio meters + monitor ring: shared by analog line-in (analog_audio_cb,
 * below), DV (dv_on_unit(), via dv_audio_extract()) and HDV (dv_on_unit()
 * via marvin_hdv_audio_t's own decode thread and marvin_session_feed_monitor_audio()
 * below) -- interleaved s16 stereo at 48 kHz only; callers resample first
 * if their source wasn't already 48 kHz (marvin_audio_resample.h).
 * ==================================================================== */

/* Caller must already hold s->mtx (marvin_session_lock()) -- true of every
 * call site in this file (analog_audio_cb() and dv_on_unit() both lock
 * before doing anything else). */
static double meter_clock(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* Test seam MARVIN_REPLAY_FAST=1: the replay device runs unpaced: no real-time frame pacing, and its
 * simulated rewind takes 0.1 s, not 2 s. For tests that don't look at real-time behaviour (the
 * capture may be over before the test's first poll); default off. Read on every use, so a test
 * can switch it per phase. */
static int replay_fast(void)
{
    const char *v = getenv("MARVIN_REPLAY_FAST");
    return v && v[0] == '1';
}

/* Replay pacing: sleep until *next, then advance it by one frame period.
 * Deadline based, so decode/write time doesn't slow playback below real
 * time (live audio monitoring needs the true sample rate); after a pause or
 * a long stall it resynchronises instead of bursting to catch up. */
static void pace_frame(double *next, double period)
{
    if (replay_fast())
        return;
    double now = meter_clock();
    if (*next == 0 || now - *next > 0.5)
        *next = now;
    *next += period;
    double wait = *next - now;
    if (wait > 0)
        sleep_ms((int)(wait * 1000.0 + 0.5));
}

/* Sound for the audio monitor only (pcm NULL: silence in place of sound that was lost, so what
 * follows keeps its time). Caller holds s->mtx. The reader is a real-time audio thread, so its gaps
 * and jumps are logged from here, once a second at most. */
static void monitor_push_locked(marvin_session_t *s, const int16_t *pcm, unsigned frames)
{
    if (!s->mon_enabled || !frames)
        return;
    pthread_mutex_lock(&s->mon_mtx);
    marvin_monbuf_write(&s->mon, pcm, frames);
    uint64_t gaps = s->mon.gaps, jumps = s->mon.jumps;
    pthread_mutex_unlock(&s->mon_mtx);
    if (gaps == s->mon_gaps_logged && jumps == s->mon_jumps_logged)
        return;
    double now = meter_clock();
    if (now - s->mon_log_t < 1.0)
        return;
    marvin_logf(MARVIN_LOG_DEBUG, "session: audio monitor: %llu gap(s), %llu jump(s) more (%llu, %llu in all); "
                "only the live sound, not the file\n",
                (unsigned long long)(gaps - s->mon_gaps_logged), (unsigned long long)(jumps - s->mon_jumps_logged),
                (unsigned long long)gaps, (unsigned long long)jumps);
    s->mon_gaps_logged = gaps;
    s->mon_jumps_logged = jumps;
    s->mon_log_t = now;
}

static void feed_audio_locked(marvin_session_t *s, const int16_t *pcm, unsigned frames)
{
    if (!frames)
        return;
    s->audio_meter_t = meter_clock();
    double sum[2] = { 0, 0 };
    int peak[2] = { 0, 0 };
    for (unsigned i = 0; i < frames; i++) {
        for (int ch = 0; ch < 2; ch++) {
            int v = pcm[i * 2 + ch];
            int av = v < 0 ? -v : v; /* int: -32768 has no int16_t magnitude */
            if (av > peak[ch]) peak[ch] = av;
            sum[ch] += (double)v * v;
        }
    }
    for (int ch = 0; ch < 2; ch++) {
        double rms = sqrt(sum[ch] / frames) / 32768.0;
        double pk = peak[ch] / 32768.0;
        if (!s->audio_peak_acc_n || pk > s->audio_peak_acc[ch])
            s->audio_peak_acc[ch] = (float)pk;
        s->audio_peak_db[ch] = pk > 0 ? (float)(20.0 * log10(pk)) : -144.0f;
        s->audio_rms_db[ch] = rms > 0 ? (float)(20.0 * log10(rms)) : -144.0f;
    }
    s->audio_peak_acc_n++;
    monitor_push_locked(s, pcm, frames);
}

/* For callers that don't already hold s->mtx -- today only marvin_hdv_audio_t's
 * own decode thread, via the marvin_hdv_audio_feed_cb passed to
 * marvin_hdv_audio_create() in marvin_session_open(). */
static void marvin_session_feed_monitor_audio(void *user, const int16_t *pcm, unsigned frames)
{
    marvin_session_t *s = user;
    marvin_session_lock(s);
    feed_audio_locked(s, pcm, frames);
    marvin_session_unlock(s);
}

/* ========================================================================
 * DV/HDV: the dv image's records -> marvin_dvunits; on_unit -> preview / subcode / scene
 * ==================================================================== */

typedef struct {
    marvin_session_t *s;
    double last_tick_transport_poll;
    /* HDV PID map, accumulated across pictures: PAT/PMT ride in only some
     * pictures, so a per-picture scan would leave most of them without a
     * video PID (no preview, no audio, no GOP timecode). */
    hdv_pid_map_t hdv_map;
    int hdv_map_init;
    hdv_auxv_reader_t auxv;     /* the timecode, date and rec start marks of AUX-V */
    int auxv_none;              /* GOPs in a row without a timecode there */
    /* 1394 bus watch (dv_tick): async read of OHCI SelfIDCount, whose
     * generation field (23:16) changes with every bus reset and whose size
     * field (10:2) follows the node count */
    int bus_pending;
    double bus_poll_s;
    marvin_dvlink_bus_watch_t bus_watch;
    marvin_mute_hdv_t mute_hdv;      /* the MP2 frames, for muted sound */
    hdv_err_state_t hdv_err;         /* continuity / reference tracking for the error stats */
    unsigned units_out;              /* frames / pictures handed to dv_on_unit() (replay pacing) */
    marvin_kind_t unit_kind;         /* the kind of the last unit (DV <-> HDV resets the above) */
    marvin_dvunits_t *units;         /* the stream's unit assembler (NULL for a frame / TS file replay) */
    int slow_out;                    /* the unit comes from dv_slow: preview and monitor had it */
    marvin_slowtry_tape_t slow_done; /* the damage of the tape frame dv_slow gave last ... */
    int slow_done_ok;                /* ... for the trial of the slow modes: 0 none, -1 wanted, 1 there */
} dv_ctx_t;

/* A pass or capture that ends on its own: the frame (or HDV picture) the reassembler still
 * holds belongs to the file that is closing, and the data after the rewind starts a new
 * stream (it must not push that frame out into the next file, nor be glued to a half
 * frame). The frame is emitted into the open file, then the reassembler starts afresh.
 * Without the session lock: the reassembler's callbacks take it. */
static void slow_flush(dv_ctx_t *ctx, int at_end);
static void dv_reasm_restart(dv_ctx_t *ctx)
{
    if (ctx->units)
        marvin_dvunits_restart(ctx->units);
    slow_flush(ctx, 1);
}

/* The same after a capture that ended some other way (a user's Stop, an error): the held
 * frame is dropped, not written, and the next capture starts on clean ground. Calls no
 * callback, so it is safe under the lock. */
static void dv_reasm_discard(dv_ctx_t *ctx)
{
    if (ctx->units)
        marvin_dvunits_discard(ctx->units);
}

/* The capture makes normal-speed DV of a tape that plays in slow motion (dv_slow.h). Caller holds
 * the lock. */
static int slow_on(const marvin_session_t *s)
{
    return (s->capture_opts.slow_play || s->slow_route) && s->input == MARVIN_INPUT_DV && capture_active(s) &&
           !(s->stream_kind_known && s->stream_kind == MARVIN_KIND_HDV);
}

/* The speed the tape plays at for such a capture (1/2 until it is measured), 1 for any other.
 * Caller holds the lock. */
static double tape_speed(const marvin_session_t *s)
{
    if (!slow_on(s))
        return 1.0;
    return s->slow_speed > 0 ? s->slow_speed : 0.5;
}

/* A capture's minute limit in real seconds without a signal: the minutes are of the tape. */
static double idle_limit_s(const marvin_session_t *s)
{
    return s->capture_opts.idle_stop_minutes * 60.0 / tape_speed(s);
}

/* elapsed_s, the time limit: they are of the tape, which runs slower. Called each tick
 * while capturing; moves the start on by the part of the time that was no tape. A retry's wind has
 * its own way of stopping the clock (retry_tick()). Caller holds the lock. */
static void slow_clock(marvin_session_t *s, double now)
{
    int run = s->state == MARVIN_STATE_CAPTURING && s->capture_start_s > 0 && slow_on(s) &&
              s->slow_speed > 0 && !(s->retry && marvin_retry_busy(s->retry));
    if (run && s->slow_tick_s > 0)
        s->capture_start_s += (now - s->slow_tick_s) * (1.0 - s->slow_speed);
    s->slow_tick_s = run ? now : 0;
}

/* Forward decls: defined further down (near handle_inline_commands()), but
 * dv_on_unit()/analog_video_cb() above them need to call in when the
 * stream's kind newly becomes known. */
static void maybe_begin_capture(marvin_session_t *s, uint16_t camera_node);

/* What dv_on_unit() found out about a unit on arrival, for its commit (unit_commit()): at once,
 * or once the retry engine lets it go (marvin_retry.h), possibly mended. */
typedef struct {
    marvin_kind_t kind;
    int aux;                    /* HDV: not a picture (PAT/PMT unit from dv_write_cb()) */
    marvin_stream_fmt_t obs;
    unsigned flags;
    marvin_scene_record_t rec;
    int have_rec;
    unit_counts_t uc;
    marvin_mute_unit_t mu;      /* its sound */
    int dar_num, dar_den, bff;
} unit_meta_t;

static int retry_routes(const marvin_session_t *s);
static void retry_budget(marvin_session_t *s);

static int dv_write_cb(const uint8_t *data, size_t len, void *user)
{
    dv_ctx_t *ctx = user;
    marvin_session_t *s = ctx->s;
    if (unit_kind(data, len) != MARVIN_KIND_HDV)
        return 0; /* a DV frame: dv_on_unit() follows and routes it */
    marvin_session_lock(s);
    /* HDV: the latest PAT/PMT, to start a file with (hdv_write_gate(), scene_cut()); every unit,
     * captured or not, including the reassembler's own PAT/PMT unit at its gate. */
    hdv_psi_scan(&s->hdv_psi, data, len / HDV_TS_PACKET_SIZE);
    /* A picture gets dv_on_unit() next, which routes it. A unit that is no picture (that
     * PAT/PMT unit, what precedes the TS replay's first picture) gets none: it joins the
     * held units here with the index of the picture that follows it, so it goes where that
     * picture goes (after a new video PID or a DV -> HDV change: the new file, where the
     * gate writes the latest PAT/PMT in front of the first GOP anyway). */
    if (s->sink && hdv_picture_pid(data, len) < 0) {
        if (retry_routes(s) && s->stream_kind_known) {
            /* in line with the pictures the retry engine holds */
            unit_meta_t m;
            memset(&m, 0, sizeof(m));
            m.kind = MARVIN_KIND_HDV;
            m.aux = 1;
            m.bff = -1;
            marvin_retry_unit_t ru;
            memset(&ru, 0, sizeof(ru));
            ru.hdv = 1;
            ru.data = data;
            ru.len = len;
            ru.meta = &m;
            ru.meta_len = sizeof(m);
            retry_budget(s);
            marvin_retry_push(s->retry, marvin_session_now(), &ru);
        } else {
            hdv_psi_scan(&s->hdv_psi_out, data, len / HDV_TS_PACKET_SIZE);
            if (!hdv_gate_now(s, data, len))
                hold_push(s, data, len, s->unit_seq, 0);
        }
    }
    marvin_session_unlock(s);
    return 0;
}

/* So many GOPs in a row without a timecode in AUX-V: this recording has none there (a dropout is shorter). */
#define HDV_AUXV_GONE_GOPS 20

/* The tape runs at 29.97 / 59.94 Hz, where a time code's drop-frame flag means something:
 * HDV by its sequence header's rate, DV and analog by their 50/60 Hz. */
static int tc_ntsc_rate(const marvin_session_t *s)
{
    if (s->stream_kind == MARVIN_KIND_HDV && s->hdv_fps_den > 0)
        return s->hdv_fps_den == 1001;
    return s->is_60hz;
}

/* The status fields of a DV / HDV stream from its confirmed format (s->fmtw.cur), so a
 * single frame or GOP with another value neither shows nor reaches a file's parameters.
 * Caller holds the lock. */
static void stream_status_from_format(marvin_session_t *s)
{
    const marvin_stream_fmt_t *f = &s->fmtw.cur;
    if (f->kind == 0)
        return;
    s->stream_kind = f->kind;
    if (f->kind == MARVIN_KIND_DV) {
        if (f->pal >= 0) {
            s->detected_std = f->pal ? MARVIN_STD_PAL : MARVIN_STD_NTSC;
            s->is_60hz = !f->pal;
            s->width = 720;
            s->height = f->pal ? 576 : 480;
        }
        s->dar_num = f->wide > 0 ? 16 : 4;
        s->dar_den = f->wide > 0 ? 9 : 3;
        return;
    }
    /* HDV: the format, as the stream says it (open_sink_for_scene() hands it to the sinks) */
    if (f->width > 0 && f->height > 0) {
        s->hdv_seq_w = f->width;
        s->hdv_seq_h = f->height;
    }
    if (f->fps_num > 0 && f->fps_den > 0) {
        /* a capture that starts mid-GOP has set the scene detector up with the default rate before
         * the first sequence header said which one it is */
        if (s->hdv_fps_num != f->fps_num || s->hdv_fps_den != f->fps_den)
            s->scene_det_ready = 0;
        s->hdv_fps_num = f->fps_num;
        s->hdv_fps_den = f->fps_den;
        /* (the deck's TIME CODE counts by it, among others: a camera plays tapes of either rate, and what it says when stopped tells
         * nothing about the tape: HDR-HC1E, 2026-12-31) */
        s->is_60hz = f->fps_den == 1001;
    }
    s->hdv_seqext_seen = f->progressive >= 0;
    s->hdv_progressive = f->progressive > 0;
    s->width = s->hdv_seq_w ? s->hdv_seq_w : 1440;
    s->height = s->hdv_seq_h ? s->hdv_seq_h : 1080;
    s->dar_num = s->hdv_dar_num ? s->hdv_dar_num : 16;
    s->dar_den = s->hdv_dar_num ? s->hdv_dar_den : 9;
    s->detected_std = MARVIN_STD_AUTO; /* HDV: not from the SAA7113, leave detected_std unset */
}

/* What the open file holds once the units on their way to it are in: what its sink wrote, the
 * writer's queue, and the units held back (marvin_holdback.h) or by a pending scene split
 * (marvin_split.h), which go to it first when a hard cut comes. An estimate on the high side (an
 * encoding sink writes less than it is given). Caller holds the lock. */
static uint64_t file_bytes_due(marvin_session_t *s)
{
    uint64_t n = 0;
    if (s->sink && s->sink->get_status) {
        marvin_sink_status_t sst;
        memset(&sst, 0, sizeof(sst));
        s->sink->get_status(s->sink, &sst);
        n = sst.bytes_written + sst.bytes_queued;
    }
    if (s->writer) {
        marvin_writer_stats_t wst;
        marvin_writer_get_stats(s->writer, &wst);
        n += wst.backlog_bytes;
    }
    return n + s->hold.bytes + s->split.pend_bytes;
}

/* How big a file of format fmt may grow on a drive whose files cannot pass limit (FAT32). HDV MOV
 * / MKV hold up to MARVIN_HDVMUX_QUEUE_MAX of their own that only reach the file later, at the
 * latest when it is closed, and write their index then: their margin covers all of it. */
static uint64_t file_cap_for(uint64_t limit, marvin_format_t fmt)
{
    int queued = marvin_fmt_hdv_repairs(fmt);
    return marvin_stop_file_cap_queued(limit, queued ? MARVIN_HDVMUX_QUEUE_MAX : 0);
}

/* The new file of a size cut begins here (marvin_holdback_cut()): the open file is full for its
 * drive (FAT32), so it is finished and the capture goes on in the next one, numbered as after a
 * format change ("name-0002" after "name"). The format stays; an HDV file starts with the PAT and
 * PMT, then the cut picture, which opens a GOP. Caller holds the lock. */
static void size_cut_begin(void *user, long index)
{
    marvin_session_t *s = user;
    (void)index;
    hand_over_file(s);
    s->scene_index++;
    if (!scene_split_on(s))
        s->fmt_numbered = 1;
    s->open_fail_defer = 1;
    open_sink_for_scene(s);
    s->open_fail_defer = 0;
    if (s->sink && s->file_kind == MARVIN_KIND_HDV)
        hdv_emit_psi(s);
}

/* The scene record of the unit idx to the detector, and a cut it confirms. Caller holds the lock. */
static void scene_feed(marvin_session_t *s, const marvin_scene_record_t *rec_in, long idx)
{
    marvin_scene_record_t rec = *rec_in;  /* the caller's copy stays as it was */
    rec.frame_index = idx;
    long cut_idx = 0;
    if (!marvin_scene_feed(&s->scene_det, &rec, &cut_idx))
        return;
    if (marvin_fmtwatch_pending(&s->fmtw, NULL)) {
        /* a format change may be confirmed at about the same unit (a new recording
         * often brings both): it is the harder cut, so this one waits for it */
        s->scene_cut_deferred = 1;
        s->scene_cut_at = cut_idx;
    } else {
        scene_cut(s, cut_idx);
    }
}

/* So many pictures after the one that opens a GOP its AUX-V pack must have come: it is sent 3 to 4 frames
 * before the picture is decoded, which is a while after the picture began to arrive (a Canon: 1 to 6
 * pictures). The next GOP ends the wait too. */
#define AUXV_WAIT_PICTURES 14

/* HDV: the record of the picture that opens a GOP waits for its AUX-V pack (the units from it on are held
 * meanwhile, capture_unit()), which adds the tape's timecode, recording date and rec start mark. The
 * GOP header's timecode counts only while AUX-V has shown none. Caller holds the lock. */
static void scene_feed_hdv(marvin_session_t *s, const uint8_t *data, size_t len, const marvin_scene_record_t *rec, long idx)
{
    hdv_auxv_feed(&s->auxv, data, len / HDV_TS_PACKET_SIZE, s->hdv_aux_pid);
    int opens = rec->tc_valid || rec->ts_valid;
    for (int last = opens;; last = 0) {
        /* first the GOP before, whose time is up, then this one */
        if (s->auxv_wait) {
            marvin_scene_record_t r = s->auxv_rec;
            const hdv_auxv_t *a = r.ts_valid ? hdv_auxv_find(&s->auxv, r.ts) : NULL;
            if (a || last || !s->auxv.n || idx - s->auxv_idx >= AUXV_WAIT_PICTURES) {
                if (a && a->tc_valid) {
                    s->auxv_tc = HDV_AUXV_GONE_GOPS;
                    r.tc_valid = 1;
                    r.tc_hour = a->hours; r.tc_minute = a->minutes;
                    r.tc_second = a->seconds; r.tc_frame = a->frames;
                    r.tc_drop_frame = a->drop_frame;
                    r.tc_source = 1;
                } else if (s->auxv_tc > 0) {
                    s->auxv_tc--;
                    r.tc_valid = 0;     /* its pack was lost: the timecode says nothing here */
                }
                if (a) {
                    r.date_valid = a->date_valid;
                    r.date_day = a->day; r.date_month = a->month; r.date_year = a->year;
                    r.time_valid = a->time_valid;
                    r.time_hour = a->hour; r.time_minute = a->minute; r.time_second = a->second;
                    r.rec_start_valid = 1;
                    r.rec_start = a->rec_start;
                }
                s->auxv_wait = 0;
                scene_feed(s, &r, s->auxv_idx);
            }
        }
        if (!opens)
            return;
        opens = 0;
        s->auxv_wait = 1;
        s->auxv_rec = *rec;
        s->auxv_idx = idx;
    }
}

/* A DV / HDV unit during a capture: held (marvin_holdback.h) while a format change or a scene
 * cut may still be back-dated to it, then on to the file (commit_unit_fi()). fmt_res and
 * old/fmt_start: what the format watcher said about this unit; rec: its scene record (NULL:
 * none, e.g. an unreadable DV frame). Caller holds the lock. */
static void capture_unit(marvin_session_t *s, const uint8_t *data, size_t len, marvin_kind_t kind, long idx,
                         unsigned flags, marvin_fmtwatch_result_t fmt_res, const marvin_stream_fmt_t *old,
                         long fmt_start, const marvin_scene_record_t *rec_in)
{
    /* A drive whose files have a size limit (FAT32: 4 GiB): the file goes on in a new one, at
     * this unit if a file may start with it and the open file would otherwise grow past
     * marvin_stop_file_cap() before the next such unit, one DV frame or HDV GOP on (as long as the
     * last one was). Not while a format change is pending: its cut comes first (the margin
     * under the limit covers the wait). Never a pipe (file_limit 0). */
    if (flags & MARVIN_HOLD_CUT_OK) {
        s->cut_last_run = s->cut_run_bytes;
        s->cut_run_bytes = 0;
    }
    s->cut_run_bytes += len;
    uint64_t ahead = s->cut_last_run > len ? s->cut_last_run : len;
    int size_cut = s->file_limit && (flags & MARVIN_HOLD_CUT_OK) && kind == s->file_kind &&
                   (s->split.file_units > 0 || s->hold.count > 0) && fmt_res == MARVIN_FMTWATCH_SAME &&
                   !marvin_fmtwatch_pending(&s->fmtw, NULL) &&
                   file_bytes_due(s) + ahead > file_cap_for(s->file_limit, s->active_format);

    if (!hdv_gate_now(s, data, len))
        hold_push(s, data, len, idx, flags);

    if (size_cut) {
        marvin_logf(MARVIN_LOG_INFO, "session: %s is %.0f MB, near the drive's file size limit: "
                               "going on in a new file\n", s->current_file, file_bytes_due(s) / 1e6);
        split_ensure(s);
        marvin_split_cancel(&s->split); /* a pending scene split's units stay in the open file */
        marvin_holdback_cut(&s->hold, idx, size_cut_begin, s);
    }

    /* a confirmed format change: a new file from its first unit on, or the end of a pipe */
    if (fmt_res == MARVIN_FMTWATCH_CHANGED)
        capture_format_change(s, old, fmt_start);

    /* scene split, on the units of the open file's kind */
    int scene = scene_split_on(s) && rec_in && kind == s->file_kind && s->sink;
    if (scene) {
        if (!s->scene_det_ready) {
            marvin_scene_config_t cfg;
            if (kind == MARVIN_KIND_HDV) {
                int fn, fd;
                hdv_frame_rate(s, &fn, &fd); /* the GOP timecode counts pictures at this rate */
                marvin_scene_config_hdv(&cfg, (double)fn / fd);
            } else {
                marvin_scene_config_defaults(&cfg, s->is_60hz ? 29.97 : 25.0);
            }
            marvin_scene_init(&s->scene_det, &cfg);
            s->auxv_wait = 0;
            s->opts_scene_split_window = marvin_scene_debounce_window(&s->scene_det);
            s->scene_det_ready = 1;
        }
        if (kind == MARVIN_KIND_HDV)
            scene_feed_hdv(s, data, len, rec_in, idx);
        else
            scene_feed(s, rec_in, idx);
    }
    if (s->scene_cut_deferred && !marvin_fmtwatch_pending(&s->fmtw, NULL)) {
        /* the format change it waited for was not confirmed (or changes no file) */
        s->scene_cut_deferred = 0;
        scene_cut(s, s->scene_cut_at);
    }

    /* release what no pending cut can land on any more */
    long keep_from = idx + 1, st;
    if (marvin_fmtwatch_hold_from(&s->fmtw, &st) && st < keep_from)
        keep_from = st;
    if (s->scene_cut_deferred && s->scene_cut_at < keep_from)
        keep_from = s->scene_cut_at;
    if (scene && s->scene_det_ready) {
        /* hold from a pending break's first unit (HDV: it can span a few hundred pictures,
         * the detector debounces over GOPs) */
        if (marvin_scene_pending(&s->scene_det, &st) && st < keep_from)
            keep_from = st;
        if (s->auxv_wait && s->auxv_idx < keep_from)
            keep_from = s->auxv_idx;
        /* DV: and the last debounce_frames + 1 frames, as the detector confirms within
         * debounce_frames records, each a frame */
        if (kind == MARVIN_KIND_DV && idx - (long)s->opts_scene_split_window < keep_from)
            keep_from = idx - (long)s->opts_scene_split_window;
    }
    marvin_holdback_release_before(&s->hold, keep_from);
}

/* Data lost in transit (marvin_dvunits_out_t.on_loss): the blocks, and the whole frames that never
 * reached dv_on_unit(), which are dropped ones. A DV frame that lost only some of its blocks comes
 * out zero-padded and dv_error.c counts it as a frame with error. An HDV picture has no such
 * padding: the next picture to arrive is the one the hole fell into (the reassembler reports the
 * hole before it hands that picture on), so it is marked as damaged (hdv_loss_pending). The block
 * count itself is a diagnostic (lost_blocks): the DBC is modulo 256 and frames are what count. */
static void dv_on_loss(unsigned long blocks, unsigned long frames, void *user)
{
    dv_ctx_t *ctx = user;
    marvin_session_t *s = ctx->s;
    marvin_session_lock(s);
    if (s->finishing) {
        marvin_session_unlock(s);
        return;
    }
    if (slow_on(s) && s->slow_speed > 0 && s->slow_speed < 0.75 && frames) {
        /* every tape frame comes several times: as long as one copy arrives it is not lost (with
         * slowed sound dv_slow.h marks its audio) */
        unsigned long whole = (unsigned long)(frames * s->slow_speed);
        marvin_logf(MARVIN_LOG_INFO, "session: slow motion: %lu cop%s of frames lost in transit after %s, %lu "
                    "tape frame(s)\n", frames, frames == 1 ? "y" : "ies",
                    s->timecode[0] ? s->timecode : "the last frame", whole);
        frames = whole;
        marvin_session_unlock(s);
        if (whole)
            slow_flush(ctx, 0);     /* what came before the hole goes before it */
        marvin_session_lock(s);
    }
    if (counting(s))
        s->lost_blocks += blocks;
    if (frames && s->retry && retry_routes(s) && marvin_retry_busy(s->retry)) {
        /* While a retry winds back or re-reads, what the deck sends is a search picture or a
         * second read of frames the file already has (held): a frame lost now is not missing
         * from the file. */
        if (s->drop_lines < DROP_LOG_MAX) {
            s->drop_lines++;
            marvin_logf(MARVIN_LOG_INFO, "session: %lu frame(s) lost in transit during a retry wind or "
                        "re-read (after %s, %lu DIF block(s)): not counted as dropped, the retry says "
                        "what is missing in the end\n", frames,
                        s->timecode[0] ? s->timecode : "the last frame", blocks);
        }
        marvin_retry_lost(s->retry, frames);  /* (it may find that the deck did not wind: then they are missing) */
        if (blocks)
            s->hdv_loss_pending = 1;
        marvin_session_unlock(s);
        return;
    }
    if (frames && s->sink && s->playdir.dropping) {
        /* the deck rewinds / searches / stands still on its own: nothing of it goes to the file */
        marvin_session_unlock(s);
        return;
    }
    if (frames && s->sink && s->frames == 0) {
        /* Before the capture's first frame: the deck locking on after PLAY. The file starts with
         * the first frame that came, so nothing is missing from it. */
        marvin_logf(MARVIN_LOG_INFO, "session: %lu frame(s) lost in transit before the capture's first "
                    "frame (the deck starting to play): not counted as dropped\n", frames);
        marvin_session_unlock(s);
        return;
    }
    count_lost_frames(s, frames);
    if (frames) {
        char where[40], d[64];
        snprintf(where, sizeof(where), "after %s", s->timecode[0] ? s->timecode : "the last frame");
        snprintf(d, sizeof(d), "%s, %lu DIF block(s) missing",
                 ctx->unit_kind == MARVIN_KIND_HDV ? "HDV" : "DV", blocks);
        log_drop(s, MARVIN_DROP_TRANSIT, frames, where, d);
    }
    if (blocks)
        s->hdv_loss_pending = 1;
    /* a re-read can fill the hole (a lost DV frame, counted dropped above until then) */
    if (s->retry && frames && counting(s))
        marvin_retry_lost(s->retry, frames);
    marvin_session_unlock(s);
}

/* A unit goes into the capture: format watch, counters, the file. begin: the unit that made the
 * stream kind known (it opens the capture, whose counters restart before it is counted).
 * Caller holds the lock. */
/* Muted sound (marvin_mute.h) shows only once it is over: its frames, counted already, become audio errors then. */
static void count_mutes(marvin_session_t *s, const unit_meta_t *m, const char *where)
{
    if (!counting(s) || m->uc.unparsed)
        return;
    mute_unit_t *u = &s->mute_u[s->mute.units % MARVIN_MUTE_UNITS];
    u->err = m->uc.err != 0;
    u->err_a = m->uc.err_a != 0;
    u->clip = s->clip_no;
    u->at_s = s->captured_s;
    snprintf(u->where, sizeof(u->where), "%s", where);
    marvin_mute_feed(&s->mute, &m->mu);
    marvin_mute_run_t run;
    while (marvin_mute_next(&s->mute, &run)) {
        unsigned n = 0;
        for (int64_t k = run.first; k <= run.last; k++) {
            u = &s->mute_u[k % MARVIN_MUTE_UNITS];
            const int in_clip = u->clip == s->clip_no;
            if (!u->err) {
                s->frames_error++;
                s->clip_frames_error += in_clip;
                s->errwin_e[s->errwin_head]++;
            }
            if (!u->err_a) {
                s->frames_error_a++;
                s->clip_frames_error_a += in_clip;
                s->errwin_ea[s->errwin_head]++;
                n++;
            }
            u->err = u->err_a = 1;
        }
        if (n && s->sink && s->err_lines < DROP_LOG_MAX) {
            s->err_lines++;
            u = &s->mute_u[run.first % MARVIN_MUTE_UNITS];
            marvin_logf(MARVIN_LOG_INFO, "session: the sound is muted for %.2f s, %.1f s into the capture%s%s%s: %u frame(s) more with an audio error\n",
                        run.ms / 1000.0, u->at_s, u->where[0] ? " (" : "", u->where, u->where[0] ? ")" : "", n);
        }
    }
}

static void unit_commit(marvin_session_t *s, const uint8_t *data, size_t len, const unit_meta_t *m,
                        int begin)
{
    long idx = s->unit_seq++;
    /* The format, with its cool-down: a different value counts only once it persists
     * (marvin_fmtwatch.h); the status (and the next file) shows the confirmed one. */
    long fmt_start = idx;
    marvin_stream_fmt_t old_fmt;
    marvin_fmtwatch_result_t fr = marvin_fmtwatch_feed(&s->fmtw, &m->obs, idx, &fmt_start, &old_fmt);
    if (m->kind == MARVIN_KIND_HDV && marvin_stream_fmt_agrees(&s->fmtw.cur, &m->obs)) {
        /* aspect and field order of the confirmed format's pictures */
        if (m->dar_num > 0) {
            s->hdv_dar_num = m->dar_num;
            s->hdv_dar_den = m->dar_den;
        }
        if (m->bff >= 0)
            s->hdv_bff = m->bff;
    }
    stream_status_from_format(s);
    if (fr == MARVIN_FMTWATCH_CHANGED) {
        char a[96], b[96];
        marvin_stream_fmt_describe(&old_fmt, a, sizeof(a));
        marvin_stream_fmt_describe(&s->fmtw.cur, b, sizeof(b));
        marvin_logf(MARVIN_LOG_INFO, "session: the input changed from %s to %s\n", a, b);
    }

    /* The unit that makes the stream kind known opens the file, and is its first unit:
     * the capture's counters restart there, so this unit is counted after them. */
    if (begin)
        maybe_begin_capture(s, s->dev.camera_node);
    /* the unit's own timecode for a log line about it (with retry it is committed after the
     * tape moved on, so s->timecode is not its) */
    char where[40] = "";
    if (m->have_rec && m->rec.tc_valid) {
        char tc[16];
        marvin_deck_format_timecode(tc, sizeof(tc), m->rec.tc_hour, m->rec.tc_minute,
                                    m->rec.tc_second, m->rec.tc_frame, m->rec.tc_drop_frame,
                                    tc_ntsc_rate(s));
        snprintf(where, sizeof(where), "at %s", tc);
    }
    apply_unit_counts(s, &m->uc, where);
    count_mutes(s, m, where);

    if (s->sink)
        capture_unit(s, data, len, m->kind, idx, m->flags, fr, &old_fmt, fmt_start,
                     m->have_rec ? &m->rec : NULL);
    if (fr != MARVIN_FMTWATCH_SAME)
        marvin_session_push_event(s, MARVIN_EVT_INPUT_FORMAT, 0, NULL);
}

/* Half of a DV frame's picture or more is damaged. */
static int dv_mostly_bad(const dv_frame_errors_t *e)
{
    return !e->reencoded && (e->video_err + e->video_concealed + e->missing_blocks) * 2 >= e->video_blocks + e->missing_blocks;
}

/* A DV frame's scene record. In a dropout (half of the picture or more damaged) a deck sends old or made up timecodes and
 * dates: they say nothing, or every dropout would be a new scene. */
static void scene_rec_dv(marvin_scene_record_t *rec, const dv_frame_info_t *info, const dv_frame_errors_t *e)
{
    memset(rec, 0, sizeof(*rec));
    if (dv_mostly_bad(e))
        return;
    if (info->timecode.valid) {
        rec->tc_valid = 1;
        rec->tc_hour = info->timecode.hour; rec->tc_minute = info->timecode.minute;
        rec->tc_second = info->timecode.second; rec->tc_frame = info->timecode.frame;
        rec->tc_drop_frame = info->timecode.drop_frame;
    }
    if (info->rec_date.valid) {
        rec->date_valid = 1;
        rec->date_day = info->rec_date.day; rec->date_month = info->rec_date.month;
        rec->date_year = info->rec_date.year;
    }
    if (info->rec_time.valid) {
        rec->time_valid = 1;
        rec->time_hour = info->rec_time.hour; rec->time_minute = info->rec_time.minute;
        rec->time_second = info->rec_time.second;
    }
    rec->rec_start_valid = info->rec_start_valid;
    rec->rec_start = info->rec_start;
}

/* The retry engine lets a unit go (marvin_retry_release_fn): into the capture. Under the lock. */
static void retry_release(void *user, uint8_t *data, size_t len, const void *meta, unsigned read,
                          int mended)
{
    marvin_session_t *s = user;
    unit_meta_t m = *(const unit_meta_t *)meta;
    if (m.kind == MARVIN_KIND_HDV) {
        /* where two reads join, the continuity counters go on as one stream */
        if (s->retry_cc)
            marvin_retry_cc_fix_apply(s->retry_cc, data, len / HDV_TS_PACKET_SIZE, read);
        hdv_psi_scan(&s->hdv_psi_out, data, len / HDV_TS_PACKET_SIZE);
    }
    if (s->rescue) {
        if (fwrite(data, 1, len, s->rescue) != len)
            s->rescue_failed = 1;
        else if (!m.aux)
            s->rescue_units++;
        return;
    }
    if (m.kind == MARVIN_KIND_HDV) {
        if (m.aux) {
            if (s->sink && !hdv_gate_now(s, data, len))
                hold_push(s, data, len, s->unit_seq, 0);
            return;
        }
    } else if (mended) {
        /* the frame is another than the one that arrived: its statistics anew */
        dv_frame_errors_t derr;
        if (dv_error_analyze(data, len, &derr) == 0) {
            unit_counts_dv(&m.uc, &derr);
            marvin_mute_dv(&m.mu, data, len);
            dv_frame_info_t info;
            if (m.have_rec && dv_subcode_parse_frame(data, len, &info) == 0)
                scene_rec_dv(&m.rec, &info, &derr);     /* and its timecode */
        }
    }
    if (mended == 2 && m.kind == MARVIN_KIND_DV && counting(s)) {
        /* counted as lost when the first read missed it; it is in the file after all */
        /* only a frame this capture counted as lost: the hole may have been seen before the file
         * opened or during a retry's own wind, where nothing was counted */
        int counted = s->frames_dropped > 0 && s->drops.mended < s->drops.n[MARVIN_DROP_TRANSIT];
        if (counted) {
            s->frames_dropped--;
            if (s->clip_frames_dropped) s->clip_frames_dropped--;
            s->drops.mended++;
        }
        if (counted && s->drop_lines < DROP_LOG_MAX) {
            s->drop_lines++;
            char tc[16] = "";
            if (m.have_rec && m.rec.tc_valid)
                marvin_deck_format_timecode(tc, sizeof(tc), m.rec.tc_hour, m.rec.tc_minute,
                                            m.rec.tc_second, m.rec.tc_frame, m.rec.tc_drop_frame,
                                            tc_ntsc_rate(s));
            marvin_logf(MARVIN_LOG_INFO, "session: retry re-read a DV frame lost in transit%s%s: it is in "
                        "the file after all, no longer dropped\n", tc[0] ? " at " : "", tc);
        }
    }
    unit_commit(s, data, len, &m, 0);
}

/* About 5 s of HDV: well below what sink_hdvmux.c fails at (6 s of frames waiting for a repair, 64 MB for the check). */
#define RETRY_SINK_MAX ((size_t)16 << 20)

/* The most the retry engine lets go at once: 14 DV frames for each one that arrives */
#define RETRY_PIECE_BYTES ((size_t)2 << 20)

/* How much the retry engine may let go now: the writer queue must not overflow when a held
 * section of up to minutes of tape goes at once. Caller holds the lock. */
static void retry_budget(marvin_session_t *s)
{
    if (!s->retry)
        return;
    size_t room = SIZE_MAX;
    if (s->writer) {
        /* a piece at a time: every frame let go is looked at again on this thread */
        const size_t front = marvin_retry_front_bytes(s->retry);
        const size_t piece = front > RETRY_PIECE_BYTES ? front : RETRY_PIECE_BYTES;
        marvin_writer_stats_t wst;
        marvin_writer_get_stats(s->writer, &wst);
        /* and what the sink has taken but not written yet: HDV to MOV / MKV decodes every picture to check it, slower than
         * the writer hands them over, and fails when it falls too far behind (sink_hdvmux.c) */
        marvin_sink_status_t sst;
        memset(&sst, 0, sizeof(sst));
        if (s->sink && s->sink->get_status)
            s->sink->get_status(s->sink, &sst);
        const size_t sink_room = sst.bytes_queued >= RETRY_SINK_MAX ? 0 : RETRY_SINK_MAX - (size_t)sst.bytes_queued;
        /* a quarter of the queue: a full queue ends the capture (DISK_SLOW) */
        const size_t full = s->writer_cap ? s->writer_cap : MARVIN_WRITER_DEFAULT_CAPACITY;
        const size_t cap = full / 4;
        room = wst.backlog_bytes >= cap ? 0 : cap - (size_t)wst.backlog_bytes;
        /* an empty queue takes even a unit bigger than a quarter of it (an HDV GOP into a small
         * queue), or such a unit would never go */
        if (wst.backlog_bytes == 0 && room < full / 2)
            room = full / 2;
        if (room > sink_room)
            room = sink_room;
        if (room > piece)
            room = piece;
    }
    marvin_retry_set_release_budget(s->retry, room);
}

/* Units go through the retry engine: a capture with retry is writing. */
static int retry_routes(const marvin_session_t *s)
{
    return s->retry && s->sink && s->capture_began;
}

/* n frames were dropped for `cause` (already in frames_dropped, the caller counted them): counts
 * them by cause and, while a file is open, logs a warning with what happened, where (where: "at
 * <timecode>" / "after <timecode>", NULL or "" for the tape's current one), the file, and what is
 * likely wrong. At most DROP_LOG_MAX lines per capture; the summary at its end
 * (capture_report_end()) counts them all. Caller holds the lock. */
static void log_drop(marvin_session_t *s, marvin_drop_cause_t cause, uint64_t n, const char *where,
                     const char *detail)
{
    if (n == 0 || !counting(s))
        return;
    s->drops.n[cause] += n;
    if (!s->sink || s->drop_lines >= DROP_LOG_MAX)
        return;    /* not capturing (the preview's totals): not logged */
    if (++s->drop_lines == DROP_LOG_MAX) {
        marvin_logf(MARVIN_LOG_WARN, "session: more frames dropped; no more lines about them in this "
                    "capture, the summary at its end counts them all\n");
        return;
    }
    char here[40];
    if (!where || !where[0]) {
        snprintf(here, sizeof(here), "at %s", s->timecode[0] ? s->timecode : "an unknown timecode");
        where = here;
    }
    const char *file = s->current_file;
    for (const char *p = s->current_file; *p; p++)
        if (*p == '/' || *p == '\\')
            file = p + 1;
    const char *retry = "";
    if (cause == MARVIN_DROP_TRANSIT)
        retry = retry_routes(s)
                    ? " Retry re-reads it, unless it is within the ignored seconds at a recording's "
                      "start, end or a scene change."
                    : " Retry of bad sections can re-read such places.";
    marvin_logf(MARVIN_LOG_WARN, "session: %llu frame(s) dropped, %s%s%s%s %s%s%s. %s%s\n",
                (unsigned long long)n, marvin_drop_cause_text(cause), detail ? " (" : "",
                detail ? detail : "", detail ? ")" : "", where, file[0] ? " in " : "", file,
                marvin_drop_hint(cause, s->dv_prev_tape_err), retry);
}

/* A DV frame to the preview, the meters and the monitor. Caller holds the lock.
 * Audio (see dv_audio.h for what this is/isn't bit-exact to): cheap enough to run inline, right
 * here on whatever thread dv_on_unit() is called from (the USB read loop, or a replay thread) --
 * no queue/thread of its own needed, unlike HDV's mp2 decode below. Only pair 1 (CH1/CH2) feeds
 * the monitor. */
static void dv_show(marvin_session_t *s, const uint8_t *data, size_t len, int is_pal)
{
    marvin_previewer_push_dv(s->preview, data, len, is_pal);
    dv_audio_pcm_t apcm;
    if (dv_audio_extract(data, len, &apcm) != 0 || !apcm.valid || apcm.pair1_samples <= 0) {
        monitor_push_locked(s, NULL, is_pal ? 1920 : 1602); /* the frame's time, silent */
        return;
    }
    if (apcm.sample_rate == 48000 || apcm.sample_rate <= 0) {
        feed_audio_locked(s, apcm.pair1, (unsigned)apcm.pair1_samples);
        return;
    }
    int16_t rs_out[DV_AUDIO_MAX_PAIR_SAMPLES * 2];
    size_t n = marvin_resample_s16_stereo(&s->dv_audio_rs, apcm.pair1, (size_t)apcm.pair1_samples,
                                          apcm.sample_rate, rs_out, sizeof(rs_out) / sizeof(rs_out[0]) / 2,
                                          48000);
    if (n)
        feed_audio_locked(s, rs_out, (unsigned)n);
}

static void deck_play(marvin_session_t *s, uint16_t node, int slow);

/* Test seam MARVIN_TEST_RETRY_DAMAGE="FROM-TO[,FROM-TO...]" (seconds of the capture): the pictures in there count as damaged by a
 * loss in transit when they are first read, so a retry can be tried on a deck with a clean HDV tape. */
static int test_damage(uint64_t unit, double fps)
{
    const char *v = getenv("MARVIN_TEST_RETRY_DAMAGE");
    const double t = fps > 1 ? (double)unit / fps : 0;
    while (v && v[0]) {
        double a = 0, b = 0;
        if (sscanf(v, "%lf-%lf", &a, &b) == 2 && t >= a && t < b)
            return 1;
        v = strchr(v, ',');
        v = v ? v + 1 : NULL;
    }
    return 0;
}

_Static_assert(MARVIN_RETRY_SLOW_MODES == MARVIN_SLOWTRY_MODES, "the same slow modes");
_Static_assert((int)MARVIN_RETRY_PHASE_FORWARDING == (int)MARVIN_RETRY_FORWARDING &&
               (int)MARVIN_RETRY_PHASE_REREADING == (int)MARVIN_RETRY_REREADING, "the same phases");

static void dv_unit_arrived(marvin_dvunits_fmt_t fmt, const uint8_t *data, size_t len, void *user)
{
    dv_ctx_t *ctx = user;
    marvin_session_t *s = ctx->s;

    marvin_session_lock(s);
    if (s->finishing) {     /* the capture has ended (finish_file()) */
        marvin_session_unlock(s);
        return;
    }
    marvin_kind_t kind = fmt == MARVIN_DVUNITS_FMT_HDV ? MARVIN_KIND_HDV : MARVIN_KIND_DV;
    int kind_newly_known = !s->stream_kind_known;
    int signal_back = !s->signal;
    s->stream_kind_known = 1;
    s->signal = 1;
    if (kind != ctx->unit_kind) {
        /* the first unit, or DV <-> HDV: the per-stream tracking starts afresh */
        ctx->unit_kind = kind;
        ctx->hdv_map_init = 0;
        s->hdv_err_reset = 1;
        s->hdv_tc_live = 0;
        s->hdv_loss_pending = 0;
        marvin_tapespeed_reset(&s->tapespeed);
        marvin_mute_reset(&s->mute);
        memset(&ctx->mute_hdv, 0, sizeof(ctx->mute_hdv));
    }
    if (!retry_routes(s) && marvin_session_now() - s->last_data_s > 1.0)
        marvin_mute_reset(&s->mute);    /* (a rewind, a pause; with retry what goes to the file is one stream) */
    /* data lost since the previous unit: an HDV picture is damaged by it (dv_on_loss()); a DV
     * frame shows it itself (zero-padded blocks) */
    int hdv_loss = s->hdv_loss_pending;
    s->hdv_loss_pending = 0;
    marvin_stream_fmt_t obs;       /* what this unit says about the format */
    marvin_stream_fmt_init(&obs, kind);
    unsigned flags = 0;            /* MARVIN_HOLD_CUT_OK: a file may start with it */
    marvin_scene_record_t rec;
    memset(&rec, 0, sizeof(rec));
    int have_rec = 0;
    unit_counts_t uc;
    memset(&uc, 0, sizeof(uc));
    int hdv_dar_num = 0, hdv_dar_den = 0, hdv_bff = -1; /* this picture's, if it says */
    marvin_retry_unit_t ru;       /* what the retry engine needs (retry_routes()) */
    memset(&ru, 0, sizeof(ru));
    ru.fps = 25;
    if (ctx->slow_out)
        ru.sound = s->slow.sound == DV_SLOW_SOUND_TAPE ? MARVIN_RETRY_SOUND_TAPE
                 : s->slow.sound == DV_SLOW_SOUND_LATE ? MARVIN_RETRY_SOUND_LATE : MARVIN_RETRY_SOUND_UNSURE;

    if (kind == MARVIN_KIND_DV) {
        dv_frame_info_t info;
        if (dv_subcode_parse_frame(data, len, &info) == 0) {
            int is_pal = info.dsf_valid ? info.is_pal : (info.sequence_count == DV_SEQ_COUNT_PAL);
            obs.pal = is_pal;
            const int speed_was = s->tapespeed.kind;
            if (marvin_tapespeed_feed(&s->tapespeed, info.atn_valid, info.atn, is_pal) != speed_was)
                marvin_logf(MARVIN_LOG_INFO, "session: the tape was recorded in %s\n", marvin_tapespeed_name(s->tapespeed.kind));
            if (marvin_tapesys_feed(&s->tapesys, &info)) {
                /* the GUIs show a session's warning in their message bar; capturing goes on */
                marvin_logf(MARVIN_LOG_INFO, "session: %s tape in %s camera\n", is_pal ? "NTSC" : "PAL",
                            is_pal ? "a PAL" : "an NTSC");
                marvin_session_push_event(s, MARVIN_EVT_LOG, (int32_t)MARVIN_LOG_WARN, marvin_tapesys_text(is_pal));
            }
            if (info.aspect.valid)
                obs.wide = info.aspect.is_16_9 ? 1 : 0;
            if (info.audio.valid && info.audio.sample_rate > 0) {
                obs.audio_rate = info.audio.sample_rate;
                obs.audio_channels = info.audio.channels;
                obs.audio_bits = info.audio.bits;
            }
            flags = MARVIN_HOLD_CUT_OK;
            ru.fps = is_pal ? 25.0 : 30000.0 / 1001.0;
            if (info.timecode.valid) {
                ru.key_valid = 1;
                ru.key = marvin_retry_tc_frames(info.timecode.hour, info.timecode.minute,
                                                info.timecode.second, info.timecode.frame, ru.fps);
            }
            if (info.rec_date.valid && info.rec_time.valid) {
                /* a jump of it is a scene change for the retry engine's ignore setting */
                ru.clock_valid = 1;
                ru.clock = marvin_retry_clock_s(info.rec_date.year, info.rec_date.month,
                                                info.rec_date.day, info.rec_time.hour,
                                                info.rec_time.minute, info.rec_time.second);
            }
            if (info.timecode.valid)
                marvin_deck_format_timecode(s->timecode, sizeof(s->timecode), info.timecode.hour,
                                            info.timecode.minute, info.timecode.second,
                                            info.timecode.frame, info.timecode.drop_frame,
                                            tc_ntsc_rate(s));
            if (info.rec_date.valid && info.rec_time.valid)
                snprintf(s->rec_datetime, sizeof(s->rec_datetime), "%04d-%02d-%02d %02d:%02d:%02d",
                         info.rec_date.year, info.rec_date.month, info.rec_date.day,
                         info.rec_time.hour, info.rec_time.minute, info.rec_time.second);
            dv_frame_errors_t derr;
            if (dv_error_analyze(data, len, &derr) != 0)
                memset(&derr, 0, sizeof(derr));
            unit_counts_dv(&uc, &derr);
            if (ru.sound == MARVIN_RETRY_SOUND_TAPE)
                marvin_mute_dv(&ru.mu, data, len);
            ru.mu.clock_valid = ru.clock_valid && !dv_mostly_bad(&derr);
            ru.mu.clock = ru.clock;

            if (!ctx->slow_out)
                dv_show(s, data, len, is_pal);

            /* the scene record (scene split, capture_unit()) */
            have_rec = 1;
            scene_rec_dv(&rec, &info, &derr);
        } else {
            /* not 10 or 12 whole sequences (a bogus resync): says nothing about the format;
             * the sink counts it as damaged and drops it */
            uc.unparsed = 1;
        }
    } else { /* HDV */
        if (s->slow_play_sent && s->dev.camera_node) {
            /* the slow PLAY went out before the tape said it is HDV */
            marvin_logf(MARVIN_LOG_INFO, "session: HDV: no slow motion, playing at normal speed\n");
            deck_play(s, s->dev.camera_node, 0);
        }
        if (!ctx->hdv_map_init) {
            memset(&ctx->hdv_map, 0, sizeof(ctx->hdv_map));
            ctx->hdv_map.pmt_pid = -1; ctx->hdv_map.video_pid = -1;
            ctx->hdv_map.aux_pid = -1; ctx->hdv_map.audio_pid = -1;
            ctx->hdv_map_init = 1;
        }
        hdv_pid_map_t *map_p = &ctx->hdv_map;
        int pic_pid = hdv_picture_pid(data, len);
        if (pic_pid > 0 && map_p->video_pid > 0 && pic_pid != map_p->video_pid) {
            /* the reassembler follows a new video PID (its gate opened again on it): so does
             * the map, from the latest PAT/PMT */
            memset(map_p, 0, sizeof(*map_p));
            map_p->pmt_pid = -1; map_p->video_pid = -1; map_p->aux_pid = -1; map_p->audio_pid = -1;
        }
        if (map_p->video_pid < 0) {
            /* The reassembler hands the PAT/PMT it has seen to the file only (dv_write_cb(),
             * which keeps them in hdv_psi), not in a picture: start from them, or the first
             * pictures (before the next PAT/PMT rides in one) go without a video PID: no
             * format, preview or error stats. */
            if (s->hdv_psi.pat_valid) hdv_scan_pat_pmt(s->hdv_psi.pat, 1, map_p);
            if (s->hdv_psi.pmt_valid) hdv_scan_pat_pmt(s->hdv_psi.pmt, 1, map_p);
        }
        hdv_scan_pat_pmt(data, len / 188, map_p);
        hdv_pid_map_t map = *map_p;
        int vpid = map.video_pid > 0 ? map.video_pid : -1;
        if (vpid > 0)
            marvin_previewer_push_hdv(s->preview, data, len / 188, vpid);
        /* Off-thread: marvin_hdv_audio_t decodes the mp2 audio PID and calls
         * marvin_session_feed_monitor_audio() back (which takes s->mtx itself,
         * so this push -- a bounded-queue copy, never blocking -- is safe
         * to make while already holding it here). */
        if (map.audio_pid > 0)
            marvin_hdv_audio_push(s->hdv_audio, data, len / 188, map.audio_pid);
        hdv_gop_time_t gop;
        int disc = 0;
        memset(&gop, 0, sizeof(gop));
        if (vpid > 0 && hdv_parse_picture(data, len / 188, vpid, &gop, &disc) == 0 && gop.found) {
            /* A stream that says 00:00:00:00 all the time carries no timecode: leave
             * the display to the deck's TIME CODE poll (dv_tick) until it shows a real one. */
            if (hdv_gop_time_nonzero(&gop) && !s->hdv_tc_live)
                s->hdv_tc_live = HDV_TC_GOP;
            if (s->hdv_tc_live == HDV_TC_GOP)
                marvin_deck_format_timecode(s->timecode, sizeof(s->timecode), gop.hours, gop.minutes,
                                            gop.seconds, gop.pictures, gop.drop_frame, tc_ntsc_rate(s));
        }
        s->ts_errors += hdv_ts_discontinuity_count(data, len / 188);
        hdv_unit_errors_t herr;
        {
            /* a stream break (rewind, pause, no-signal gap) is not a loss: restart the tracking */
            if (s->hdv_err_reset || marvin_session_now() - s->last_data_s > 1.0) {
                hdv_error_init(&ctx->hdv_err);
                memset(&ctx->mute_hdv, 0, sizeof(ctx->mute_hdv));
                s->hdv_err_reset = 0;
                hdv_loss = 0;   /* the DBC jumps across the break too */
            }
            ctx->hdv_err.lost_data = hdv_loss;
            hdv_error_analyze(&ctx->hdv_err, data, len / 188, vpid, map.audio_pid, &herr);
            /* into HDV MOV / MKV: whether it is "with error" is the file's to say (what it
             * re-encoded or played with silence, sink_hdvmux.c), not the packets' */
            uc.hdv = 1;
            uc.err = herr.frame_error;
            uc.err_v = herr.video_error;
            uc.err_a = herr.audio_error;
            uc.video = herr.video_damaged || herr.tainted;
            uc.missing = herr.cc_errors + herr.tei + herr.sync_lost + (unsigned)herr.lost_data;
        }
        marvin_mute_hdv(&ctx->mute_hdv, &ru.mu, data, len / 188, map.audio_pid);
        /* AUX-V: the timecode, also where the GOP headers have none (Canon), and the recording date
         * and time, of about the pictures that arrive now. Once it has shown a timecode the GOP headers'
         * is not used any more. */
        s->hdv_aux_pid = map.aux_pid;
        unsigned packs = ctx->auxv.n;
        hdv_auxv_feed(&ctx->auxv, data, len / 188, map.aux_pid);
        if (ctx->auxv.n != packs) {
            const hdv_auxv_t *aux = &ctx->auxv.pack[(ctx->auxv.n - 1) % HDV_AUXV_KEEP];
            if (aux->tc_valid) {
                ctx->auxv_none = 0;
                s->hdv_tc_live = HDV_TC_AUXV;
                marvin_deck_format_timecode(s->timecode, sizeof(s->timecode), aux->hours, aux->minutes,
                                            aux->seconds, aux->frames, aux->drop_frame, tc_ntsc_rate(s));
                /* where the tape is, for the retry: while the deck searches too, with every picture (Sony HDR-HC1E: of the GOP it
                 * shows), where TIME CODE is an answer a second or less */
                s->deck_tc_valid = 1;
                s->deck_tc.hour = aux->hours;
                s->deck_tc.minute = aux->minutes;
                s->deck_tc.second = aux->seconds;
                s->deck_tc.frame = aux->frames;
                s->deck_tc.drop_frame = aux->drop_frame;
                s->deck_tc_frames = marvin_retry_tc_frames(aux->hours, aux->minutes, aux->seconds, aux->frames, s->is_60hz ? 29.97 : 25.0);
                s->deck_tc_s = s->auxv_tc_s = marvin_session_now();
            }
            ru.mu.rec_start = aux->rec_start;
            if (aux->date_valid && aux->time_valid) {
                ru.mu.clock_valid = 1;
                ru.mu.clock = marvin_retry_clock_s(aux->year, aux->month, aux->day, aux->hour, aux->minute, aux->second);
                snprintf(s->rec_datetime, sizeof(s->rec_datetime), "%04d-%02d-%02d %02d:%02d:%02d",
                         aux->year, aux->month, aux->day, aux->hour, aux->minute, aux->second);
            }
        }
        if (gop.found && s->hdv_tc_live == HDV_TC_AUXV && ++ctx->auxv_none >= HDV_AUXV_GONE_GOPS)
            s->hdv_tc_live = 0;     /* a recording of another camera, without: its GOP headers, or the deck */
        /* the video format, from a sequence header (and its extension) */
        if (herr.seq_found && herr.seq_width > 0 && herr.seq_height > 0) {
            obs.width = herr.seq_width;
            obs.height = herr.seq_height;
            int fn = 0, fd = 0;
            if (marvin_vidfmt_rate_from_code(herr.seq_frame_rate_code, &fn, &fd)) {
                if (herr.seqext_found) {
                    fn *= herr.seq_fr_ext_n + 1;
                    fd *= herr.seq_fr_ext_d + 1;
                }
                obs.fps_num = fn;
                obs.fps_den = fd;
            }
            if (herr.seqext_found)
                obs.progressive = herr.seq_progressive ? 1 : 0;
            marvin_vidfmt_mpeg2_dar(herr.seq_aspect, herr.seq_width, herr.seq_height,
                                    &hdv_dar_num, &hdv_dar_den);
        }
        /* field order: from interlaced pictures only (a progressive frame's top_field_first
         * belongs to its repeat_first_field); a field picture's first field is its structure */
        if (herr.picext_found && !herr.pic_progressive)
            hdv_bff = herr.pic_structure == 3 ? !herr.pic_tff : herr.pic_structure == 2;

        /* A file may start on a picture that carries a sequence header (HDV puts one in front
         * of every GOP): decoders need one first, and the file gate (hdv_write_gate()) waits for
         * the same. Scene split: the picture that opens a GOP carries the signals (the GOP
         * header's timecode, the clock; scene_feed_hdv() adds AUX-V's); the other pictures are
         * neutral, and the detector debounces over GOPs (marvin_scene_config_hdv()). */
        flags = hdv_unit_opens_gop(data, len) ? MARVIN_HOLD_CUT_OK : 0;
        ru.hdv = 1;
        ru.picture = pic_pid >= 0;
        ru.opens_gop = flags ? 1 : 0;
        ru.damaged = herr.frame_error;
        ru.dts_valid = ru.picture && herr.dts_valid;
        ru.dts = herr.dts;
        ru.lost_before = hdv_loss;
        if (ru.opens_gop && herr.dts_valid) {
            ru.key_valid = 1;
            ru.key = herr.dts;
        }
        if (s->fmtw.cur.fps_num > 0 && s->fmtw.cur.fps_den > 0)
            ru.fps = (double)s->fmtw.cur.fps_num / s->fmtw.cur.fps_den;
        else if (obs.fps_num > 0 && obs.fps_den > 0)
            ru.fps = (double)obs.fps_num / obs.fps_den;
        have_rec = 1;
        if (gop.found) {
            rec.tc_valid = 1;
            rec.tc_hour = gop.hours; rec.tc_minute = gop.minutes;
            rec.tc_second = gop.seconds; rec.tc_frame = gop.pictures;
            rec.tc_drop_frame = gop.drop_frame;
            /* the camera clock too: a jump of it is another recording (marvin_scene.h) */
            rec.ts_valid = herr.dts_valid;
            rec.ts = herr.dts;
            const hdv_auxv_t *aux = ctx->auxv.n ? &ctx->auxv.pack[(ctx->auxv.n - 1) % HDV_AUXV_KEEP] : NULL;
            if (s->hdv_tc_live == HDV_TC_GOP) {   /* (a stream without its own says 0 all the time) */
                ru.tc_valid = 1;
                ru.tc = marvin_retry_tc_frames(gop.hours, gop.minutes, gop.seconds, gop.pictures, s->is_60hz ? 29.97 : 25.0);
            } else if (s->hdv_tc_live == HDV_TC_AUXV && aux && aux->tc_valid && herr.dts_valid) {
                /* this GOP's own pack is still to come: the last one, and the camera's clock since */
                const double since = marvin_scene_ts_seconds(aux->dts, herr.dts);
                if (fabs(since) < 1.0) {
                    ru.tc_valid = 1;
                    ru.tc = marvin_retry_tc_frames(aux->hours, aux->minutes, aux->seconds, aux->frames, s->is_60hz ? 29.97 : 25.0) +
                            (int64_t)floor(since * (s->is_60hz ? 30000.0 / 1001.0 : 25.0) + 0.5);
                }
            }
        }
    }

    if (kind == MARVIN_KIND_HDV && ru.picture && s->sink && !(s->retry && marvin_retry_busy(s->retry))) {
        if (test_damage(s->test_units++, ru.fps)) {
            marvin_logf(MARVIN_LOG_DEBUG, "session: test: picture %llu (%.2f fps) counts as damaged\n",
                        (unsigned long long)s->test_units, ru.fps);
            ru.damaged = 1;
            ru.lost_before = hdv_loss = 1;
        }
    }
    if (hdv_loss && counting(s) && !(s->retry && marvin_retry_busy(s->retry)))
        s->hdv_lost++;

    unit_meta_t m;
    memset(&m, 0, sizeof(m));
    m.kind = kind;
    m.obs = obs;
    m.flags = flags;
    m.rec = rec;
    m.have_rec = have_rec;
    m.uc = uc;
    m.mu = ru.mu;
    m.dar_num = hdv_dar_num;
    m.dar_den = hdv_dar_den;
    m.bff = hdv_bff;
    if (!kind_newly_known && s->sink && capture_active(s) &&
        !(s->retry && retry_routes(s) && marvin_retry_busy(s->retry))) {
        /* The deck playing forward? Its own rewind at the end of the tape (reverse search
         * pictures, then a still frame) is not tape: not into the file, and not "signal" (so the
         * retry engine and the no-signal stop see the recording end). A retry's own wind is the
         * retry engine's to read. */
        int64_t before = s->playdir.dropped;
        int was_dropping = s->playdir.dropping;
        if (!marvin_playdir_feed(&s->playdir, ru.key_valid, ru.key, kind == MARVIN_KIND_HDV ? 90000.0 : ru.fps,
                                 kind == MARVIN_KIND_HDV ? 90000 : 2)) {
            if (before == 0 || (s->playdir.dropped % 250) == 0)
                marvin_logf(MARVIN_LOG_INFO, "session: the deck is not playing forward (timecode %s, "
                            "going back or standing still: it rewinds, searches or stopped on its "
                            "own, as at the end of the tape): %lld unit(s) not captured so far\n",
                            s->timecode[0] ? s->timecode : "none", (long long)s->playdir.dropped);
            s->signal = !signal_back;
            marvin_session_unlock(s);
            return;
        }
        if (was_dropping)
            marvin_logf(MARVIN_LOG_INFO, "session: the deck plays forward again (timecode %s), after "
                        "%lld unit(s) not captured\n", s->timecode[0] ? s->timecode : "none",
                        (long long)before);
    }
    /* for a hole that follows (dv_on_loss()): did the tape already play badly here? */
    s->dv_prev_tape_err = kind == MARVIN_KIND_HDV ? uc.err : (uc.video + uc.audio) > 0;
    if (!kind_newly_known && retry_routes(s)) {
        /* held back until it is known whether this stretch of tape is read again */
        ru.data = data;
        ru.len = len;
        ru.meta = &m;
        ru.meta_len = sizeof(m);
        if (s->retry_trace > 0) {
            /* the first units after a retry's PLAY: where the deck landed (debug log) */
            s->retry_trace--;
            marvin_logf(MARVIN_LOG_DEBUG, "session: retry: after PLAY: %s key %s%lld\n", s->timecode,
                        ru.key_valid ? "" : "(none) ", (long long)ru.key);
        }
        retry_budget(s);
        marvin_retry_push(s->retry, marvin_session_now(), &ru);
    } else {
        unit_commit(s, data, len, &m, kind_newly_known);
    }

    s->last_data_s = marvin_session_now();
    s->idle_s = 0;
    if (signal_back)
        marvin_session_push_event(s, MARVIN_EVT_INPUT_FORMAT, 0, NULL);
    marvin_session_unlock(s);
}

static void slow_try_act(marvin_session_t *s, marvin_slowtry_action_t a);

/* dv_slow_out_fn: a frame of the tape. */
static void slow_unit(void *user, const uint8_t *data, size_t len)
{
    dv_ctx_t *ctx = user;
    marvin_session_t *s = ctx->s;
    dv_frame_errors_t e;
    marvin_session_lock(s);
    /* a deck that re-encodes in slow play only: which blocks are damaged is lost */
    const int normal_not = marvin_retry_reencodes(s->retry) == 0;
    if (normal_not && s->slow_manual && s->slow_route && !s->slow_wait_log && !s->slow_to_normal)
        s->slow_reenc = dv_error_sta14_pct(data, len) >= DV_REENCODED_PCT ? s->slow_reenc + 1 : 0;
    marvin_session_unlock(s);
    if (ctx->slow_done_ok && dv_error_analyze(data, len, &e) == 0) {
        unsigned audio = e.audio_blocks + e.missing_audio;
        ctx->slow_done.bad[MARVIN_SLOWTRY_AUDIO] = e.missing_audio + e.audio_err;
        ctx->slow_done.bad[MARVIN_SLOWTRY_VIDEO] = e.missing_blocks - e.missing_audio + e.video_err + e.video_concealed;
        ctx->slow_done.blocks[MARVIN_SLOWTRY_AUDIO] = audio;
        ctx->slow_done.blocks[MARVIN_SLOWTRY_VIDEO] = e.blocks - audio;
        ctx->slow_done.reencoded = e.reencoded && normal_not;
        ctx->slow_done_ok = 1;
    }
    ctx->slow_out = 1;
    dv_unit_arrived(MARVIN_DVUNITS_FMT_DV, data, len, ctx);
    ctx->slow_out = 0;
}

/* marvin_dvunits_out_t.on_unit: every frame / picture. */
static void dv_on_unit(marvin_dvunits_fmt_t fmt, const uint8_t *data, size_t len, void *user)
{
    dv_ctx_t *ctx = user;
    marvin_session_t *s = ctx->s;
    ctx->units_out++;
    marvin_session_lock(s);
    if (fmt == MARVIN_DVUNITS_FMT_DV)
        s->slow_frame_s = marvin_session_now();
    int trying = fmt == MARVIN_DVUNITS_FMT_DV && s->slow_try.measuring;
    int slow = fmt == MARVIN_DVUNITS_FMT_DV && (slow_on(s) || trying);
    if (slow) {
        /* what is seen and heard is what the deck plays, at its speed; the capture gets it at the
         * tape's */
        dv_show(s, data, len, len == DV_SEQ_COUNT_PAL * DV_SEQ_SIZE);
        s->last_data_s = marvin_session_now();
    }
    marvin_session_unlock(s);
    if (!slow) {
        dv_unit_arrived(fmt, data, len, ctx);
        return;
    }
    ctx->slow_done_ok = trying ? -1 : 0;
    dv_slow_push(&s->slow, data, len, slow_unit, ctx);
    int judged = ctx->slow_done_ok == 1;
    ctx->slow_done_ok = 0;
    marvin_session_lock(s);
    double v = dv_slow_speed(&s->slow);
    if (v > 0) {
        s->slow_speed = v;
        if (s->slow_fixed_sent > 0x37 - MARVIN_DM_SLOW && s->slow_fixed_sent <= 0x37)
            s->slow_fixed_speed[0x37 - s->slow_fixed_sent] = v;
    }
    if (s->retry)
        marvin_retry_set_audio_whole(s->retry, s->capture_opts.slow_play && s->slow.audio == DV_SLOW_AUDIO_SLOWED);
    if (!s->slow_said && v > 0 && v < 0.75 && s->slow.audio != DV_SLOW_AUDIO_UNKNOWN && s->slow.nruns >= 12) {
        s->slow_said = 1;
        marvin_logf(MARVIN_LOG_INFO, "session: slow motion: the tape plays at %.2fx, each frame comes %.1f times, "
                    "the sound %s\n", v, 1.0 / v, s->slow.audio == DV_SLOW_AUDIO_REPEATED
                     ? "is repeated with it (kept as it is)" : "is slowed down (its original samples are kept)");
    }
    if (s->slow_wait_log == 1 && v > 0 && v < 0.75) {
        s->slow_wait_log = 2;
        s->slow_began_s = marvin_session_now();
    }
    /* (the speed only once the deck has settled in it) */
    const double steady = s->slow_wait_log == 2 ? dv_slow_speed_steady(&s->slow) : 0;
    if (steady > 0) {
        s->slow_wait_log = 0;
        if (s->retry)
            marvin_logf(MARVIN_LOG_INFO, "session: slow motion: %.2fx, slow %.1f s after the command, the sound %s\n", steady,
                        s->slow_began_s - s->slow_sent_s, s->slow.audio == DV_SLOW_AUDIO_REPEATED ? "repeated"
                         : s->slow.audio == DV_SLOW_AUDIO_SLOWED ? "slowed down" : "not known yet");
    }
    if (trying) {
        const int probe = s->slow_try.probe;
        const marvin_slowtry_action_t act = marvin_slowtry_frame(&s->slow_try, marvin_session_now(), s->slow.copies == 1,
                                                                 judged ? &ctx->slow_done : NULL);
        if (probe && !s->slow_try.measuring && marvin_slowtry_speed(&s->slow_try, probe - 1) > 0)
            marvin_logf(MARVIN_LOG_INFO, "session: slow motion:   %s: %.2fx\n",
                        marvin_slowtry_name(0x38 - (unsigned)probe), marvin_slowtry_speed(&s->slow_try, probe - 1));
        slow_try_act(s, act);
    }
    /* a slow re-read is over and the tape plays at normal speed again: straight on from the next frame */
    int back = s->slow_route && s->slow_to_normal && v > 0.9 && !s->capture_opts.slow_play;
    marvin_session_unlock(s);
    if (!back)
        return;
    slow_flush(ctx, 0);
    marvin_session_lock(s);
    s->slow_route = s->slow_to_normal = 0;
    marvin_session_unlock(s);
}

/* What dv_slow holds is complete: whole frames are missing next, or the stream ends. Without the lock. */
static void slow_flush(dv_ctx_t *ctx, int at_end)
{
    dv_slow_flush(&ctx->s->slow, at_end, slow_unit, ctx);
}

static void dv_flush_pending(marvin_session_t *s)
{
    marvin_holdback_flush(&s->hold);
    /* a split that never became a real segment: its units go to the current file */
    marvin_split_flush(&s->split);
}

/* Sends one deck command through the async state machine. Always use this
 * instead of starting s->deck_async directly: the state machine only
 * advances while s->deck_busy is set, and the 1 Hz status poll reuses
 * s->deck_async, so a command started without deck_busy was silently
 * overwritten by the next poll and never sent. If something is in flight, a
 * status query is dropped in favour of the command; another command is
 * queued behind it (completed in dv_tick()). Caller holds the session lock. */
/* A command as AV/C bytes (deck_send() for the named ones; the retry's reverse search). */
static void deck_send_bytes(marvin_session_t *s, uint16_t node, const uint8_t *cmd, unsigned len,
                            int retries)
{
    if (!node || !len || len > sizeof(s->deck_q_cmd))
        return;
    /* a transport command of ours (not a status query, not an inquiry): whatever the deck does
     * next is not "by itself" */
    if (cmd[0] == 0x00) {
        marvin_tapeend_command(&s->tapeend, marvin_session_now());
        s->deck_wound = len > 3 && cmd[2] == 0xc4 ? cmd[3] : 0;
        s->deck_search = len > 3 && cmd[2] == 0xc3 && ((cmd[3] >= 0x39 && cmd[3] <= 0x3f) ||
                                                       (cmd[3] >= 0x41 && cmd[3] <= 0x4f));
        s->deck_search |= cmd[2] == 0x51 || cmd[2] == 0x52;     /* (its search to a place) */
        marvin_slowstart_stop(&s->slow_start);
    }
    if (s->deck_busy) {
        if (s->deck_async.cmd_len && s->deck_async.cmd[0] == 0x01) {
            p1394_avc_cancel(&s->link); /* a status query: not worth waiting for */
        } else {
            memcpy(s->deck_q_cmd, cmd, len);
            s->deck_q_len = len;
            s->deck_q_retries = retries;
            s->deck_q_valid = 1;
            return;
        }
    }
    s->deck_q_valid = 0;
    if (s->probe_inflight) {
        /* a status probe was cancelled for this command: ask it again later */
        s->probe_inflight = 0;
        if (s->probe_next > 0)
            s->probe_next--;
    }
    marvin_deck_async_start_bytes(&s->deck_async, &s->link, node, cmd, len, retries, marvin_session_now());
    s->deck_busy = 1;
}

static void deck_send(marvin_session_t *s, uint16_t node, marvin_deck_cmd_t cmd)
{
    uint8_t b[8];
    unsigned len = marvin_deck_build_cmd(cmd, b);
    s->slow_play_sent = s->slow_fixed_sent = 0;
    if (cmd == MARVIN_DECK_CMD_PLAY && s->slow_route) {
        s->slow_to_normal = 1;
        dv_slow_restart_speed(&s->slow);
    }
    marvin_slowtry_stop(&s->slow_try);
    deck_send_bytes(s, node, b, len, 0);
}

/* A camera not seen before: what is known of the deck starts afresh. Caller holds the lock. */
/* The slow play modes are tried again, mode i first; what was measured of their speeds stays known. Caller holds the lock. */
static void slow_trial_from(marvin_session_t *s, int i)
{
    for (int k = 0; k < MARVIN_DM_SLOW; k++)
        if (s->slow_try.speed[k] > 0)
            s->slow_fixed_speed[k] = s->slow_try.speed[k];
    marvin_slowtry_start(&s->slow_try, i);
}

/* What cameras.ini has about the deck besides its winding, into where the session learns it: known at once, and corrected by what the
 * deck does and answers from now on. Caller holds the lock. */
static void cam_apply(marvin_session_t *s)
{
    const marvin_dm_other_t *o = &s->retry_learned.deck.other;
    if (!s->cam_loaded || !s->eject_asked)
        return;
    if (o->probed && s->deck_can_eject < 0 && s->deck_slow_play < 0) {      /* (not asked yet) */
        s->deck_can_eject = o->eject;
        s->deck_slow_play = o->slow_play;
        s->deck_speed_missing = o->speed_missing;
    }
    /* (only where the trial begins: another tape may read better in another mode) */
    if (o->slow_best > 0 && o->slow_best <= MARVIN_DM_SLOW && !s->slow_try.first && !s->slow_try.tried && !s->slow_try.chosen && !s->slow_try.measuring)
        slow_trial_from(s, o->slow_best - 1);
    if (o->slow_from_play)
        s->slow_start.no_stop = 1;
}

static void deck_new_camera(marvin_session_t *s, uint16_t node)
{
    if (s->eject_asked && s->eject_node == node)
        return;
    s->eject_asked = 1;
    s->eject_node = node;
    s->deck_can_eject = -1;
    s->deck_slow_play = -1;
    s->deck_speed_missing = 0;
    memset(&s->slow_try, 0, sizeof(s->slow_try));
    memset(s->slow_fixed_speed, 0, sizeof(s->slow_fixed_speed));
    memset(&s->slow_start, 0, sizeof(s->slow_start));
    s->slow_speed = 0;
    s->probe_next = 0;
    s->deck_cues = 0;
    cam_apply(s);
}

/* PLAY op for slow play: a slow operand, or MARVIN_SLOWSTART_PLAY before it (slow_start). trial: the
 * operand is slow_try's. Caller holds the lock. */
static void slow_send(marvin_session_t *s, uint16_t node, unsigned op, int trial)
{
    marvin_slowstart_t st = s->slow_start;  /* a command sent ends its phase */
    const uint8_t b[4] = { 0x00, 0x20, 0xc3, (uint8_t)op };
    s->slow_play_sent = s->slow_fixed_sent = 0;
    marvin_slowtry_stop(&s->slow_try);
    deck_send_bytes(s, node, b, sizeof(b), 0);
    s->slow_start = st;
    s->slow_start_trial = trial;
    dv_slow_restart_speed(&s->slow);
    s->slow_reenc = 0;
    if (op == MARVIN_SLOWSTART_PLAY)
        return;
    s->slow_to_normal = 0;
    s->slow_sent_s = marvin_session_now();
    s->slow_wait_log = 1;
    if (s->retry)
        marvin_retry_sound_break(s->retry, marvin_session_now());  /* the sound has another delay from here */
    if (s->capture_opts.retry_slow && capture_active(s))
        s->slow_route = 1;
    if (!trial) {
        s->slow_speed = 0;   /* another mode than the one measured, maybe */
        s->slow_fixed_sent = op;
        return;
    }
    s->slow_play_sent = op;
    marvin_slowtry_sent(&s->slow_try, marvin_session_now());
    if (s->slow_try.measuring)
        marvin_logf(MARVIN_LOG_INFO, "session: slow motion: trying %s\n", marvin_slowtry_name(op));
}

/* A slow re-read is still on its way to the section: at normal speed, but where the deck's best slow mode is yet to be
 * found. Caller holds the lock. */
static int slow_lead_in(const marvin_session_t *s)
{
    return s->retry && marvin_retry_lead_in(s->retry) && (s->slow_manual || s->slow_try.chosen);
}

/* The operand to send for slow play op, by whether the deck plays now (marvin_slowstart_play()). */
static unsigned slow_first(marvin_session_t *s, unsigned op)
{
    marvin_slowstart_from_t from = MARVIN_SLOWSTART_FROM_STOP;
    if (slow_lead_in(s) || s->deck_search || (!s->deck_wound && (s->deck == MARVIN_DECK_REWINDING || s->deck == MARVIN_DECK_FAST_FORWARD)))
        from = MARVIN_SLOWSTART_FROM_SEARCH;
    else if (s->signal && !s->deck_wound && s->deck != MARVIN_DECK_STOPPED)
        from = MARVIN_SLOWSTART_FROM_PLAY;
    return marvin_slowstart_play(&s->slow_start, op, from, s->deck_wound == 0x65, marvin_session_now());
}

/* slow_start's timer: no picture after slow play from stop, or pictures after the PLAY before it. */
static void slow_start_tick(marvin_session_t *s, uint16_t node)
{
    int hdv = s->stream_kind_known && s->stream_kind == MARVIN_KIND_HDV;
    int busy = (s->deck_busy && s->deck_async.cmd[0] == 0x00) || s->deck_q_valid;
    if (!node || hdv) {
        marvin_slowstart_stop(&s->slow_start);
        return;
    }
    if (s->slow_start.phase == 2 && !busy && slow_lead_in(s))
        return;     /* PLAY it is, for now */
    unsigned op = marvin_slowstart_tick(&s->slow_start, marvin_session_now(), busy, s->slow_frame_s);
    if (!op)
        return;
    if (op == MARVIN_SLOWSTART_PLAY)
        marvin_logf(MARVIN_LOG_INFO, "session: slow motion: no picture from a stopped deck; from now on PLAY goes "
                    "first on this deck\n");
    slow_send(s, node, op, s->slow_start_trial);
}

/* PLAY, in slow motion if asked for and neither the deck nor the tape (HDV) is known not to do it:
 * with the mode the user chose, else the one this deck does best, or the one to try now (marvin_slowtry.h).
 * mode (>= 0): that one of slow_try's, for one re-read (marvin_retry_slow_mode()). Caller holds the lock. */
static void deck_play_mode(marvin_session_t *s, uint16_t node, int slow, int mode)
{
    if (node)
        deck_new_camera(s, node);
    marvin_slowtry_probe(&s->slow_try, mode);
    if (slow && s->slow_manual && !(s->stream_kind_known && s->stream_kind == MARVIN_KIND_HDV)) {
        slow_send(s, node, slow_first(s, s->slow_manual), 0);
        return;
    }
    unsigned op = marvin_slowtry_operand(&s->slow_try);
    if (!slow || !op || s->deck_slow_play == 0 || (s->stream_kind_known && s->stream_kind == MARVIN_KIND_HDV)) {
        deck_send(s, node, MARVIN_DECK_CMD_PLAY);
        return;
    }
    slow_send(s, node, slow_first(s, op), 1);
}

static void deck_play(marvin_session_t *s, uint16_t node, int slow)
{
    deck_play_mode(s, node, slow, -1);
}

/* The deck's best slow mode is being looked for right now. Caller holds the lock. */
static int slow_searching(const marvin_session_t *s)
{
    return !s->slow_manual && s->deck_slow_play != 0 && !s->slow_try.chosen &&
           marvin_slowtry_operand(&s->slow_try) && (s->slow_try.measuring || s->slow_start.phase);
}

/* Whether a retry can re-read in slow motion, as asked for: DV, and a deck that has (or may have) it.
 * Caller holds the lock. */
static int slow_rereads(const marvin_session_t *s)
{
    return s->capture_opts.retry_slow && s->deck_slow_play != 0 &&
           !(s->stream_kind_known && s->stream_kind == MARVIN_KIND_HDV) &&
           (s->slow_manual || marvin_slowtry_operand(&s->slow_try));
}

#define SLOW_REENC_TEXT "the deck re-encodes the picture, of no use"

/* What the trial of the slow modes asks for. Caller holds the lock. */
static void slow_try_act(marvin_session_t *s, marvin_slowtry_action_t a)
{
    if (a == MARVIN_SLOWTRY_NONE)
        return;
    const marvin_slowtry_t *t = &s->slow_try;
    if (a == MARVIN_SLOWTRY_OUT) {
        /* a retry's re-read in another mode than the one chosen */
        marvin_logf(MARVIN_LOG_INFO, "session: slow motion:   %s: %s\n", marvin_slowtry_name(marvin_slowtry_operand(t)),
                    t->probe && t->out[t->probe - 1] == MARVIN_SLOWTRY_REENCODES ? SLOW_REENC_TEXT : "refused, or no slow motion");
        deck_play_mode(s, s->dev.camera_node, 1, s->retry ? marvin_retry_slow_refused(s->retry) : -1);
        return;
    }
    for (int k = 0; k < t->tried; k++) {
        const int i = marvin_slowtry_mode(t, k);
        char what[96];
        snprintf(what, sizeof(what), "%s", t->out[i] == MARVIN_SLOWTRY_REENCODES ? SLOW_REENC_TEXT : "refused, or no slow motion");
        if (t->speed[i] > 0)
            snprintf(what, sizeof(what), "%.2fx, damaged: %.2f %% of the picture, %.2f %% of the sound",
                     t->speed[i], 100 * t->share[i][MARVIN_SLOWTRY_VIDEO], 100 * t->share[i][MARVIN_SLOWTRY_AUDIO]);
        marvin_logf(MARVIN_LOG_INFO, "session: slow motion:   %s: %s\n", marvin_slowtry_name(0x37 - (unsigned)i), what);
    }
    if (a == MARVIN_SLOWTRY_TAKEN || t->chosen)
        marvin_logf(MARVIN_LOG_INFO, "session: slow motion: %s it is, on this deck\n",
                    marvin_slowtry_name(marvin_slowtry_operand(t)));
    if (a == MARVIN_SLOWTRY_SEND) {
        deck_play(s, s->dev.camera_node, 1);
    } else if (a == MARVIN_SLOWTRY_NORMAL) {
        marvin_logf(MARVIN_LOG_WARN, "session: the deck has no slow motion to use; playing at normal speed\n");
        if (!t->chosen)
            s->deck_slow_play = 0;
        deck_play(s, s->dev.camera_node, 0);
    }
}

/* ========================================================================
 * ending a capture: why, and the checks that end one on their own
 * ==================================================================== */

static int fat32_and_free(const char *path, uint64_t *free_bytes, int *fat32);

/* The directory part of a file path ("." if it has none). */
static void dir_of(const char *path, char *dir, size_t cap)
{
    snprintf(dir, cap, "%s", path);
    char *slash = strrchr(dir, '/');
    char *slash2 = strrchr(dir, '\\');
    if (slash2 && (!slash || slash2 > slash)) slash = slash2;
    if (slash) *slash = 0; else snprintf(dir, cap, ".");
}

/* Length of what this capture recorded , summed over the units that went into a
 * file (count_frame()). */
static double captured_seconds(const marvin_session_t *s)
{
    if (!s->capture_began)
        return 0;
    return s->captured_s > 0 ? s->captured_s : 0;
}

/* The last part of a path: the file's name. */
static const char *file_name_of(const char *path)
{
    const char *name = path;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\')
            name = p + 1;
    return name;
}

/* The sentence why the capture ended (capture_report_end()): with whole paths for the event
 * (short_form 0, MARVIN_PATH_MAX), or with file names only for the status snapshot's MARVIN_TEXT_MAX
 * (short_form 1). In both the sentence about a file that could not be written stays whole
 * (marvin_stop_append_close_failure()), and a cut falls on a character boundary. */
static void build_stop_text(const marvin_session_t *s, marvin_stop_reason_t why, const char *detail,
                            int say_no_video, int short_form, char *out, size_t cap)
{
    const int to_stdout = marvin_path_is_stdout(s->capture_opts.path);
    if (say_no_video)
        marvin_stop_message_no_video(why, short_form && !to_stdout ? file_name_of(s->capture_opts.path)
                                                                : s->capture_opts.path,
                                     detail, out, cap);
    else
        marvin_stop_message(why, s->stop_captured_s, detail, out, cap);
    {
        marvin_retry_stats_t rs = s->retry_stats;
        if (s->retry)
            marvin_retry_get_stats(s->retry, &rs);
        marvin_stop_append_missing(out, cap, rs.missing);
    }
    if (why == MARVIN_STOP_DEVICE_LOST && !to_stdout) {
        /* the files were closed (finalised) before this; say where they are */
        size_t n = strlen(out);
        if (s->units_total > 0 && s->current_file[0])
            snprintf(out + n, cap - n, " The file was saved up to that point: %s",
                     short_form ? file_name_of(s->current_file) : s->current_file);
        else
            snprintf(out + n, cap - n, " No file was written.");
        marvin_utf8_trim_end(out);
    }
    if (s->close_failed && !to_stdout)
        marvin_stop_append_close_failure(out, cap, file_name_of(s->close_fail_path), s->close_failed > 1,
                                         marvin_strerror(s->close_fail_status));
    if (s->rescue_path[0]) {
        size_t n = strlen(out);
        snprintf(out + n, cap - n, " The rest of the tape read so far is in %s%s.",
                 short_form ? file_name_of(s->rescue_path) : s->rescue_path, s->rescue_failed ? " (incomplete)" : "");
        marvin_utf8_trim_end(out);
    }
}

/* Records why the capture ended and tells the GUI (MARVIN_EVT_CAPTURE_ENDED).
 * Caller holds the lock. */
static void capture_report_end(marvin_session_t *s, marvin_stop_reason_t why, const char *detail)
{
    /* The end is reported once every file is closed (MARVIN_EVT_FILE_CLOSED
     * first, the counts below complete, capture_end_seq means "on disk"). */
    closer_drain(s);
    log_err_run(s);
    /* Units were lost, whatever else ended the capture: a queue that overflowed in the last
     * file (or one handed over since the last check), or a cut whose next file could not be
     * opened. */
    if (!marvin_stop_abnormal(why) && s->open_fail_pending) {
        why = MARVIN_STOP_WRITE_ERROR;
        detail = "the next output file could not be created";
    } else if (!marvin_stop_abnormal(why) && s->disk_slow_pending) {
        why = MARVIN_STOP_DISK_SLOW;
        detail = NULL;
    }
    if (!marvin_stop_abnormal(why) && s->rescue_path[0]) {
        why = MARVIN_STOP_WRITE_ERROR;  /* the file failed as the held tape went into it (rescue_open()) */
        detail = NULL;
    }
    s->open_fail_pending = 0;
    s->stop_reason = why;
    s->stop_captured_s = captured_seconds(s);
    s->counters_frozen = 1;     /* the totals stay the capture's until the next capture / input */
    s->capture_end_time = (int64_t)time(NULL);
    /* no unit reached any file (they are closed by now): there is nothing to keep */
    s->stop_no_video = s->units_total == 0 && !s->rescue_path[0];
    marvin_closer_take_saved(s->closer, s->saved_file, sizeof(s->saved_file));
    if (marvin_path_is_stdout(s->capture_opts.path))
        s->saved_file[0] = 0;
    int say_no_video = s->stop_no_video && !marvin_stop_abnormal(why);
    build_stop_text(s, why, detail, say_no_video, 0, s->stop_text, sizeof(s->stop_text));
    build_stop_text(s, why, detail, say_no_video, 1, s->stop_text_short, sizeof(s->stop_text_short));
    if (s->close_failed && !marvin_path_is_stdout(s->capture_opts.path)) {
        /* a file that was not closed properly is a failed capture, whatever else ended it */
        if (!marvin_stop_abnormal(why))
            s->stop_reason = why = MARVIN_STOP_WRITE_ERROR;
    }
    /* the totals as they stand now: a script may start the next capture (and reset them) before
     * the caller has read these */
    status_fill_locked(s, &s->end_status);
    s->have_end_status = 1;
    if (s->audio_write_dropped)
        marvin_logf(MARVIN_LOG_WARN, "session: %llu audio block(s) were refused by the full writer queue\n",
                    (unsigned long long)s->audio_write_dropped);
    {
        /* the dropped frames by cause: the status' "dropped" (frames_dropped + write_dropped) */
        marvin_drop_counts_t dc = s->drops;
        dc.write_queue = s->write_dropped;
        if (s->end_status.frames_dropped > s->frames_dropped)
            dc.file_repeat = s->end_status.frames_dropped - s->frames_dropped;
        char sum[512];
        if (marvin_drop_summary(&dc, sum, sizeof(sum)) || sum[0])
            marvin_logf(MARVIN_LOG_WARN, "session: capture summary: %s\n", sum);
    }
    marvin_logf(why == MARVIN_STOP_USER ? MARVIN_LOG_INFO : MARVIN_LOG_WARN, "session: %s\n", s->stop_text);
    marvin_session_push_event(s, MARVIN_EVT_CAPTURE_ENDED, (int32_t)why, s->stop_text);
    if (say_no_video)
        marvin_session_push_event(s, MARVIN_EVT_NO_VIDEO, (int32_t)why, s->stop_text);
    s->capture_began = 0;
    s->disk_slow_pending = 0;
    s->capture_end_seq++;
}

/* A capture is running, rewinding to the start, or waiting to start. */
static int capture_active(const marvin_session_t *s)
{
    return s->sink || s->capture_want_start || s->rewind_before_capture ||
           s->state == MARVIN_STATE_CAPTURING || s->state == MARVIN_STATE_REWINDING;
}

int marvin_session_capture_busy(marvin_session_t *s)
{
    marvin_session_lock(s);
    int busy = capture_active(s) || s->state == MARVIN_STATE_STOPPING ||
               (s->cmd.pending && (s->cmd.kind == MARVIN_CMD_CAPTURE_START || s->cmd.kind == MARVIN_CMD_CAPTURE_STOP));
    marvin_session_unlock(s);
    return busy;
}

/* The retry engine's lines: info, so the GUI's log file has every section, wind, landing and
 * attempt (a few lines per wind back). */
static void retry_log_line(void *user, const char *line)
{
    (void)user;
    marvin_logf(MARVIN_LOG_INFO, "session: %s", line);
}

/* ---- what was learned about the camera (marvin_camstore.h) ----
 * Only with "rewind and retry" on: else it is neither read, used, shown nor written. */

/* The capture that runs or is about to, else the options the GUI shows. Caller holds the lock. */
static int retry_wanted(const marvin_session_t *s)
{
    if (s->capture_want_start || capture_active(s))
        return s->capture_opts.retry != 0;
    return s->have_output_hint && s->output_hint.retry != 0;
}

typedef struct {
    marvin_camid_t id;
    marvin_dm_learned_t l;
    int source, save, failed;
} cam_file_t;

static void cam_file_fn(void *arg)
{
    cam_file_t *c = arg;
    char path[MARVIN_PATH_MAX];
    c->failed = marvin_settings_file_path("cameras.ini", path, sizeof(path)) != 0;
    if (c->failed)
        return;
    if (!c->save) {
        c->source = marvin_camstore_load(path, &c->id, &c->l);
        return;
    }
    char used[32] = "";
    const time_t t = time(NULL);
    const struct tm *tm = localtime(&t);
    if (tm)
        strftime(used, sizeof(used), "%Y-%m-%d %H:%M:%S", tm);
    c->failed = marvin_camstore_save(path, &c->id, c->save > 0 ? &c->l : NULL, used) != 0;
}

/* Another camera, or the first: nothing is known about it yet, and it is asked what it can do. After each look at the bus.
 * Caller holds the lock. */
static void cam_look(marvin_session_t *s)
{
    if (s->cam_seen || !s->dev.camera_node)
        return;
    s->cam_seen = 1;
    marvin_camid_t id;
    memset(&id, 0, sizeof(id));
    id.guid_hi = s->dev.camera_guid_hi;
    id.guid_lo = s->dev.camera_guid_lo;
    const char *vendor = s->dev.camera_vendor[0] ? s->dev.camera_vendor : marvin_ui_camera_vendor_name(s->dev.camera_vendor_id);
    snprintf(id.vendor, sizeof(id.vendor), "%s", vendor ? vendor : "");
    snprintf(id.model, sizeof(id.model), "%s", s->dev.camera_model);
    char section[MARVIN_SETTINGS_SECTION_MAX];
    const int known = marvin_camid_section(&id, section, sizeof(section)), same = marvin_camid_same(&id, &s->cam_id);
    if (same && known)
        return;
    /* (one that nothing tells from others of its make may be another one after every change on the bus) */
    if (!same)
        s->eject_asked = 0;
    s->cam_id = id;
    s->cam_loaded = 0;
    s->cam_source = MARVIN_CAMSTORE_NONE;
    s->rew_learn.active = s->rew_learned = 0;
    memset(&s->retry_learned, 0, sizeof(s->retry_learned));
}

/* The rewind before a capture is over, the tape at its start: what the deck answered on the way tells how it winds. Caller holds the lock. */
static void rewind_teaches(marvin_session_t *s)
{
    if (!s->rew_learn.active)
        return;
    marvin_dm_t m;
    marvin_dm_init(&m);
    const marvin_rewlearn_result_t r = marvin_rewlearn_end(&s->rew_learn, marvin_session_now(), &s->retry_learned.deck);
    if (!r.speeds) {
        marvin_logf(MARVIN_LOG_INFO, "session: the rewind did not show how fast the deck winds (%d TIME CODE and %d track number answers)\n",
                    s->rew_learn.tc.n, s->rew_learn.atn.n);
        return;
    }
    s->rew_learned = 1;
    m.l = s->retry_learned.deck;
    s->retry_learned.rew_rate = marvin_dm_speed(&m, MARVIN_DM_REW, NULL);
    char moved[40] = "", profile[300];
    if (r.start >= 0)
        snprintf(moved, sizeof(moved), ", moving after %.1f s", r.start);
    marvin_dm_profile_text(&m.l, MARVIN_DM_REW, profile, sizeof(profile));
    marvin_logf(MARVIN_LOG_INFO, "session: the rewind showed how the deck winds: %d speeds by %s, %.1fx for %.0f s%s; known now: REW %.1fx%s%s\n", r.speeds,
                r.by_track ? "the track number" : "TIME CODE", r.full, r.full_s, moved, s->retry_learned.rew_rate,
                profile[0] ? ", share of the full speed " : "", profile);
}

/* What the file has about it, once and only for a retry. The link is served meanwhile. Caller holds the lock. */
static void cam_load(marvin_session_t *s)
{
    cam_look(s);
    if (s->cam_loaded || !s->cam_seen)
        return;
    s->cam_loaded = 1;
    char section[MARVIN_SETTINGS_SECTION_MAX];
    if (!marvin_camid_section(&s->cam_id, section, sizeof(section))) {
        marvin_logf(MARVIN_LOG_INFO, "session: the deck has no usable GUID (%08x %08x) and no model name: how it winds is not saved\n",
                    (unsigned)s->cam_id.guid_hi, (unsigned)s->cam_id.guid_lo);
        return;
    }
    cam_file_t *c = calloc(1, sizeof(*c));
    if (!c)
        return;
    c->id = s->cam_id;
    off_thread(s, cam_file_fn, c);
    s->cam_source = c->source;
    if (c->source && marvin_camstore_any(&c->l)) {
        marvin_dm_t m;
        marvin_dm_init(&m);
        m.l = s->retry_learned.deck = c->l;
        s->retry_learned.unproven = MARVIN_DM_UNPROVEN;
        /* for the log's lines */
        s->retry_learned.rew_rate = c->l.way[MARVIN_DM_REW].v.n || c->l.way[MARVIN_DM_REW].pairs ? marvin_dm_speed(&m, MARVIN_DM_REW, NULL) : 0;
        s->retry_learned.rew_coast_s = c->l.way[MARVIN_DM_REW].run_on.mean;
        s->retry_learned.rew_spread_s = c->l.way[MARVIN_DM_REW].miss.spread;
    }
    marvin_logf(MARVIN_LOG_INFO, "session: how this deck winds (cameras.ini, [%s]): %s\n", section,
                c->source == MARVIN_CAMSTORE_OWN ? "saved before" : c->source ? "not yet known, begun with another one's of the model" : "not yet known");
    free(c);
    cam_apply(s);
}

/* How fast slow play mode i of this deck is as measured since it is connected, 0 not measured, -1 it does not play slowly in it. */
static double slow_measured(const marvin_session_t *s, int i)
{
    /* (also one the retry cannot use, because the deck re-encodes in it) */
    return s->slow_try.speed[i] > 0 ? s->slow_try.speed[i] : s->slow_fixed_speed[i] > 0 ? s->slow_fixed_speed[i] : s->slow_try.out[i] ? -1 : 0;
}

/* A capture with retry begins (start_capture_now()): the engine, with what this deck taught the
 * last one. For a DV / HDV capture with a camera that asks for it (the GUIs ask only for
 * Automatic capture; the CLI starts the tape itself). Caller holds the lock. */
static void retry_start(marvin_session_t *s, uint16_t camera_node)
{
    /* Test seam MARVIN_TEST_RETRY_REPLAY: a replay goes through the engine too (no deck: a section
     * it would retry is let go after the window, see test_replay_retry) */
    int seam = s->is_replay && test_seam("MARVIN_TEST_RETRY_REPLAY") != 0;
    if (s->retry || !s->capture_opts.retry || marvin_path_is_stdout(s->capture_opts.path) ||
        s->input != MARVIN_INPUT_DV)
        return;
    if (!seam && (!camera_node || s->is_replay))
        return;
    marvin_retry_cfg_t cfg;
    marvin_retry_cfg_defaults(&cfg);
    cfg.while_better = s->capture_opts.retry_attempts > MARVIN_RETRY_ATTEMPTS_AUTO(0);
    cfg.attempts = s->capture_opts.retry_attempts - (cfg.while_better ? MARVIN_RETRY_ATTEMPTS_AUTO(0) : 0);
    cfg.window_s = s->capture_opts.retry_window_s;
    cfg.trigger = s->capture_opts.retry_trigger == MARVIN_RETRY_ON_UNCORRECTED
                      ? MARVIN_RETRY_TRIGGER_UNCORRECTED : MARVIN_RETRY_TRIGGER_ANY;
    cfg.preroll_s = s->capture_opts.retry_preroll_s;
    cfg.ignore_s = s->capture_opts.retry_ignore_s;
    cfg.wind = s->capture_opts.retry_wind == MARVIN_RETRY_BACK_REWIND ? MARVIN_RETRY_WIND_REW
             : s->capture_opts.retry_wind == MARVIN_RETRY_BACK_SEARCH ? MARVIN_RETRY_WIND_SEARCH
             : MARVIN_RETRY_WIND_AUTO;
    cfg.mode = s->capture_opts.retry_mode == MARVIN_RETRY_EACH_SECTION ? MARVIN_RETRY_MODE_SECTIONS
             : s->capture_opts.retry_mode == MARVIN_RETRY_WHOLE_TAPE ? MARVIN_RETRY_MODE_WHOLE
             : MARVIN_RETRY_MODE_AUTO;
    cfg.storage = s->capture_opts.retry_storage == MARVIN_RETRY_IN_FILE ? MARVIN_RETRY_STORE_FILE
                : s->capture_opts.retry_storage == MARVIN_RETRY_IN_MEMORY ? MARVIN_RETRY_STORE_RAM
                : MARVIN_RETRY_STORE_AUTO;
    /* the temporary file goes next to the output (the drive the disk checks look at) */
    dir_of(s->naming_base[0] ? s->naming_base : s->capture_opts.path, cfg.spool_dir,
           sizeof(cfg.spool_dir));
    cfg.audio_whole = slow_on(s) && s->slow.audio != DV_SLOW_AUDIO_REPEATED;
    cfg.slow = slow_rereads(s);
    cfg.at_tape_start = s->capture_opts.start_deck && s->rewind_done;
    marvin_retry_cfg_clamp(&cfg);
    cam_load(s);
    s->retry = marvin_retry_new(&cfg, retry_release, s);
    if (!s->retry)
        return;
    memset(&s->hdv_psi_out, 0, sizeof(s->hdv_psi_out));
    if (!s->retry_cc)
        s->retry_cc = malloc(sizeof(*s->retry_cc));
    if (s->retry_cc)
        marvin_retry_cc_fix_init(s->retry_cc);
    marvin_retry_put_learned(s->retry, &s->retry_learned);
    marvin_retry_set_log(s->retry, retry_log_line, s);
    memset(&s->retry_stats, 0, sizeof(s->retry_stats));
    s->retry_cmd_inflight = s->retry_cmd_failed = 0;
    s->retry_rew_s = s->retry_fwd_s = s->retry_busy_s = 0;
    s->retry_state = MARVIN_RETRY_DECK_UNKNOWN;
    s->retry_state_t = 0;
    s->deck_atn_valid = s->deck_atn_refused = 0;
    s->retry_paused = 0;
    s->retry_disk_free = UINT64_MAX;    /* capture_guard() asks at once (disk_check_s 0) */
    s->retry_phase = MARVIN_RETRY_IDLE;
    char win[24], pre[24], ign[64];
    if (cfg.window_s > 0) snprintf(win, sizeof(win), "%.0f s", cfg.window_s);
    else snprintf(win, sizeof(win), "automatic");
    if (cfg.preroll_s > 0) snprintf(pre, sizeof(pre), "%.0f s", cfg.preroll_s);
    else snprintf(pre, sizeof(pre), "learned");
    if (cfg.ignore_s > 0)
        snprintf(ign, sizeof(ign), ", %.0f s at start/end/scene changes ignored", cfg.ignore_s);
    else ign[0] = 0;
    char slow[96] = "";
    if (cfg.slow || slow_on(s))
        snprintf(slow, sizeof(slow), ", %s in slow motion (%s)", cfg.slow ? "re-reads" : "the whole tape",
                 s->slow_manual ? marvin_slowtry_name(s->slow_manual)
                 : s->slow_try.chosen ? marvin_slowtry_name(0x37 - (unsigned)(s->slow_try.chosen - 1))
                                      : "speed to be found");
    marvin_logf(MARVIN_LOG_INFO, "session: retry of bad sections on (%d attempts%s, window %s, preroll %s, %s, "
                "%s, %s, wind back %s%s%s)\n",
                cfg.attempts, cfg.while_better ? " at most, while they help" : "", win, pre,
                cfg.trigger == MARVIN_RETRY_TRIGGER_UNCORRECTED ? "uncorrected damage" : "any damage",
                cfg.mode == MARVIN_RETRY_MODE_WHOLE ? "whole tape" : cfg.mode == MARVIN_RETRY_MODE_SECTIONS
                 ? "each section" : "automatic",
                cfg.storage == MARVIN_RETRY_STORE_FILE ? "temporary file"
                 : cfg.storage == MARVIN_RETRY_STORE_RAM ? "memory" : "memory, then temporary file",
                cfg.wind == MARVIN_RETRY_WIND_REW ? "by rewind" : cfg.wind == MARVIN_RETRY_WIND_SEARCH
                 ? "by reverse search" : "automatic", ign, slow);
    marvin_retry_log_deck(s->retry, "known before");
    if (cfg.at_tape_start)
        marvin_logf(MARVIN_LOG_INFO, "session: retry: the capture begins at the tape's start\n");
}

/* Removes the temporary file, too. */
static void retry_free_fn(void *arg)
{
    marvin_retry_free(arg);
}

/* The capture ended: keep the counts for the status and what was learned about the deck. */
static void retry_end(marvin_session_t *s)
{
    if (!s->retry)
        return;
    marvin_retry_get_stats(s->retry, &s->retry_stats);
    s->retry_stats.phase = MARVIN_RETRY_IDLE;
    s->retry_stats.attempt = 0;
    const marvin_dm_learned_t was = s->retry_learned.deck;
    marvin_retry_get_learned(s->retry, &s->retry_learned);
    for (int i = 0; i < MARVIN_DM_SLOW; i++) {
        const double v = slow_measured(s, i);
        if (v != 0)
            s->retry_learned.deck.other.slow_speed[i] = v > 0 ? v : 0;
    }
    marvin_dm_other_t *o = &s->retry_learned.deck.other;
    if (s->slow_try.chosen)
        o->slow_best = s->slow_try.chosen;
    if (s->slow_start.no_stop)
        o->slow_from_play = 1;
    if (s->probe_next >= marvin_deck_probe_count() && !s->probe_inflight) {
        o->probed = 1;
        o->eject = s->deck_can_eject == 1;
        o->slow_play = s->deck_slow_play != 0;
        o->speed_missing = s->deck_speed_missing;
    }
    char section[MARVIN_SETTINGS_SECTION_MAX];
    if (s->cam_loaded && marvin_camid_section(&s->cam_id, section, sizeof(section)) && marvin_camstore_any(&s->retry_learned.deck) &&
        (s->rew_learned || memcmp(&was, &s->retry_learned.deck, sizeof(was)) != 0)) {
        cam_file_t *c = calloc(1, sizeof(*c));
        if (c) {
            c->id = s->cam_id;
            c->l = s->retry_learned.deck;
            c->save = 1;
            off_thread(s, cam_file_fn, c);
            if (c->failed)
                marvin_logf(MARVIN_LOG_WARN, "session: could not save how this deck winds (cameras.ini)\n");
            else
                s->cam_source = MARVIN_CAMSTORE_OWN;
            s->rew_learned = s->rew_learned && c->failed;
            if (!c->failed)
                marvin_logf(MARVIN_LOG_INFO, "session: how this deck winds is saved (cameras.ini, [%s])\n", section);
            free(c);
        }
    }
    marvin_retry_log_totals(s->retry);
    off_thread(s, retry_free_fn, s->retry);
    s->retry = NULL;
}

/* The output file cannot be written any more, and tape held for a retry has not gone into it: it goes raw into a file of its
 * own beside it, NAME-rest.m2t / .dv, rather than nowhere. Returns 0 when there is such a file now. Caller holds the lock. */
static int rescue_open(marvin_session_t *s)
{
    char base[MARVIN_PATH_MAX];
    snprintf(base, sizeof(base), "%s", s->current_file);
    char *name = strrchr(base, '/'), *bs = strrchr(base, '\\');
    if (!name || (bs && bs > name))
        name = bs;
    char *dot = strrchr(name ? name : base, '.');
    if (dot)
        *dot = 0;
    s->rescue_units = 0;
    s->rescue_failed = 0;
    for (int i = 1; i < 10 && !s->rescue; i++) {
        char no[8] = "";
        if (i > 1)
            snprintf(no, sizeof(no), "-%d", i);
        if (snprintf(s->rescue_path, sizeof(s->rescue_path), "%s-rest%s.%s", base, no,
                     s->file_kind == MARVIN_KIND_HDV ? "m2t" : "dv") >= (int)sizeof(s->rescue_path))
            break;
        s->rescue = marvin_fs_fopen(s->rescue_path, "wbx");  /* never over another file */
    }
    if (!s->rescue)
        s->rescue_path[0] = 0;
    else
        setvbuf(s->rescue, NULL, _IOFBF, 1 << 20);
    return s->rescue ? 0 : -1;
}

static void rescue_close(marvin_session_t *s)
{
    if (!s->rescue)
        return;
    if (fclose(s->rescue) != 0)
        s->rescue_failed = 1;
    s->rescue = NULL;
    marvin_logf(MARVIN_LOG_WARN, "session: the output file failed: the tape still held for a retry, %llu frame(s), is in %s%s\n",
                (unsigned long long)s->rescue_units, s->rescue_path, s->rescue_failed ? " (incomplete)" : "");
    if (!s->rescue_units) {
        marvin_fs_remove(s->rescue_path);
        s->rescue_path[0] = 0;
    }
}

/* Finishes the open file (pending units first): hands it to the closer,
 * which reports it closed (MARVIN_EVT_FILE_CLOSED). */
/* An analog file ends with both streams the same length (marvin_av_level.h): the shorter one is
 * padded, video with repeats of its last frame (counted as dropped frames, as every stand-in
 * is), audio with silence. Caller holds the lock. */
static void level_analog_file(marvin_session_t *s)
{
    if (!s->writer || s->stream_kind != MARVIN_KIND_ANALOG || s->repeat_gen != s->writer_gen)
        return;   /* no frame in this file (or the last one was refused): nothing to repeat */
    uint64_t pad_frames, pad_samples;
    marvin_av_level(s->av_frames, s->av_samples, s->is_60hz, &pad_frames, &pad_samples);
    if (pad_frames) {
        if (marvin_writer_push_repeat(s->writer, (uint64_t)s->repeat_index + 1, (uint32_t)pad_frames)) {
            s->av_frames += pad_frames;
            s->repeat_index += (uint32_t)pad_frames;
            for (uint64_t i = 0; i < pad_frames; i++)
                count_frame(s, 0, 0, 0, 1);
        }
    } else if (pad_samples) {
        static const uint8_t zero[1920 * 4];
        uint64_t left = pad_samples;
        while (left) {
            size_t n = left > 1920 ? 1920 : (size_t)left;
            if (!marvin_writer_push(s->writer, MARVIN_UNIT_AUDIO, 0, zero, n * 4))
                break;
            left -= n;
        }
        s->av_samples += pad_samples - left;
    }
    if (pad_frames || pad_samples)
        marvin_logf(MARVIN_LOG_DEBUG, "session: the file ends level: %llu frame(s) of video, %llu "
                    "sample(s) of silence added (it had %llu frames, %llu samples)\n",
                    (unsigned long long)pad_frames, (unsigned long long)pad_samples,
                    (unsigned long long)(s->av_frames - pad_frames),
                    (unsigned long long)(s->av_samples - pad_samples));
}

/* The whole of it on a thread of its own (off_thread()): the output drive has just failed. */
static void rescue_fn(void *arg)
{
    marvin_session_t *s = arg;
    rescue_open(s);
    marvin_retry_flush(s->retry);
    rescue_close(s);
}

static void finish_file(marvin_session_t *s)
{
    if (s->retry && s->sink) {
        /* What the retry holds goes into the file first, best so far: up to its whole window (or
         * the whole tape), more than the writer queue takes at once, so in pieces as the disk takes
         * them (the writer thread needs no lock). A drive that takes nothing for 10 s ends it: the
         * rest goes at once and the queue counts what it cannot take. Minutes of tape take a while: the lock is
         * released in between, as in closer_drain_unlocked(), or every status call of the GUI would wait. */
        s->finishing = 1;
        double stuck_since = marvin_session_now();
        int left = -1;
        uint64_t frames_before = s->frames;
        for (;;) {
            retry_budget(s);
            int now_left = marvin_retry_flush_some(s->retry);
            if (left < 0)
                marvin_logf(MARVIN_LOG_DEBUG, "session: retry: the capture ends, %d held slot(s) left after "
                            "the first piece\n", now_left);
            if (now_left == 0)
                break;
            if (now_left != left) {
                left = now_left;
                stuck_since = marvin_session_now();
            }
            marvin_writer_stats_t wst;
            if (s->writer)
                marvin_writer_get_stats(s->writer, &wst);
            if (!s->writer || wst.failed || marvin_session_now() - stuck_since > 10.0) {
                off_thread(s, rescue_fn, s);
                break;
            }
            set_state(s, MARVIN_STATE_STOPPING);
            marvin_session_unlock(s);
            if (serve_link(s, 5) != 0)
                sleep_ms(5);
            marvin_session_lock(s);
        }
        s->finishing = 0;
        marvin_logf(MARVIN_LOG_DEBUG, "session: retry: %llu frame(s) went to the file at the end\n",
                    (unsigned long long)(s->frames - frames_before));
    }
    if (!s->sink) {
        /* the file was lost (a failed open): what was held for it has no file to go to, and
         * must not open the next capture's */
        marvin_holdback_free(&s->hold);
        marvin_split_free(&s->split);
        memset(&s->split, 0, sizeof(s->split));
        return;
    }
    dv_flush_pending(s);
    level_analog_file(s);
    hand_over_file(s);
}

/* Ends the running capture (or the wait for one to start): finishes the
 * file, sends deck Stop to deck_node if non-zero and reports why (only if a
 * capture was active). The state is the caller's (READY, or ERROR). Caller
 * holds the lock. */
static void capture_end(marvin_session_t *s, marvin_stop_reason_t why, const char *detail, uint16_t deck_node)
{
    int active = capture_active(s);
    s->capture_want_start = 0;
    s->rewind_before_capture = 0;
    finish_file(s);
    retry_end(s);
    if (deck_node)
        deck_send(s, deck_node, MARVIN_DECK_CMD_STOP);
    if (active) {
        closer_drain_unlocked(s);
        capture_report_end(s, why, detail);
    }
}

/* The deck a capture that ends on its own stops: the camera, if the capture
 * drives the deck (start_deck). */
static uint16_t auto_stop_node(const marvin_session_t *s, uint16_t node)
{
    return s->capture_opts.start_deck ? node : 0;
}

/* While a file is open, once a second: ends the capture while the output
 * drive still has room to finish the file (marvin_stop_disk_reserve()), and at
 * once when writing failed. deck_node as for auto_stop_node(). Caller holds
 * the lock. Returns 1 if it ended the capture. */
static int capture_guard(marvin_session_t *s, uint16_t deck_node)
{
    if (s->open_fail_pending) {
        /* a cut could not open its file (open_failed()): end the capture here, outside the
         * hold-back and split callbacks */
        s->open_fail_pending = 0;
        char text[MARVIN_TEXT_MAX];
        snprintf(text, sizeof(text), "%s", s->open_fail_text);
        capture_end(s, MARVIN_STOP_WRITE_ERROR, "the next output file could not be created", deck_node);
        set_error(s, s->open_fail_status, text);
        return 1;
    }
    if (s->disk_slow_pending && s->state == MARVIN_STATE_CAPTURING) {
        capture_end(s, MARVIN_STOP_DISK_SLOW, NULL, deck_node);
        set_state(s, MARVIN_STATE_READY);
        return 1;
    }
    if (s->sink && s->state == MARVIN_STATE_CAPTURING && marvin_closer_failures(s->closer) > 0) {
        /* a finished file could not be written completely (a scene split's old file): the drive
         * is failing, so the capture ends; its report says which file */
        capture_end(s, MARVIN_STOP_WRITE_ERROR, NULL, deck_node);
        set_state(s, MARVIN_STATE_READY);
        return 1;
    }
    if (!s->sink || !s->writer || s->state != MARVIN_STATE_CAPTURING)
        return 0;
    if (s->fmt_stop) {
        /* standard output saw DV <-> HDV (capture_format_change()): the reading program
         * expects the one format it got, and a pipe cannot start a new file */
        s->fmt_stop = 0;
        char detail[MARVIN_TEXT_MAX];
        snprintf(detail, sizeof(detail), "%s", s->fmt_stop_text);
        capture_end(s, MARVIN_STOP_ERROR, detail, deck_node);
        set_state(s, MARVIN_STATE_READY);
        return 1;
    }
    marvin_writer_stats_t wst;
    marvin_writer_get_stats(s->writer, &wst);
    if (marvin_path_is_stdout(s->capture_opts.path)) {
        /* a pipe: no disk to run out of, and the reader cannot be waited for */
        marvin_stop_reason_t pwhy;
        if (wst.overflowed) {
            pwhy = MARVIN_STOP_PIPE_SLOW;
            marvin_writer_abort(s->writer); /* do not wait for a stalled reader to drain the queue */
        } else if (wst.failed) {
            marvin_sink_status_t sst;
            memset(&sst, 0, sizeof(sst));
            if (s->sink->get_status)
                s->sink->get_status(s->sink, &sst);
            pwhy = sst.pipe_closed ? MARVIN_STOP_PIPE_CLOSED : MARVIN_STOP_WRITE_ERROR;
        } else {
            return 0;
        }
        capture_end(s, pwhy, NULL, deck_node);
        set_state(s, MARVIN_STATE_READY);
        return 1;
    }
    if (wst.overflowed && !wst.failed) {
        /* The queue is drained into the file as it closes. */
        capture_end(s, MARVIN_STOP_DISK_SLOW, NULL, deck_node);
        set_state(s, MARVIN_STATE_READY);
        return 1;
    }
    if (s->file_limit && !wst.failed) {
        /* A drive whose files cannot pass a size (FAT32): DV and HDV go on in a new file before
         * it (capture_unit()), so for them this is only the backstop, half way into the margin
         * (a stream that offers no place to cut); analog has no cut and stops at the cap. The
         * file is finished in the margin left. */
        uint64_t cap = file_cap_for(s->file_limit, s->active_format);
        if (s->file_kind != MARVIN_KIND_ANALOG)
            cap += (s->file_limit - cap) / 2;
        if (file_bytes_due(s) > cap) {
            char detail[MARVIN_TEXT_MAX];
            marvin_stop_file_limit_text(s->file_limit, detail, sizeof(detail));
            capture_end(s, MARVIN_STOP_DISK_FULL, detail, deck_node);
            set_state(s, MARVIN_STATE_READY);
            return 1;
        }
    }
    double now = marvin_session_now();
    if (!wst.failed && now - s->disk_check_s < 1.0)
        return 0;
    s->disk_check_s = now;
    char dir[MARVIN_PATH_MAX];
    dir_of(s->current_file, dir, sizeof(dir));
    uint64_t free_bytes = 0;
    int fat32 = 0;
    /* asked off the session lock: a share that has gone away must not stall the USB callbacks;
     * until the first answer the space is unknown */
    int known = 0;
    if (s->free_guard && marvin_freeprobe_get(s->free_guard, dir, 0.9, &free_bytes, &known, &fat32))
        known = known != 0;
    else
        known = 0;
    if (s->test_free_space) {
        /* test seam MARVIN_TEST_FREE_SPACE: a drive with that much room when the capture began */
        marvin_sink_status_t sst;
        memset(&sst, 0, sizeof(sst));
        if (s->sink->get_status)
            s->sink->get_status(s->sink, &sst);
        uint64_t used = s->bytes_closed + sst.bytes_written;
        free_bytes = s->test_free_space > used ? s->test_free_space - used : 0;
        known = 1;
    }
    /* plus the files the closer is still finishing */
    uint64_t reserve = marvin_stop_disk_reserve(0, wst.backlog_bytes) +
                       marvin_closer_pending_bytes(s->closer);
    /* the retry's temporary file is in the output's folder: what it may still use before this
     * ends the capture */
    s->retry_disk_free = !known ? UINT64_MAX : free_bytes > reserve ? free_bytes - reserve : 0;
    char detail[MARVIN_TEXT_MAX];
    marvin_stop_reason_t why;
    if (known && free_bytes < reserve) {
        why = MARVIN_STOP_DISK_FULL;
        snprintf(detail, sizeof(detail), "the output drive is almost full (%.0f MB left)",
                 (double)free_bytes / 1048576.0);
    } else if (wst.failed) {
        /* the H.264 / HEVC sink reports a failed encoder as a codec error, not a disk one */
        marvin_sink_status_t sst;
        memset(&sst, 0, sizeof(sst));
        if (s->sink->get_status)
            s->sink->get_status(s->sink, &sst);
        why = marvin_stop_writer_failure(s->active_format, sst.last_error,
                                         sst.reencode_behind ? MARVIN_SINK_FAIL_REENCODE_BEHIND
                                                          : sst.fail_reason,
                                         detail, sizeof(detail));
    } else {
        return 0;
    }
    capture_end(s, why, detail, deck_node);
    set_state(s, MARVIN_STATE_READY);
    return 1;
}

/* "5 minutes" / "1 minute" */
static void minutes_text(int n, char *out, size_t cap)
{
    snprintf(out, cap, "%d minute%s", n, n == 1 ? "" : "s");
}

/* After the USB stream loop ended without being asked to: tells a vanished
 * device from another USB failure, ends the capture and puts the session in
 * ERROR. Returns 1 if the device is gone. Caller does NOT hold the lock. */
static int stream_failed(marvin_session_t *s, int lst)
{
    int gone = !marvin_hw_device_responds(&s->dev);
    const char *link_why = gone ? NULL : marvin_dvlink_failure(s->dvlink);  /* USB is fine, the FireWire side is off */
    if (gone) {
        s->bu_open = 0;        /* a replugged unit runs the vendor firmware again: take it over anew */
        s->bu.mode = MARVIN_HW_MODE_NONE;
    }
    const char *name = s->dev.model && s->dev.model->name ? s->dev.model->name : "capture device";
    char detail[MARVIN_TEXT_MAX];
    /* everything the log needs to tell a pulled cable from a stall or a host-side fault: the
     * core logged the failing transfer; this is the session around it */
    marvin_session_lock(s);
    double now = marvin_session_now();
    marvin_logf(MARVIN_LOG_ERROR, "session: %s failed%s%s (status %d): device %s; state %d, "
                "stream kind %d, %s; %.1f s since the last data, %.1f s since the pass began; "
                "capture: %llu frames (%llu dropped, %llu with errors), last timecode %s; retry %s\n",
                link_why ? "the device's FireWire link" : "USB stream", link_why ? ": " : "", link_why ? link_why : "",
                lst, gone ? "does not answer (gone)" : "still answers (the stream failed, not the device)",
                (int)s->state, (int)s->stream_kind, s->sink ? "file open" : "no file open",
                s->last_data_s > 0 ? now - s->last_data_s : -1.0,
                s->stream_start_s > 0 ? now - s->stream_start_s : -1.0,
                (unsigned long long)s->frames, (unsigned long long)s->frames_dropped,
                (unsigned long long)s->frames_error, s->timecode[0] ? s->timecode : "none",
                s->retry ? (marvin_retry_busy(s->retry) ? "winding/re-reading" : "on, idle") : "off");
    marvin_session_unlock(s);
    if (gone)
        snprintf(detail, sizeof(detail), "the %s was disconnected", name);
    else if (link_why)
        snprintf(detail, sizeof(detail), "the FireWire side of the %s failed (%s)", name, link_why);
    else
        snprintf(detail, sizeof(detail), "the USB connection to the %s failed", name);
    marvin_session_lock(s);
    capture_end(s, gone ? MARVIN_STOP_DEVICE_LOST : MARVIN_STOP_ERROR, detail, 0);
    set_error(s, gone ? MARVIN_ERR_UNPLUGGED : MARVIN_ERR_USB,
              gone ? "The capture device was disconnected. Reconnect it to continue."
              : link_why ? "The FireWire side of the capture device failed. A tape that was playing may still be playing."
                   : "The USB connection to the capture device failed.");
    marvin_session_unlock(s);
    return gone;
}

/* The next file's kind and format: the stream's (confirmed) kind, capture_opts' format for
 * it (raw DIF / TS on standard output), its extension (the base name stays the one the
 * capture started with) and, for HDV, the gate. A capture start, a pass and a DV <-> HDV
 * change. Caller holds the lock. */
static void file_format_for_stream(marvin_session_t *s)
{
    s->file_kind = s->stream_kind;
    s->active_format = s->file_kind == MARVIN_KIND_HDV ? s->capture_opts.format_hdv
                      : s->file_kind == MARVIN_KIND_ANALOG ? s->capture_opts.format_analog
                      : s->capture_opts.format_dv;
    if (marvin_path_is_stdout(s->capture_opts.path))  /* stdout: raw DIF / TS / NUT, see open_sink_for_scene() */
        s->active_format = s->file_kind == MARVIN_KIND_HDV ? MARVIN_FMT_HDV_TS
                           : s->file_kind == MARVIN_KIND_ANALOG ? MARVIN_FMT_ANALOG_AVI : MARVIN_FMT_DV_RAW;
    format_ext(&s->capture_opts, s->active_format, s->naming_ext, sizeof(s->naming_ext));
    s->hdv_await_gop = s->file_kind == MARVIN_KIND_HDV;
    s->hdv_gate_lossy = 0;
}

/* Test seams, like MARVIN_REPLAY_UNPLUG_AFTER: environment variables the ctest suite sets, read as a
 * capture starts; unset (or 0) they change nothing.
 *   MARVIN_TEST_FREE_SPACE=<bytes>    capture_guard() sees that much free space on the output drive,
 *                                     less what the capture has written: a small drive
 *   MARVIN_TEST_WRITER_QUEUE=<bytes>  the size of the writer queue in front of every file or pipe
 *   MARVIN_TEST_SINK_DELAY_MS=<ms>    the writer thread waits that long before each unit: a slow drive
 *   MARVIN_TEST_FAT32_LIMIT=<bytes>   the output drive is FAT32 with that file size limit (not 4 GiB)
 *   MARVIN_TEST_OPEN_FAIL=<n>         the n-th file a capture opens (1 = its first) cannot be opened
 * The sinks have MARVIN_TEST_WRITE_FAIL_AFTER (marvin_sink_fault.c): writes that fail. */
static uint64_t test_seam(const char *name)
{
    const char *v = getenv(name);
    return v && v[0] ? (uint64_t)strtoull(v, NULL, 10) : 0;
}

/* Caller holds the lock. */
static void test_seams_read(marvin_session_t *s)
{
    s->test_free_space = test_seam("MARVIN_TEST_FREE_SPACE");
    s->test_writer_queue = test_seam("MARVIN_TEST_WRITER_QUEUE");
    s->test_open_fail = test_seam("MARVIN_TEST_OPEN_FAIL");
    s->files_opened = 0;
    g_test_sink_delay_ms = (int)test_seam("MARVIN_TEST_SINK_DELAY_MS");
}

typedef struct {
    char dir[MARVIN_PATH_MAX];
    int fat32;
} fat32_ask_t;

static void fat32_fn(void *arg)
{
    fat32_ask_t *a = arg;
    uint64_t free_bytes = 0;
    if (fat32_and_free(a->dir, &free_bytes, &a->fat32) != 0)
        a->fat32 = 0;
}

/* The largest file the capture's output drive takes (FAT32: 4 GiB less a byte), 0 for none or
 * standard output. Caller holds the lock. */
static uint64_t output_file_limit(marvin_session_t *s)
{
    if (marvin_path_is_stdout(s->capture_opts.path))
        return 0;
    uint64_t seam = test_seam("MARVIN_TEST_FAT32_LIMIT");
    if (seam)
        return seam;
    fat32_ask_t a = { .fat32 = 0 };
    dir_of(s->naming_base, a.dir, sizeof(a.dir));
    off_thread(s, fat32_fn, &a);
    return a.fat32 ? MARVIN_FAT32_FILE_MAX : 0;
}

/* Actually opens the sink and enters CAPTURING, once the stream's kind
 * (DV/HDV/analog) is known and any requested rewind-to-start has finished.
 * s->capture_opts must already hold the requested options. */
static void start_capture_now(marvin_session_t *s, uint16_t camera_node)
{
    file_format_for_stream(s);
    marvin_naming_strip_extension(s->capture_opts.path, s->naming_ext, s->naming_base, sizeof(s->naming_base));
    test_seams_read(s);
    s->file_limit = output_file_limit(s);
    s->cut_run_bytes = s->cut_last_run = 0;
    s->fmt_numbered = 0;
    s->fmt_stop = 0;
    s->scene_cut_deferred = 0;
    s->scene_index = first_scene_number(s);
    s->unit_index = 0;
    reset_frame_counters(s);
    s->bytes_written = 0;
    s->bytes_closed = 0;
    s->files_closed = 0;
    marvin_rate_reset(&s->rate_win);
    s->rate_saved_s = marvin_session_now();
    s->capture_start_s = marvin_session_now();
    /* the no-signal timer counts from here, not from the last data before a rewind */
    s->last_data_s = marvin_session_now();
    s->idle_s = 0;
    s->scene_det_ready = 0;
    marvin_split_free(&s->split);
    memset(&s->split, 0, sizeof(s->split));
    marvin_holdback_free(&s->hold);  /* the last capture's units are not this one's */
    /* the capture exists before its first file does: a failed open ends it and stops the deck
     * (open_failed()) */
    s->capture_began = 1;
    s->disk_slow_pending = 0;
    s->open_fail_pending = 0;
    s->opening_first_file = 1;
    open_sink_for_scene(s);
    s->opening_first_file = 0;
    if (s->state != MARVIN_STATE_ERROR) {
        s->disk_check_s = 0;
        set_state(s, MARVIN_STATE_CAPTURING);
        s->scene = 1;
        retry_start(s, camera_node);
        /* PLAY was already sent by maybe_begin_capture() (before the stream
         * kind was known); this only covers a caller that skipped that. */
        if (s->capture_opts.start_deck && camera_node && !s->start_play_sent)
            deck_play(s, camera_node, s->capture_opts.slow_play);
    }
}

/* After a capture's PLAY a deck still shown stopped is taken as starting for so long. */
#define PLAY_SHOWN_STOPPED_S 10.0

/* A capture that sent PLAY itself (start_deck) and waits for the first frame to open its file.
 * Caller holds the lock. */
static int waiting_first_frame(const marvin_session_t *s)
{
    return s->state == MARVIN_STATE_READY && s->capture_want_start && s->start_play_sent &&
           !s->rewind_before_capture;
}

/* Where the no-signal time counts from: the last frame; for a capture waiting to begin (for its
 * first frame, or for the stream kind) its start, or the PLAY it sent, if later: the time before
 * the capture (bring-up, a stopped deck) is not the capture's. Caller holds the lock. */
static double idle_since(const marvin_session_t *s)
{
    double t = s->last_data_s;
    if (s->state == MARVIN_STATE_READY && s->capture_want_start && !s->rewind_before_capture &&
        s->capture_req_s > t)
        t = s->capture_req_s;
    if (waiting_first_frame(s) && s->start_play_s > t)
        t = s->start_play_s;
    return t;
}

/* Called right after a CAPTURE_START command, and again from dv_on_unit()/
 * analog_video_cb() whenever stream_kind_known newly becomes true: decides
 * whether the capture can actually begin now, needs to wait for the stream
 * kind to resolve, or (rewind_first) needs a rewind-to-BOT first. */
static void maybe_begin_capture(marvin_session_t *s, uint16_t camera_node)
{
    if (!s->capture_want_start)
        return;
    int with_deck = s->capture_opts.start_deck && camera_node;
    if (with_deck && s->capture_opts.rewind_first && !s->rewind_done) {
        if (!s->rewind_before_capture) {
            /* Rewinding needs no stream, so it starts at once; the stream kind
             * is only needed to open the file, after PLAY. */
            s->rewind_before_capture = 1;
            s->rewind_failed = 0;
            s->rewind_wait_start_s = marvin_session_now();
            s->rewind_rest_s = 0;
            set_state(s, MARVIN_STATE_REWINDING);
            deck_send(s, camera_node, MARVIN_DECK_CMD_REW);
            s->rew_learn.active = 0;
            if (s->capture_opts.retry) {
                s->deck_atn_refused = 0;
                marvin_rewlearn_begin(&s->rew_learn, marvin_session_now());
            }
        }
        return; /* dv_tick() calls back here once the tape is at the start */
    }
    /* A stopped deck sends no data, so the stream kind can never resolve
     * until PLAY has been sent. */
    if (with_deck && !s->start_play_sent) {
        s->start_play_sent = 1;
        s->start_play_s = marvin_session_now();
        deck_play(s, camera_node, s->capture_opts.slow_play);
    }
    if (!s->stream_kind_known)
        return; /* still waiting; dv_on_unit()/analog_video_cb() will call back */
    s->capture_want_start = 0;
    s->rewind_before_capture = 0;
    start_capture_now(s, camera_node);
}

static int swdec_opts_locked(const marvin_session_t *s, mcd_config_t *mc);

/* Whether the open analog source runs the image (acap / araw) the user's choices ask for now:
 * the decoder choice (MARVIN_CTL_DECODER) with the input and the standard it runs at,
 * as marvin_asrc_use_raw() decides at open (the software decoder does PAL only, needs araw on the
 * unit and the decoder library). why gets the reason when the software decoder is chosen but
 * cannot run. A replay's dump decides its image: there a change of the choice reopens it. Caller
 * holds the lock; meaningful only while an analog source is open. 0: a new bring-up is due. */
static int analog_image_current_locked(const marvin_session_t *s, marvin_hw_std_t std, char *why, size_t cap)
{
    int sw = SW_OPT(s, MARVIN_CTL_DECODER) != 0;
    if (why && cap)
        why[0] = 0;
    if ((SW_OPT(s, MARVIN_CTL_FIELD_ORDER) != 0) != s->analog_bff)
        return 0;
    if (s->analog_raw && (SW_OPT(s, MARVIN_CTL_SW_FULL_FRAME) != 0) != s->analog_full)
        return 0;   /* the frame size */
    if (s->is_replay)
        return sw == (s->analog_sw_at_open != 0);
    int raw = marvin_asrc_use_raw(sw, s->analog_araw_offered, s->analog_swdec_loaded != 0, s->input == MARVIN_INPUT_SVIDEO,
                                  (int)std, why, cap);
    return raw == (s->analog_raw != 0);
}

/* The standard the running analog source is at, or will be restarted at (a chosen one); worker
 * thread (analog_cfg is the worker's). */
static marvin_hw_std_t analog_target_std(const marvin_session_t *s)
{
    if (s->requested_std != MARVIN_STD_AUTO)
        return (marvin_hw_std_t)(s->requested_std - 1);
    return s->analog_cfg.standard;
}

/* True if a command is waiting that must interrupt the streaming loop
 * (input change / close) rather than be serviced inline (capture/deck). */
static int handle_inline_commands(marvin_session_t *s, uint16_t camera_node)
{
    pthread_mutex_lock(&s->mtx);
    if (!s->cmd.pending) {
        pthread_mutex_unlock(&s->mtx);
        return 0;
    }
    marvin_cmd_kind_t kind = s->cmd.kind;
    if (kind == MARVIN_CMD_SET_INPUT || kind == MARVIN_CMD_CLOSE) {
        pthread_mutex_unlock(&s->mtx);
        return 1; /* caller must break out of the streaming loop */
    }
    if (kind == MARVIN_CMD_CAPTURE_START && s->input != MARVIN_INPUT_DV && s->asrc_ctx &&
        (!analog_image_current_locked(s, analog_target_std(s), NULL, 0) ||
         (s->requested_std != MARVIN_STD_AUTO && (marvin_hw_std_t)(s->requested_std - 1) != s->analog_cfg.standard))) {
        /* the decoder choice or the standard was changed and the source does not run it yet
         * (set just before this capture start, after the tick looked): the capture waits for
         * the new bring-up / restart the next tick starts (analog_tick()) and starts on it. It
         * must never run with the other decoder or at the old standard. */
        pthread_mutex_unlock(&s->mtx);
        return 0;
    }
    if (kind == MARVIN_CMD_CAPTURE_START && s->analog_restart) {
        /* the analog input restarts at another standard first: a capture started now would
         * go on in the same file at the new frame size. It stays pending for the restarted
         * loop. */
        pthread_mutex_unlock(&s->mtx);
        return 0;
    }
    if (kind == MARVIN_CMD_CAPTURE_START && s->input != MARVIN_INPUT_DV &&
        s->decoder_restart) {
        /* the other decoder was chosen and comes up first (the tick switches while READY): the
         * capture starts on it */
        pthread_mutex_unlock(&s->mtx);
        return 0;
    }
    /* Taken before it runs: ending a capture releases the lock while the
     * files finish (closer_drain_unlocked()), and a command posted then
     * must stay pending, not be cleared with this one. */
    marvin_cmd_t cmd = s->cmd;
    s->cmd.pending = 0;
    s->cmd.kind = MARVIN_CMD_NONE;
    pthread_cond_broadcast(&s->cmd_idle);

    if (kind == MARVIN_CMD_CAPTURE_START && capture_active(s)) {
        /* a capture is already running (or waiting to start): marvin_session_capture_start() refuses
         * a second one, so this only guards the files of the running one */
        marvin_logf(MARVIN_LOG_WARN, "session: a capture start while a capture runs was ignored\n");
    } else if (kind == MARVIN_CMD_CAPTURE_START) {
        s->capture_opts = cmd.capture;
        if (s->capture_opts.start_deck)
            s->slow_manual = 0;   /* it plays the tape itself, at the speed of the options or the one it finds */
        if ((s->capture_opts.slow_play || s->capture_opts.retry_slow) && s->capture_opts.slow_play_speed > 0)
            s->slow_manual = (unsigned)marvin_deck_speeds_operand(s->capture_opts.slow_play_speed);
        if (marvin_path_is_stdout(s->capture_opts.path)) {
            /* a stream has no files to split, keep or number, and cannot hold back for a retry
             * (a reader waits for it) */
            s->capture_opts.scene_split = 0;
            s->capture_opts.keep_raw = 0;
            s->capture_opts.retry = 0;
            s->capture_opts.retry_slow = 0;
            s->capture_opts.first_number = 0;
        }
        dv_slow_reset(&s->slow);
        s->slow_tick_s = 0;
        s->slow_said = 0;
        s->slow_route = s->slow_to_normal = 0;
        s->stop_reason = MARVIN_STOP_NONE;
        s->stop_no_video = 0;
        s->units_total = 0;
        s->stop_captured_s = 0;
        s->stop_text[0] = 0;
        s->stop_text_short[0] = 0;
        s->close_failed = 0;
        marvin_closer_take_failure(s->closer, NULL, NULL, 0);
        s->saved_file[0] = 0;
        marvin_closer_take_saved(s->closer, NULL, 0);
        s->capture_began = 0;
        memset(&s->retry_stats, 0, sizeof(s->retry_stats));
        /* the last capture's totals go now, not only when the file opens: a rewind can be long */
        reset_frame_counters(s);
        s->bytes_written = s->bytes_closed = 0;
        s->files_closed = 0;
        s->capture_want_start = 1;
        s->capture_req_s = marvin_session_now();
        s->rewind_before_capture = 0;
        s->rewind_done = 0;
        s->start_play_sent = 0;
        if (s->slow_try.chosen)
            slow_trial_from(s, s->slow_try.chosen - 1);     /* perhaps another tape */
        maybe_begin_capture(s, camera_node);
    } else if (kind == MARVIN_CMD_CAPTURE_STOP) {
        /* AS_STARTED: only a capture that drives the deck stops it. */
        int stop_deck = cmd.stop_deck == MARVIN_STOP_DECK_YES ||
                        (cmd.stop_deck == MARVIN_STOP_DECK_AS_STARTED && s->capture_opts.start_deck);
        /* The frame the reassembler is still assembling when the user stops is not written
         * (dv_tick() drops it afterwards): a frame is only complete once the next one starts, so
         * the last frame before the stop may be missing from the file. At most one frame at the
         * very end of a capture the user ended by hand is accepted; it cannot be written without
         * running the reassembler from here, with the lock held. */
        capture_end(s, MARVIN_STOP_USER, NULL, stop_deck ? camera_node : 0);
        if (s->state != MARVIN_STATE_ERROR)
            set_state(s, MARVIN_STATE_READY);
    } else if (kind == MARVIN_CMD_DECK) {
        uint16_t node = camera_node;
        if (!node) {
            fail_locked(s, MARVIN_ERR_NO_CAMERA, "no camera on the 1394 bus");
        } else if (capture_active(s) && cmd.deck_cmd != MARVIN_DECK_CMD_STOP) {
            /* while a capture runs or rewinds, only STOP is accepted (marvin_session_deck()) */
        } else if (cmd.deck_cmd == MARVIN_DECK_CMD_STOP && capture_active(s)) {
            /* STOP while capturing (or rewinding for one): finish the capture first, then the
             * deck; a rewind stopped by hand must not be taken for the tape's start */
            capture_end(s, MARVIN_STOP_USER, NULL, node);
            if (s->state != MARVIN_STATE_ERROR)
                set_state(s, MARVIN_STATE_READY);
        } else if (cmd.deck_cmd == MARVIN_DECK_CMD_EJECT && s->deck != MARVIN_DECK_STOPPED &&
                   s->deck != MARVIN_DECK_NO_TAPE && s->deck != MARVIN_DECK_UNKNOWN && !s->deck_busy) {
            /* the tape moves: stop it, eject once that is answered (the queued command) */
            deck_send(s, node, MARVIN_DECK_CMD_STOP);
            deck_send(s, node, MARVIN_DECK_CMD_EJECT);
        } else if (cmd.deck_raw_len) {
            /* marvin_session_deck_bytes(): its answer is kept (dv_tick) */
            deck_new_camera(s, node);
            const uint8_t *rb = cmd.deck_raw;
            const int slow_fwd = cmd.deck_raw_len == 4 && rb[0] == 0x00 && rb[1] == 0x20 && rb[2] == 0xc3 &&
                                 rb[3] >= 0x31 && rb[3] <= 0x37;
            const unsigned first = slow_fwd ? slow_first(s, rb[3]) : 0;
            if (rb[0] == 0x00)
                s->slow_manual = slow_fwd ? rb[3] : 0;
            memcpy(s->raw_cmd, cmd.deck_raw, cmd.deck_raw_len);
            if (slow_fwd)
                s->raw_cmd[3] = (uint8_t)first;   /* PLAY goes first: its answer counts */
            s->raw_len = cmd.deck_raw_len;
            s->raw_resp_len = 0;
            s->raw_waiting = 1;
            s->slow_play_sent = s->slow_fixed_sent = 0;
            marvin_slowtry_stop(&s->slow_try);
            if (slow_fwd)
                slow_send(s, node, first, 0);
            else
                deck_send_bytes(s, node, cmd.deck_raw, cmd.deck_raw_len, cmd.deck_raw_retries);
        } else if (cmd.deck_cmd == MARVIN_DECK_CMD_PLAY) {
            s->slow_manual = 0;
            deck_play(s, node, s->slow_play_button);
        } else {
            s->slow_manual = 0;
            deck_send(s, node, cmd.deck_cmd);
        }
    }
    pthread_mutex_unlock(&s->mtx);
    return 0;
}

/* Whether the deck's TIME CODE answer may set the displayed timecode: when no stream
 * is arriving (winding, stopped), or the HDV stream has none of its own (see hdv_tc_live).
 * Caller holds the session lock. */
static int deck_timecode_wanted(const marvin_session_t *s)
{
    return !s->signal || (s->stream_kind == MARVIN_KIND_HDV && !s->hdv_tc_live);
}

/* The slow play a capture plays in, tries or is about to play in (deck_slow_* of the snapshot).
 * Caller holds the lock. */
static void slow_status(const marvin_session_t *s, marvin_status_snapshot_t *out)
{
    if (!capture_active(s) || s->input != MARVIN_INPUT_DV)
        return;
    unsigned op = s->slow_play_sent ? s->slow_play_sent : s->slow_fixed_sent;
    int trial = s->slow_play_sent != 0, next = 0;
    if (!op && s->slow_start.phase == 2) {
        /* PLAY went out first, the slow one follows */
        op = s->slow_start.op;
        trial = s->slow_start_trial;
        next = 1;
    }
    if (op < 0x38 - MARVIN_SLOWTRY_MODES || op > 0x37)
        return;
    out->deck_slow_mode = (int)(0x38 - op);
    double v = trial ? marvin_slowtry_speed(&s->slow_try, (int)(0x37 - op)) : next ? 0 : s->slow_speed;
    out->deck_slow_speed = v > 0 ? v : 0;
    out->deck_slow_state = next ? MARVIN_SLOW_STATE_NEXT
                         : trial && s->slow_try.measuring ? MARVIN_SLOW_STATE_TRYING : MARVIN_SLOW_STATE_PLAYING;
}

static int retry_deck_state(marvin_deck_state_t d)
{
    switch (d) {
    case MARVIN_DECK_STOPPED: return MARVIN_RETRY_DECK_STOPPED;
    case MARVIN_DECK_PLAYING: return MARVIN_RETRY_DECK_PLAYING;
    case MARVIN_DECK_PAUSED: return MARVIN_RETRY_DECK_PAUSED;
    case MARVIN_DECK_REWINDING: return MARVIN_RETRY_DECK_BACK;
    case MARVIN_DECK_FAST_FORWARD: return MARVIN_RETRY_DECK_FORWARD;
    default: return MARVIN_RETRY_DECK_UNKNOWN;
    }
}

/* The retry engine's clock and deck (marvin_retry_tick()): sends what it asks for through
 * deck_send(), reports a change of what it does (MARVIN_EVT_RETRY), and while it winds back and
 * re-reads, stops the no-signal timer and the time limit. Caller holds the lock. */
static void retry_tick(marvin_session_t *s, uint16_t node, double now)
{
    marvin_retry_deck_t dk;
    memset(&dk, 0, sizeof(dk));
    dk.signal = s->signal;
    dk.tc_valid = s->deck_tc_valid && now - s->deck_tc_s < 1.5;
    dk.tc_frames = s->deck_tc_frames;
    dk.atn_valid = s->deck_atn_valid && now - s->deck_atn_s < 1.5;
    dk.atn = s->deck_atn;
    dk.atn_bf = s->deck_atn_bf;
    dk.cues = s->deck_cues;
    dk.at_start = s->retry_rew_s > 0 &&
                  marvin_deck_rewind_finished(s->deck, s->deck_busy || s->deck_q_valid,
                                              s->deck_cmd_done_s, s->retry_rew_s, now);
    /* (polled once a second; right after the command it can still be the state before it) */
    dk.winding = s->retry_rew_s > 0 && now - s->retry_rew_s > 1.5 && s->deck == MARVIN_DECK_REWINDING;
    /* only TRANSPORT STATE answers, with when they came (s->deck also follows command answers) */
    dk.state = s->retry_state;
    dk.state_t = s->retry_state_t < now ? s->retry_state_t : now;
    /* bus_reset stays 0: a bus reset during a capture ends it (dv_tick()'s bus watch), so no engine
     * lives through one */
    dk.cmd_failed = s->retry_cmd_failed;
    s->retry_cmd_failed = 0;
    dk.can_send = !s->deck_q_valid && !s->retry_cmd_inflight;
    const int slow_tape = s->capture_opts.slow_play && slow_on(s);
    dk.slow_now = s->slow_route && !s->slow_to_normal && s->slow_wait_log != 1 && !s->slow_start.phase && dv_slow_now(&s->slow);
    dk.slow = s->slow_route || (slow_tape && now - s->slow_sent_s < 2.0);
    retry_budget(s);
    marvin_retry_set_disk_free(s->retry, s->retry_disk_free);
    marvin_retry_set_slow(s->retry, slow_rereads(s), slow_searching(s),
                          !s->slow_manual && s->slow_try.chosen ? s->slow_try.speed[s->slow_try.chosen - 1] : 0);
    /* the other modes, for sections the one found does not mend; not where the user chose the speed */
    double speeds[MARVIN_RETRY_SLOW_MODES];
    for (int i = 0; i < MARVIN_RETRY_SLOW_MODES; i++)
        speeds[i] = marvin_slowtry_speed(&s->slow_try, i);
    const int modes = !s->slow_manual && s->slow_try.chosen && (slow_rereads(s) || (slow_tape && s->deck_slow_play != 0));
    marvin_retry_set_slow_modes(s->retry, modes ? s->slow_try.chosen - 1 : -1, speeds);
    marvin_retry_action_t a = marvin_retry_tick(s->retry, now, &dk);
    const int better = marvin_retry_slow_best(s->retry);
    if (better >= 0) {
        marvin_slowtry_take(&s->slow_try, better);
        marvin_logf(MARVIN_LOG_INFO, "session: slow motion: %s read this section better, used from now on\n",
                    marvin_slowtry_name(0x37 - (unsigned)better));
    }
    if ((a == MARVIN_RETRY_ACT_SEARCH || a == MARVIN_RETRY_ACT_SEARCH_FWD) && node) {
        /* PLAY with a search operand; one NOT_IMPLEMENTED retry: a deck without it says
         * so every time, and the engine tries the next (a REJECTED, the mechanism changing
         * mode, is asked again as long as for any command: marvin_deck_async_poll()) */
        unsigned op = marvin_retry_search_operand(s->retry);
        uint8_t b[4] = { 0x00, 0x20, 0xc3, (uint8_t)op };
        marvin_slowtry_stop(&s->slow_try);
        s->slow_play_sent = s->slow_fixed_sent = 0;
        deck_send_bytes(s, node, b, sizeof(b), 1);
        s->retry_cmd_inflight = 1;
        s->retry_rew_s = a == MARVIN_RETRY_ACT_SEARCH ? now : 0;
        s->retry_fwd_s = a == MARVIN_RETRY_ACT_SEARCH_FWD ? now : 0;
        marvin_logf(MARVIN_LOG_DEBUG, "session: retry: %s search (PLAY %02x)\n",
                    a == MARVIN_RETRY_ACT_SEARCH ? "reverse" : "forward", op);
    } else if (a == MARVIN_RETRY_ACT_CUE && node) {
        /* its own search to a place, answered once it is there */
        int64_t to;
        uint8_t b[8];
        const int track = marvin_retry_cue(s->retry, &to) == MARVIN_RETRY_CUE_TRACK;
        if (track)
            marvin_deck_build_cue_track((int32_t)to, s->deck_atn_bf, b);
        else
            marvin_deck_build_cue_tc(to, s->is_60hz ? 30 : 25, b);
        marvin_slowtry_stop(&s->slow_try);
        s->slow_play_sent = s->slow_fixed_sent = 0;
        deck_send_bytes(s, node, b, sizeof(b), 1);
        s->retry_cmd_inflight = 1;
        s->retry_rew_s = 0;
        s->retry_fwd_s = now;       /* (either way: polled as in a wind, and no stop on the way is the tape's start) */
        marvin_logf(MARVIN_LOG_DEBUG, "session: retry: search to %s %lld\n", track ? "track" : "timecode frame", (long long)to);
    } else if (a == MARVIN_RETRY_ACT_FF && node) {
        /* one NOT_IMPLEMENTED retry: without it the engine plays over the good tape */
        uint8_t b[8];
        const unsigned len = marvin_deck_build_cmd(MARVIN_DECK_CMD_FF, b);
        deck_send_bytes(s, node, b, len, 1);
        s->retry_cmd_inflight = 1;
        s->retry_rew_s = 0;
        s->retry_fwd_s = now;
        marvin_logf(MARVIN_LOG_DEBUG, "session: retry: fast forward\n");
    } else if (a == MARVIN_RETRY_ACT_PAUSE && node) {
        deck_send(s, node, MARVIN_DECK_CMD_PAUSE);
        s->retry_cmd_inflight = 1;
        s->retry_rew_s = s->retry_fwd_s = 0;
        marvin_logf(MARVIN_LOG_DEBUG, "session: retry: pause\n");
    } else if (a == MARVIN_RETRY_ACT_PLAY_ON) {
        /* (nothing to send if it plays at normal speed already: the deck had no slow mode to use, or its slow play
         * has not gone out yet: then it must not any more) */
        marvin_slowstart_stop(&s->slow_start);
        if (node && s->slow_route && !s->slow_to_normal) {
            deck_send(s, node, MARVIN_DECK_CMD_PLAY);
            s->retry_cmd_inflight = 1;
            marvin_logf(MARVIN_LOG_DEBUG, "session: retry: on at normal speed\n");
        } else if (node && slow_tape) {
            deck_play(s, node, 1);
            s->retry_cmd_inflight = 1;
            marvin_logf(MARVIN_LOG_DEBUG, "session: retry: on in the tape's slow mode\n");
        }
        s->retry_rew_s = s->retry_fwd_s = 0;
    } else if (a != MARVIN_RETRY_ACT_NONE && node) {
        marvin_deck_cmd_t cmd = a == MARVIN_RETRY_ACT_REW ? MARVIN_DECK_CMD_REW
                           : a == MARVIN_RETRY_ACT_PLAY ? MARVIN_DECK_CMD_PLAY : MARVIN_DECK_CMD_STOP;
        if (cmd == MARVIN_DECK_CMD_PLAY) {
            const int mode = marvin_retry_slow_mode(s->retry);
            if (mode >= 0)
                marvin_logf(MARVIN_LOG_DEBUG, "session: slow motion: this re-read in %s\n", marvin_slowtry_name(0x37 - (unsigned)mode));
            deck_play_mode(s, node, marvin_retry_plays_slow(s->retry) || slow_tape, mode);
        } else {
            deck_send(s, node, cmd);
        }
        s->retry_cmd_inflight = 1;
        s->retry_rew_s = a == MARVIN_RETRY_ACT_REW ? now : 0;
        s->retry_fwd_s = 0;
        /* (the engine's lines say when it winds and plays) */
        marvin_logf(a == MARVIN_RETRY_ACT_STOP ? MARVIN_LOG_INFO : MARVIN_LOG_DEBUG, "session: retry: %s\n",
                    a == MARVIN_RETRY_ACT_REW ? "rewind" : a == MARVIN_RETRY_ACT_PLAY ? "play" : "stop");
    }
    if (a != MARVIN_RETRY_ACT_NONE && s->retry_cmd_inflight) {
        /* its bytes: the answer to another command says nothing about it */
        s->retry_cmd_len = s->deck_q_valid ? s->deck_q_len : s->deck_async.cmd_len;
        if (s->retry_cmd_len > sizeof(s->retry_cmd))
            s->retry_cmd_len = sizeof(s->retry_cmd);
        memcpy(s->retry_cmd, s->deck_q_valid ? s->deck_q_cmd : s->deck_async.cmd, s->retry_cmd_len);
    }
    marvin_retry_stats_t rs;
    marvin_retry_get_stats(s->retry, &rs);
    const int paused = rs.waiting ? 2 : rs.paused;
    if ((int)rs.phase != s->retry_phase || paused != s->retry_paused) {
        if (rs.waiting && s->retry_paused != 2)
            marvin_logf(MARVIN_LOG_WARN, "session: retry: the deck could not be brought back: nothing is written until new tape comes\n");
        if (rs.paused && !s->retry_paused)
            marvin_logf(MARVIN_LOG_WARN, "session: retry: off for the rest of this capture: the deck did not follow\n");
        s->retry_paused = paused;
        s->retry_phase = (int)rs.phase;
        marvin_status_snapshot_t st;
        memset(&st, 0, sizeof(st));
        st.size = sizeof(st);
        slow_status(s, &st);
        st.retry_on = 1;
        st.retry_phase = (int)rs.phase;
        st.retry_attempt = rs.attempt;
        st.retry_attempts = rs.attempts;
        st.retry_held_s = rs.held_s;
        st.retry_section_s = rs.section_s;
        st.retry_bad = rs.bad_slots;
        st.retry_sections = rs.sections;
        st.retry_fixed = rs.sections_fixed;
        st.retry_partly = rs.sections_partly;
        st.retry_failed = rs.sections_failed;
        st.retry_whole_tape = rs.whole;
        st.retry_missing = rs.missing;
        st.retry_paused = paused;
        char text[MARVIN_TEXT_MAX];
        marvin_format_retry_status(&st, text, sizeof(text));
        marvin_logf(MARVIN_LOG_DEBUG, "session: %s\n", text);  /* the GUIs log the event below */
        marvin_logf(MARVIN_LOG_DEBUG, "session: retry: wind speed %.1fx, retry cycle %.1f s, "
                    "join gap %.1f s, %llu rewinds, %u bad; search %02x at %.1fx (%llu)\n", rs.rew_rate,
                    rs.cycle_s, rs.join_s, (unsigned long long)rs.rewinds, rs.bad_slots,
                    rs.search_op, rs.search_rate, (unsigned long long)rs.searches);
        s->retry_trace = rs.phase == MARVIN_RETRY_SEEKING ? 8 : 0;
        marvin_session_push_event(s, MARVIN_EVT_RETRY, (int32_t)rs.phase, text);
    }
    if (marvin_retry_busy(s->retry)) {
        /* winding back and re-reading is not "no signal", nor capture time */
        if (s->retry_busy_s > 0 && s->capture_start_s > 0)
            s->capture_start_s += now - s->retry_busy_s;
        s->retry_busy_s = now;
        s->last_data_s = now;
    } else {
        s->retry_busy_s = 0;
    }
}

/* While a capture writes: a line with the frame counters when errors or drops changed (at most
 * every 5 s), with what retry is doing, so the log shows when and while what they go up or down.
 * Caller holds the lock. */
static void log_counters(marvin_session_t *s, double now)
{
    if (!s->sink || !capture_active(s))
        return;
    if (s->frames_error == s->cnt_log_err && s->frames_dropped == s->cnt_log_drop)
        return;
    if (now - s->cnt_log_t < 5.0)
        return;
    char rt[96] = "";
    if (s->retry) {
        static const char *const ph[] = { "passing through", "holding a section", "winding back", "winding forward",
                                           "finding the section", "re-reading" };
        marvin_retry_stats_t rs;
        marvin_retry_get_stats(s->retry, &rs);
        unsigned p = (unsigned)rs.phase;
        snprintf(rt, sizeof(rt), "; retry %s", p < sizeof(ph) / sizeof(ph[0]) ? ph[p] : "?");
        if (rs.attempt)
            snprintf(rt + strlen(rt), sizeof(rt) - strlen(rt), " (attempt %d/%d)", rs.attempt,
                     rs.attempts);
    }
    marvin_logf(MARVIN_LOG_INFO, "session: counters: %llu frame(s) in the file, %llu with errors (%+lld), "
                "%llu dropped (%+lld) since the last line%s\n", (unsigned long long)s->frames,
                (unsigned long long)s->frames_error,
                (long long)s->frames_error - (long long)s->cnt_log_err,
                (unsigned long long)s->frames_dropped,
                (long long)s->frames_dropped - (long long)s->cnt_log_drop, rt);
    s->cnt_log_frames = s->frames;
    s->cnt_log_err = s->frames_error;
    s->cnt_log_drop = s->frames_dropped;
    s->cnt_log_t = now;
}

/* "Signal" for DV / HDV means data arrived recently (the hardware's tick and the replay loops).
 * Caller holds the lock. */
static void dv_signal_expire(marvin_session_t *s, double now)
{
    if (s->signal && now - s->last_data_s > 1.0) {
        s->signal = 0;
        s->hdv_tc_live = 0;
        marvin_session_push_event(s, MARVIN_EVT_INPUT_FORMAT, 0, NULL);
    }
}

static void dv_tick(void *user)
{
    dv_ctx_t *ctx = user;
    marvin_session_t *s = ctx->s;
    uint16_t node = s->dev.camera_node;
    const unsigned end_seq = s->capture_end_seq;

    if (handle_inline_commands(s, node)) {
        s->loop_stop = 1;
        return;
    }

    marvin_session_lock(s);
    double tnow = marvin_session_now();
    cam_look(s);
    if (!s->cam_loaded && retry_wanted(s))
        cam_load(s);
    if (s->cam_loaded && s->slow_try.first && !s->slow_try.tried && !s->slow_try.measuring && !retry_wanted(s)) {
        /* rewind and retry was switched off: slow play finds its speed by itself again */
        memset(&s->slow_try, 0, sizeof(s->slow_try));
        s->cam_loaded = 0;
    }
    log_counters(s, tnow);

    dv_signal_expire(s, tnow);

    /* Bus watch: a camera switched on or off (or a cable moved) resets the
     * bus. During a capture that ends the capture: the reset interrupts the
     * stream (frames are lost while the plug is connected again), and a loose
     * cable must not go unnoticed in a file that looks complete. */
    if ((s->state == MARVIN_STATE_READY || capture_active(s)) && !s->dv_rescan) {
        int rescan = 0, bus_changed = 0;
        if (ctx->bus_pending) {
            uint32_t v;
            if (p1394_reg_read_poll(&s->link, P1394_OHCI_SELF_ID_COUNT, &v)) {
                ctx->bus_pending = 0;
                if (marvin_dvlink_bus_watch(&ctx->bus_watch, v, tnow - s->stream_start_s)) {
                    s->dv_rescan_retries = 0;
                    rescan = 1;
                    bus_changed = 1;
                }
            } else if (tnow - ctx->bus_poll_s > 1.0) {
                ctx->bus_pending = 0;
            }
        } else if (tnow - ctx->bus_poll_s >= 0.5) {
            ctx->bus_poll_s = tnow;
            ctx->bus_pending = 1;
            p1394_reg_read_begin(&s->link, P1394_OHCI_SELF_ID_COUNT);
        }
        /* another node is on the bus but did not answer: it was probably
         * still starting up when we looked. Look again a few times. */
        if (!rescan && !s->dev.camera_node && s->dev.node_count > 1 &&
            s->dv_rescan_retries < 5 && tnow - s->stream_start_s > 2.0) {
            s->dv_rescan_retries++;
            rescan = 1;
        }
        /* only a capture that is under way (file open, or the deck rewinding
         * for it); one still waiting for its first frame just waits on */
        if (bus_changed && (s->capture_began || s->rewind_before_capture)) {
            capture_end(s, MARVIN_STOP_CAMERA_LOST,
                        "the FireWire connection to the camera was interrupted (cable moved or "
                        "camera switched off)", 0);
            set_state(s, MARVIN_STATE_READY);
        }
        if (rescan) {
            s->dv_rescan = 1;
            s->reconnecting = 1;
            s->loop_stop = 1;
            snprintf(s->step_text, sizeof(s->step_text),
                     "The FireWire bus changed; looking for the camera again");
            s->progress_pct = -1;
        }
    }

    if (s->deck_busy) {
        marvin_deck_async_status_t st = marvin_deck_async_poll(&s->deck_async, marvin_session_now());
        if (st == MARVIN_DECK_ASYNC_DONE || st == MARVIN_DECK_ASYNC_FAILED) {
            s->deck_busy = 0;
            /* a transport command, not a status query: when it was accepted. One the deck
             * refused or never answered did not move the tape; above all a REW that failed
             * must not let the deck's "stopped" pass for the tape's start. */
            if (s->deck_async.cmd[0] == 0x00 && st == MARVIN_DECK_ASYNC_DONE)
                s->deck_cmd_done_s = marvin_session_now();
            if (s->raw_waiting && s->deck_async.cmd_len == s->raw_len &&
                memcmp(s->deck_async.cmd, s->raw_cmd, s->raw_len) == 0) {
                /* marvin_session_deck_bytes()'s command: what the deck said */
                int n = s->deck_async.resp_len;
                if (n > (int)sizeof(s->raw_resp))
                    n = (int)sizeof(s->raw_resp);
                if (n > 0)
                    memcpy(s->raw_resp, s->deck_async.resp, (size_t)n);
                s->raw_resp_len = n;
                s->raw_waiting = 0;
                s->raw_done_seq = s->raw_seq;
            }
            if (!s->probe_inflight && marvin_deck_is_state_query(s->deck_async.cmd, s->deck_async.cmd_len)) {
                /* a failed poll keeps the last state shown (a deck shown "stopped" while it plays,
                 * 2026-12-18): say so, once per run of failures, and how many when it answers */
                int r = marvin_deck_pollfail_note(&s->state_pollfail, st == MARVIN_DECK_ASYNC_FAILED);
                if (r > 0)
                    marvin_logf(MARVIN_LOG_WARN,
                                "session: the deck %s the TRANSPORT STATE poll (%s); the deck state shown "
                                "stays %s until it answers\n",
                                marvin_deck_fail_text(s->deck_async.resp_len),
                                marvin_deck_answer_name(s->deck_async.resp, s->deck_async.resp_len),
                                marvin_deck_state_name(s->deck));
                else if (r < 0)
                    marvin_logf(MARVIN_LOG_INFO, "session: the deck answers the TRANSPORT STATE poll again, "
                                "after %d failed poll%s\n", -r, r == -1 ? "" : "s");
            }
            const int slow_refused = st == MARVIN_DECK_ASYNC_FAILED && s->slow_play_sent && !s->deck_q_valid &&
                                     s->deck_async.cmd[0] == 0x00 && s->deck_async.cmd[2] == 0xc3 &&
                                     s->deck_async.cmd[3] == s->slow_play_sent;
            /* the same for the speed of the options (slow_play_speed), in a capture */
            const int fixed_refused = st == MARVIN_DECK_ASYNC_FAILED && s->slow_fixed_sent && !s->deck_q_valid &&
                                      capture_active(s) && s->deck_async.cmd[0] == 0x00 &&
                                      s->deck_async.cmd[2] == 0xc3 && s->deck_async.cmd[3] == s->slow_fixed_sent;
            const int retry_cmd = s->deck_async.cmd_len == s->retry_cmd_len && memcmp(s->deck_async.cmd, s->retry_cmd, s->retry_cmd_len) == 0;
            const int retry_queued = s->deck_q_valid && s->deck_q_len == s->retry_cmd_len && memcmp(s->deck_q_cmd, s->retry_cmd, s->retry_cmd_len) == 0;
            if (s->deck_async.cmd[0] == 0x00 && s->retry_cmd_inflight && !retry_cmd && !retry_queued)
                s->retry_cmd_inflight = 0;      /* another command took its place in the queue: no answer to it will come */
            if (s->deck_async.cmd[0] == 0x00 && s->retry_cmd_inflight && retry_cmd && !slow_refused && !fixed_refused) {
                /* the retry's REW / PLAY / STOP: refused or not answered, it must know */
                s->retry_cmd_inflight = 0;
                if (st == MARVIN_DECK_ASYNC_FAILED)  /* NOT IMPLEMENTED / REJECTED, or nothing came */
                    s->retry_cmd_failed = s->deck_async.resp_len < 1 ? MARVIN_RETRY_CMD_NO_ANSWER
                                                                     : MARVIN_RETRY_CMD_REFUSED;
            }
            if (s->deck_async.cmd[0] == 0x00 && st == MARVIN_DECK_ASYNC_FAILED)
                marvin_slowstart_stop(&s->slow_start);
            if (s->deck_async.cmd[0] == 0x00 && st == MARVIN_DECK_ASYNC_FAILED) {
                uint8_t rew[8];
                unsigned rl = marvin_deck_build_cmd(MARVIN_DECK_CMD_REW, rew);
                int was_rew = s->deck_async.cmd_len == rl && memcmp(s->deck_async.cmd, rew, rl) == 0;
                /* a search the retry tries: a deck without it says so, no warning */
                const int back = s->deck_async.cmd[2] == 0xc3 && s->deck_async.cmd[3] >= 0x49 &&
                                 s->deck_async.cmd[3] <= 0x4f;
                const int fwd = s->deck_async.cmd[2] == 0xc3 && s->deck_async.cmd[3] >= 0x39 &&
                                s->deck_async.cmd[3] <= 0x3f;
                int probe = back || fwd;
                marvin_logf(probe ? MARVIN_LOG_INFO : MARVIN_LOG_WARN, "session: the deck %s the command %02x %02x%s\n",
                            marvin_deck_fail_text(s->deck_async.resp_len),
                            s->deck_async.cmd[2], s->deck_async.cmd[3],
                            back ? " (reverse search: not on this deck, the retry tries the next / REW)"
                            : fwd ? " (forward search: not on this deck, the retry does without)" : "");
                if (was_rew && s->rewind_before_capture)
                    s->rewind_failed = 1;
            }
            if (s->probe_inflight) {
                /* what the deck supports (marvin_deck_probe()) */
                int i = s->probe_next - 1;
                s->probe_inflight = 0;
                if (i >= 0 && i < (int)(sizeof(s->probe_res) / sizeof(s->probe_res[0])))
                    marvin_deck_probe_answer(i, st == MARVIN_DECK_ASYNC_DONE, s->deck_async.resp,
                                             s->deck_async.resp_len, s->probe_res[i], sizeof(s->probe_res[i]));
                s->deck_speed_missing = marvin_deck_speeds_answer(s->deck_speed_missing, s->deck_async.cmd,
                                                                  s->deck_async.resp, s->deck_async.resp_len);
                if (i == MARVIN_DECK_PROBE_SLOW && s->deck_async.resp_len >= 4 &&
                    (s->deck_async.resp[0] == 0x0c || s->deck_async.resp[0] == 0x08)) {
                    s->deck_slow_play = s->deck_async.resp[0] == 0x0c;
                    marvin_logf(MARVIN_LOG_INFO, "session: the deck %s slow motion\n",
                                s->deck_slow_play ? "has" : "has no");
                }
                if (s->deck_async.cmd[0] == 0x02 && s->deck_async.resp_len >= 4 && (s->deck_async.cmd[2] == 0x51 || s->deck_async.cmd[2] == 0x52)) {
                    const int kind = s->deck_async.cmd[2] == 0x51 ? MARVIN_RETRY_CUE_TC : MARVIN_RETRY_CUE_TRACK;
                    s->deck_cues = s->deck_async.resp[0] == 0x0c ? s->deck_cues | kind : s->deck_cues & ~kind;
                }
                if (i == MARVIN_DECK_PROBE_EJECT) {
                    s->deck_can_eject = st == MARVIN_DECK_ASYNC_DONE && s->deck_async.resp_len >= 4 &&
                                        s->deck_async.resp[0] == 0x0c;
                    marvin_logf(MARVIN_LOG_INFO, "session: the deck %s eject on command\n",
                                s->deck_can_eject ? "can" : "cannot");
                }
                if (s->probe_next >= marvin_deck_probe_count()) {
                    marvin_logf(MARVIN_LOG_INFO, "session: what the deck supports (SPECIFIC INQUIRY, status):\n");
                    for (int k = 0; k < marvin_deck_probe_count(); k++)
                        marvin_logf(MARVIN_LOG_INFO, "session:   %-36s %s\n", marvin_deck_probe(k)->name,
                                    s->probe_res[k]);
                }
            } else if (s->deck_async.cmd[0] == 0x00 && (s->deck_async.cmd[2] == 0x51 || s->deck_async.cmd[2] == 0x52)) {
                /* it was told to search to a place: the state polls say when it is there */
            } else if (s->deck_async.cmd[2] == 0x51) {
                /* TIME CODE answer: the tape position, shown while no DV/HDV stream
                 * carries its own timecode (winding, stopped). A refusal (many camcorders
                 * when stopped, or in blank tape) ends the asking after a wind just the same. */
                marvin_deck_timecode_t tc;
                int tc_ok = st == MARVIN_DECK_ASYNC_DONE &&
                            marvin_deck_parse_timecode(s->deck_async.resp, s->deck_async.resp_len, &tc) == 0;
                if (tc_ok && deck_timecode_wanted(s))
                    marvin_deck_format_timecode(s->timecode, sizeof(s->timecode), tc.hour, tc.minute,
                                                tc.second, tc.frame, tc.drop_frame, tc_ntsc_rate(s));
                if (tc_ok) {
                    /* the tape position for the retry (where to stop winding, HDV sections); AUX-V's is newer, while it comes */
                    const double at = marvin_session_now();
                    if (at - s->auxv_tc_s > 1.0) {
                        s->deck_tc_valid = 1;
                        s->deck_tc = tc;
                        s->deck_tc_frames = marvin_retry_tc_frames(tc.hour, tc.minute, tc.second, tc.frame,
                                                                   s->is_60hz ? 29.97 : 25.0);
                        s->deck_tc_s = at;
                    }
                    marvin_rewlearn_tc(&s->rew_learn, at, tc.hour * 3600.0 + tc.minute * 60.0 + tc.second + tc.frame / (s->is_60hz ? 30.0 : 25.0));
                }
                if (s->deck != MARVIN_DECK_REWINDING && s->deck != MARVIN_DECK_FAST_FORWARD)
                    s->tc_after_wind = 0;
            } else if (s->deck_async.cmd[2] == 0x52) {
                /* ABSOLUTE TRACK NUMBER, for the retry (a refusal in blank tape is a REJECTED: only NOT IMPLEMENTED means that it has none) */
                if (marvin_deck_parse_track(s->deck_async.resp, s->deck_async.resp_len, &s->deck_atn, &s->deck_atn_bf) == 0) {
                    s->deck_atn_valid = 1;
                    s->deck_atn_refused = 0;
                    s->deck_atn_s = marvin_session_now();
                    marvin_rewlearn_track(&s->rew_learn, s->deck_atn_s, dv_subcode_track_signed(s->deck_atn), s->deck_atn_bf);
                } else if (s->deck_async.resp_len > 0 && s->deck_async.resp[0] == 0x08 && ++s->deck_atn_refused == 2) {
                    marvin_logf(MARVIN_LOG_INFO, "session: retry: the deck does not tell the track number: not asked again\n");
                }
            } else if (st == MARVIN_DECK_ASYNC_DONE && s->deck_async.resp_len >= 4 &&
                       s->deck_async.resp[0] != 0x08 && s->deck_async.cmd[2] != 0xc1 &&
                       s->deck_async.cmd[0] != 0x02) {
                /* (nor to a SPECIFIC INQUIRY: it echoes the command it was asked about) */
                /* (not the answer to an eject: that echoes the command, the poll tells what follows) */
                /* (A NOT_IMPLEMENTED (08) answer echoes the command; it says nothing about the state.) */
                marvin_deck_state_t prev = s->deck;
                uint8_t op = s->deck_async.resp[2], mode = s->deck_async.resp[3];
                s->deck = marvin_deck_state_from_avc(op, mode);
                if (marvin_deck_is_state_query(s->deck_async.cmd, s->deck_async.cmd_len)) {
                    s->retry_state = retry_deck_state(s->deck);
                    s->retry_state_t = marvin_session_now();
                }
                if ((prev == MARVIN_DECK_REWINDING || prev == MARVIN_DECK_FAST_FORWARD) &&
                    s->deck != MARVIN_DECK_REWINDING && s->deck != MARVIN_DECK_FAST_FORWARD)
                    s->tc_after_wind = 1;
                /* the poll answers once or twice a second: an event per answer would fill the
                 * queue with the same state and push the rare ones (a file closed, the capture
                 * ended) out of it */
                if (s->deck == MARVIN_DECK_NO_TAPE) {
                    marvin_tapesys_reset(&s->tapesys);  /* the next tape may be warned about again */
                    marvin_tapespeed_reset(&s->tapespeed);
                }
                if (s->deck != prev)
                    marvin_session_push_event(s, MARVIN_EVT_DECK, (int32_t)s->deck, NULL);
            }
            if (s->deck_q_valid) {
                marvin_slowstart_t start = s->slow_start;  /* ended when it was queued, if it had to be */
                s->deck_q_valid = 0;
                deck_send_bytes(s, node, s->deck_q_cmd, s->deck_q_len, s->deck_q_retries);
                s->slow_start = start;
            } else if (slow_refused) {
                slow_try_act(s, marvin_slowtry_refused(&s->slow_try));
            } else if (fixed_refused) {
                marvin_logf(MARVIN_LOG_WARN, "session: slow motion: the deck refuses %s, looking for another speed\n",
                            marvin_slowtry_name(s->slow_manual));
                s->slow_manual = 0;
                deck_play(s, node, 1);
            }
        }
    } else if (node && (!s->eject_asked || s->eject_node != node ||
                        (s->probe_next < marvin_deck_probe_count() &&
                         !(s->retry && marvin_retry_busy(s->retry))))) {
        /* Once per camera: what the deck supports (eject first: the Eject button). SPECIFIC
         * INQUIRY is answered, never acted on (AV/C General 4.1, 8.3.2); one per idle slot. */
        deck_new_camera(s, node);
        const marvin_deck_probe_t *p = marvin_deck_probe(s->probe_next++);
        s->probe_inflight = 1;
        marvin_deck_async_start_bytes(&s->deck_async, &s->link, node, p->cmd, p->len, 1,
                                      marvin_session_now());
        s->deck_busy = 1;
    } else if (node) {
        /* ~1 Hz transport-state poll (async); drives rewind/BOT detection. While
         * the tape winds (and once more after it stopped) with no DV stream to
         * read the timecode from, every other poll asks the deck's TIME CODE
         * instead, so the timecode display follows the tape (2 Hz polling). A
         * retry asks for the ABSOLUTE TRACK NUMBER, too, in turn with the two. */
        double now = marvin_session_now();
        int winding = s->deck == MARVIN_DECK_REWINDING || s->deck == MARVIN_DECK_FAST_FORWARD;
        /* HDV that carries no timecode of its own: ask the deck while it plays, too */
        /* (with retry also where AUX-V has it: the retry engine learns from the deck's answers) */
        int hdv_from_deck = s->signal && s->stream_kind == MARVIN_KIND_HDV &&
                            (!s->hdv_tc_live || (s->hdv_tc_live == HDV_TC_AUXV && s->retry));
        /* a retry winding: where the tape is, as often as the deck answers (it decides when
         * to PLAY, and measures the wind speed) */
        int retry_wind = s->retry && (s->retry_rew_s > 0 || s->retry_fwd_s > 0) && marvin_retry_busy(s->retry);
        /* a script's --seek: where the tape is, as often as for a retry, while no pictures say it */
        int seek = s->seek_active;
        /* ... and by what track number: while it winds, while the place is looked for after it, and now and then while HDV plays, whose stream has none
         * (a DV frame carries its own) */
        marvin_retry_stats_t rs;
        memset(&rs, 0, sizeof(rs));
        if (s->retry && s->deck_atn_refused < 2)
            marvin_retry_get_stats(s->retry, &rs);
        const int retry_seek = rs.phase == MARVIN_RETRY_SEEKING || rs.waiting;
        /* (the rewind before a capture with retry tells how the deck winds: rewind_teaches()) */
        const int learn = s->rew_learn.active && s->rewind_before_capture && s->rewind_rest_s <= 0;
        const int want_atn = (s->retry || learn) && s->deck_atn_refused < 2 &&
                             (learn || retry_wind || retry_seek || (s->signal && s->stream_kind == MARVIN_KIND_HDV && now - s->deck_atn_asked_s > 2.0));
        /* (three in turn: a little faster, so that TIME CODE comes as often as before) */
        double period = retry_wind && want_atn ? 0.13 : retry_wind || seek || learn ? 0.2 : winding || hdv_from_deck || retry_seek ? 0.5 : 1.0;
        if (now - s->last_transport_poll_s > period) {
            s->last_transport_poll_s = now;
            int want_tc = (!s->signal && (winding || s->tc_after_wind || seek)) || hdv_from_deck || retry_wind || learn;
            marvin_deck_query_t q = s->poll_next;
            if (q == MARVIN_DECK_QUERY_TIMECODE && !want_tc)
                q = MARVIN_DECK_QUERY_TRACK;
            if (q == MARVIN_DECK_QUERY_TRACK && !want_atn)
                q = MARVIN_DECK_QUERY_STATE;
            if (q == MARVIN_DECK_QUERY_TRACK)
                s->deck_atn_asked_s = now;
            s->poll_next = (marvin_deck_query_t)((q + 1) % MARVIN_DECK_QUERIES);
            marvin_deck_async_start_query(&s->deck_async, &s->link, node, q, now);
            s->deck_busy = 1;
        }
    }

    if (s->retry && s->state == MARVIN_STATE_CAPTURING)
        retry_tick(s, node, tnow);
    slow_start_tick(s, node);
    if (s->slow_reenc >= 6 && s->slow_manual && node && s->state == MARVIN_STATE_CAPTURING) {
        marvin_logf(MARVIN_LOG_WARN, "session: slow motion: %s: " SLOW_REENC_TEXT "; looking for another speed\n",
                    marvin_slowtry_name(s->slow_manual));
        s->slow_manual = s->slow_reenc = 0;
        deck_play(s, node, 1);
    }
    slow_clock(s, tnow);

    /* the capture time: it stands still while the deck winds back and re-reads for a retry
     * (retry_tick() moves capture_start_s on by that time) */
    if (s->state == MARVIN_STATE_CAPTURING && s->capture_start_s > 0)
        s->elapsed_s = marvin_session_now() - s->capture_start_s;
    s->idle_s = marvin_session_now() - idle_since(s);
    closer_collect_counts(s);
    if (s->writer) {
        marvin_writer_stats_t wst;
        marvin_writer_get_stats(s->writer, &wst);
        s->writer_backlog = wst.backlog_bytes;
        s->writer_backlog_max = wst.backlog_high_water;
        /* wst.bytes_pushed is raw, pre-encode bytes queued to the writer --
         * for sink_ffv1 that's uncompressed YUYV+PCM, many times the actual
         * FFV1-compressed file size. Prefer the sink's own count of bytes
         * actually written to disk when it tracks one. */
        if (s->sink && s->sink->get_status) {
            marvin_sink_status_t sst;
            s->sink->get_status(s->sink, &sst);
            s->bytes_written = sst.bytes_written;
            if (sst.encoder_behind && !s->encoder_behind_logged) {
                /* the queue in front of the disk writer absorbs it; if it stays behind that
                 * fills and the capture ends (MARVIN_STOP_DISK_SLOW) */
                s->encoder_behind_logged = 1;
                marvin_logf(MARVIN_LOG_WARN, "session: the encoder of %s is falling behind the capture\n",
                            s->current_file);
            }
        } else {
            s->bytes_written = wst.bytes_pushed;
        }
        file_announce(s);
        rate_sample(s);
    }
    if (s->writer || s->open_fail_pending)
        capture_guard(s, auto_stop_node(s, node));

    /* No-signal stop (idle_stop_minutes) and total-time stop (max_duration_minutes).
     * The no-signal timeout is also how the end of the tape is noticed. Either one ends the
     * capture, and a capture that drives the deck stops the deck. Neither runs while a retry
     * winds back and re-reads (retry_tick()). */
    int duration_stop = s->capture_opts.max_duration_minutes > 0 &&
                         s->elapsed_s > s->capture_opts.max_duration_minutes * 60.0;
    int idle_stop = s->capture_opts.idle_stop_minutes > 0 && s->idle_s > idle_limit_s(s);
    /* a capture that pressed PLAY itself and still waits for its first frame (black tape,
     * or none at all) gives up after the same no-signal timeout */
    if (waiting_first_frame(s) && idle_stop) {
        char mins[32], detail[MARVIN_TEXT_MAX];
        minutes_text((int)(idle_limit_s(s) / 60), mins, sizeof(mins));
        snprintf(detail, sizeof(detail), "there was no camera or deck signal for %s", mins);
        capture_end(s, MARVIN_STOP_NO_SIGNAL, detail, auto_stop_node(s, node));
        set_state(s, MARVIN_STATE_READY);
    }
    if (s->state == MARVIN_STATE_CAPTURING && (idle_stop || duration_stop)) {
        /* the last frame goes into the file that is ending (the lock is released for it; only
         * this thread changes the state, but the frame's own units can end the capture) */
        marvin_session_unlock(s);
        dv_reasm_restart(ctx);
        marvin_session_lock(s);
    }
    /* Did the deck leave PLAY by itself (marvin_tapeend.h)? For the snapshot (a script's tape-end)
     * and, below, the end of an "Automatic rewind & capture". */
    {
        double tn = marvin_session_now();
        int fwd = s->signal && tn - s->last_data_s < 1.5 && !s->playdir.dropping;
        marvin_tapeend_observe(&s->tapeend, tn, s->deck, fwd, s->playdir.dropping);
    }
    int tape_end_stop = 0;
    /* `ended` is set only once leaving PLAY lasted MARVIN_TAPEEND_SETTLE_S without forward play
     * in between (a still-frame blip of damaged tape is not the end), so no wait of our own here */
    if (s->state == MARVIN_STATE_CAPTURING && s->capture_opts.start_deck && s->tapeend.ended) {
        /* A section held at the end is re-read first: the retry sees the recording end (no
         * signal for 2 s) and winds back, which starts this over; it ends the capture when the
         * retry is idle again. */
        marvin_retry_stats_t rs;
        memset(&rs, 0, sizeof(rs));
        if (s->retry)
            marvin_retry_get_stats(s->retry, &rs);
        tape_end_stop = !s->retry || rs.phase == MARVIN_RETRY_IDLE;
    }
    if (s->state == MARVIN_STATE_CAPTURING && (idle_stop || duration_stop)) {
        char mins[32], detail[MARVIN_TEXT_MAX];
        if (idle_stop) {
            minutes_text((int)(idle_limit_s(s) / 60), mins, sizeof(mins));
            snprintf(detail, sizeof(detail), "there was no camera or deck signal for %s", mins);
        } else {
            minutes_text(s->capture_opts.max_duration_minutes, mins, sizeof(mins));
            snprintf(detail, sizeof(detail), "the time limit of %s was reached", mins);
        }
        capture_end(s, idle_stop ? MARVIN_STOP_NO_SIGNAL : MARVIN_STOP_TIME_LIMIT, detail,
                    auto_stop_node(s, node));
        set_state(s, MARVIN_STATE_READY);
    } else if (tape_end_stop) {
        /* the camera stopped or rewound by itself: the end of the tape. No STOP from us: it
         * already left PLAY, and a rewind it started on its own is left to finish. */
        marvin_logf(MARVIN_LOG_INFO, "session: the deck left PLAY by itself (now %s): the end of the tape\n",
                    s->deck == MARVIN_DECK_REWINDING ? "rewinding" : s->deck == MARVIN_DECK_STOPPED ? "stopped"
                    : s->deck == MARVIN_DECK_NO_TAPE ? "no tape" : "not playing forward");
        capture_end(s, MARVIN_STOP_END_OF_TAPE,
                    s->deck == MARVIN_DECK_REWINDING ? "the camera rewound the tape by itself"
                    : s->deck == MARVIN_DECK_NO_TAPE  ? "the tape was ejected"
                                                   : "the camera stopped at the end of the recording",
                    0);
        set_state(s, MARVIN_STATE_READY);
    } else if (s->state == MARVIN_STATE_REWINDING && s->rewind_before_capture && s->rewind_failed) {
        /* The deck refused the REW or did not answer it (after the retries): the tape is not
         * at its start. Playing from here would capture the wrong part of the tape, so the
         * capture ends and says why. */
        s->rewind_failed = 0;
        capture_end(s, MARVIN_STOP_ERROR,
                    "the camera did not rewind the tape (it refused the command, did not answer or stayed busy)",
                    auto_stop_node(s, node));
        set_state(s, MARVIN_STATE_READY);
    } else if (s->state == MARVIN_STATE_REWINDING && s->rewind_before_capture) {
        /* Rewind finished (BOT). A status query answered within a moment of
         * the REW command can still report the old "stopped", so the deck must
         * also have had a few seconds since REW was acknowledged. It then rests for
         * MARVIN_DECK_REWIND_REST_S (still REWINDING) before PLAY.
         * "Automatic rewind & capture": maybe_begin_capture() sends PLAY and opens the file
         * once the stream kind is known; READY meanwhile, as for any capture that is waiting
         * for its first data. */
        double tn = marvin_session_now(), rest_was = s->rewind_rest_s;
        int finished = marvin_deck_rewind_finished(s->deck, s->deck_busy || s->deck_q_valid,
                                                   s->deck_cmd_done_s, s->rewind_wait_start_s, tn);
        int rested = marvin_deck_rewind_rested(s->deck, finished, &s->rewind_rest_s, tn);
        if (rest_was <= 0 && s->rewind_rest_s > 0) {
            marvin_logf(MARVIN_LOG_INFO, "session: the tape is rewound; PLAY follows in %.1f s\n",
                        MARVIN_DECK_REWIND_REST_S);
            rewind_teaches(s);
        }
        if (rested) {
            marvin_logf(MARVIN_LOG_INFO, "session: sending PLAY, waiting for the first picture\n");
            s->rewind_before_capture = 0;
            s->rewind_done = 1;
            set_state(s, MARVIN_STATE_READY);
            maybe_begin_capture(s, node);
        }
    }
    marvin_session_unlock(s);
    /* a capture that ended without the flush above (Stop, an error): see dv_reasm_discard() */
    if (s->capture_end_seq != end_seq)
        dv_reasm_discard(ctx);
}

/* ========================================================================
 * DV/HDV bring-up and persistent streaming
 * ==================================================================== */

static int replay_run(marvin_session_t *s); /* forward decl, see below */

static void dv_units_usb_loss(void *user)
{
    marvin_dvunits_usb_loss(user);
}

/* The DV link's records into the unit assembler (worker thread, without the lock: the units'
 * callbacks take it). */
static void dv_units_record(void *user, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len)
{
    marvin_dvunits_record(user, stream, rtype, p, len);
}

#define DV_SERVICE_MS 10u     /* one turn of the DV loop: pump, records, tick */
#define DV_TAKE_RECORDS 500u  /* ... at most so many records: 2 frames, more only wait when it is behind */

/* From a transport command to the first picture: a deck threads the tape and gets up to speed. */
#define DV_QUIET_S 12.0

/* The deck sends nothing now, and should not: it winds, or a command of ours has not brought pictures yet. No reason for the
 * IR watchdog to restart the receive. Caller holds the lock. */
static int dv_quiet(const marvin_session_t *s, double now, double data_t)
{
    return s->deck == MARVIN_DECK_REWINDING || s->deck == MARVIN_DECK_FAST_FORWARD || (s->retry && (s->retry_rew_s > 0 || s->retry_fwd_s > 0)) ||
           (s->tapeend.cmd_t > data_t && now - s->tapeend.cmd_t < DV_QUIET_S);
}

/* One pass of the DV loop on a running link: records -> units, the bus served, the watchdog, the
 * session's tick (dv_tick: commands, deck, bus watch, stop rules). Returns 0 when loop_stop asked
 * it to end, -1 when the link is gone. */
static int dv_loop(marvin_session_t *s, dv_ctx_t *ctx)
{
    double data_t = 0;      /* the last records (last_data_s goes on while a retry winds) */
    while (!s->loop_stop) {
        /* the bus first: an FCP response the camera wrote waits for our write response (it retries
         * until it gets one), so owed responses go out before the records and the watchdog's I2C
         * reads (marvin_dvlink_service with 0 ms: one read of the event drain, then the AT queue) */
        if (marvin_dvlink_service(s->dvlink, 0) < 0)
            return -1;
        unsigned n = marvin_dvlink_take_iso(s->dvlink, dv_units_record, dv_units_usb_loss, ctx->units, DV_TAKE_RECORDS);
        if (n) {
            marvin_session_lock(s);
            s->last_data_s = data_t = marvin_session_now();
            marvin_session_unlock(s);
        } else if (marvin_dvlink_service(s->dvlink, DV_SERVICE_MS) < 0) {
            return -1;
        }
        marvin_session_lock(s);
        const int quiet = dv_quiet(s, marvin_session_now(), data_t);
        marvin_session_unlock(s);
        int wd = marvin_dvlink_watchdog(s->dvlink, quiet);
        if (marvin_session_now() - s->devbuf_t >= 1.0) {
            /* the FW3226 IR FIFO's overflows (9b, counted by the IR watchdog's 1 s poll) */
            marvin_dvlink_stats_t ls;
            marvin_dvlink_get_stats(s->dvlink, &ls);
            int bp = -1;
            if (marvin_dvlink_take_backpressure(s->dvlink, &bp) != 0)
                bp = -1;
            marvin_session_lock(s);
            uint64_t pos = devbuf_begin(s, 2, s->frames);
            marvin_devbuf_feed_dv(&s->devbuf, pos, ls.wd.resyncs,
                                  ls.fpkt.stream[MARVIN_FPKT_ST_ISO].fillq, bp);
            usb_rate_feed(s, ls.usb_bytes);
            marvin_session_unlock(s);
        }
        if (wd > 0)
            marvin_dvunits_ir_restart(ctx->units);  /* the open frame never merged across the gap */
        else if (wd < 0)
            return -1;
        dv_tick(ctx);
    }
    return 0;
}

static void do_run_dv(marvin_session_t *s)
{
    if (s->is_replay) {
        replay_run(s);
        return;
    }

    if (s->asrc_ctx) {
        /* analog -> DV: the analog source goes first (the image changes) */
        s->asrc->close(s->asrc_ctx);
        s->asrc_ctx = NULL;
    }
    s->analog_valid = 0;
    marvin_hw_status_t pst = session_load_mode(s, MARVIN_HW_MODE_DV);
    if (pst != MARVIN_HW_OK) {
        set_init_error(s, pst);
        return;
    }
    marvin_hw_lock_update(s->lock, MARVIN_HW_LOCK_READY, s->dev.guid_hi, s->dev.guid_lo);

    /* switched away while we were bringing the device up: don't start a stream */
    marvin_session_lock(s);
    int abandoned = superseded(s);
    marvin_session_unlock(s);
    if (abandoned)
        return;

    if (!s->dvlink) {
        marvin_dvlink_cfg_t lc;
        memset(&lc, 0, sizeof(lc));
        lc.dev = &s->dev;
        lc.bu = &s->bu;
        lc.link = &s->link;
        marvin_hw_usbq_t q;
        marvin_session_usbq(MARVIN_HW_MODE_DV, &q);
        lc.transfers = q.transfers;
        lc.transfer_bytes = q.transfer_bytes;
        s->dvlink = marvin_dvlink_new(&lc);
    }
    dv_ctx_t ctx = { .s = s };
    marvin_dvunits_out_t out = { .write = dv_write_cb, .on_unit = dv_on_unit, .on_loss = dv_on_loss, .user = &ctx };
    marvin_dvunits_t *units = s->dvlink ? marvin_dvunits_new(&out) : NULL;
    if (!s->dvlink || !units) {
        marvin_dvunits_free(units);
        worker_error(s, MARVIN_ERR_NOMEM, "not enough memory for the DV/HDV stream");
        return;
    }
    ctx.units = units;

    /* One pass per look at the 1394 bus. A change of topology (camera switched on or off, cable
     * moved) sends us round again: IR stopped, the camera looked for and connected afresh. */
    for (int first = 1;; first = 0) {
        char why[MARVIN_TEXT_MAX] = "";
        if (marvin_dvlink_up(s->dvlink, why, sizeof(why)) != 0) {
            if (!marvin_hw_device_responds(&s->dev)) {
                stream_failed(s, -1);
            } else {
                char m[MARVIN_TEXT_MAX + 32];
                snprintf(m, sizeof(m), "FireWire did not start: %s", why);
                worker_error(s, MARVIN_ERR_USB, m);
            }
            break;
        }
        int src = marvin_dvlink_find_source(s->dvlink);
        if (src < 0 || marvin_dvlink_ir_start(s->dvlink) != 0) {
            worker_error(s, MARVIN_ERR_USB, "the FireWire receive could not be started");
            marvin_dvlink_down(s->dvlink);
            break;
        }
        marvin_session_lock(s);
        s->camera_present = s->dev.camera_node ? 1 : 0;
        s->cam_seen = 0;
        if (!s->camera_present) {
            s->deck = MARVIN_DECK_UNKNOWN;
            s->tape_percent = -1;
            s->deck_busy = 0;
        }
        s->reconnecting = 0;
        s->dv_rescan = 0;
        s->step_text[0] = 0;
        if (!s->camera_present) {
            s->timecode[0] = 0;
            s->rec_datetime[0] = 0;
        }
        marvin_session_push_event(s, MARVIN_EVT_INPUT_FORMAT, 0, NULL);
        marvin_session_unlock(s);
        if (first)
            worker_ready(s);

        memset(&s->hdv_psi, 0, sizeof(s->hdv_psi)); /* a new stream: its own PAT/PMT */
        marvin_dvunits_discard(units);
        s->loop_stop = 0;
        s->last_data_s = marvin_session_now();
        s->stream_start_s = s->last_data_s;
        int lst = dv_loop(s, &ctx);
        if (lst != 0 || !s->loop_stop) {
            /* the link went away (unit unplugged, the image's layer off) */
            marvin_dvunits_finish(units);
            int gone = stream_failed(s, lst);
            marvin_dvlink_down(s->dvlink);
            if (gone)
                break;
            break;
        }

        marvin_session_lock(s);
        /* a pending SET_INPUT / CLOSE wins over a re-scan */
        int rescan = s->dv_rescan && !s->worker_stop && !s->cmd.pending;
        marvin_session_unlock(s);
        /* the last complete frame still goes to the open file */
        marvin_dvlink_ir_stop(s->dvlink);
        marvin_dvunits_finish(units);
        if (!rescan) {
            marvin_session_lock(s);
            capture_end(s, MARVIN_STOP_USER, NULL, 0); /* input switch / close */
            marvin_session_unlock(s);
            marvin_dvlink_down(s->dvlink);
            break;
        }
        /* re-scan: the topology again; the link stays up */
        marvin_dvlink_release_source(s->dvlink);
        p1394_read_topology(&s->link);
        /* go round: marvin_dvlink_up is a no-op on a running link */
    }
    marvin_dvunits_free(units);
}

/* ========================================================================
 * analog
 * ==================================================================== */

typedef struct {
    marvin_session_t *s;
    uint32_t video_index;
    double last_status_s;   /* analog_tick(): last decoder status poll */
    int locked;             /* the decoder's lock as last polled: 1, 0, or -1 not polled yet */
    marvin_colstd_t colstd; /* Auto, 60 Hz, the hardware decoder: the colour system */
    int auto_mismatch;      /* consecutive polls whose 50/60 Hz differs from the configured standard */
    /* --debug: the decoder's lock / field bits as last logged (-1: none yet), and a cap of
     * 10 such lines per 10 s, so a bad stretch of tape does not flood the log */
    int dbg_status;
    double dbg_win_s;
    int dbg_win_n, dbg_skipped;
    marvin_siggap_t gap;    /* frames the decoder made none for: signal gap or dropped */
    /* the decoder vertically unlocked (marvin_anacap V_UNLOCKED), for the log: counters as last seen,
     * the slots when the stretch began */
    uint64_t unl_events, unl_slots, unl_from;
    int unl_in;
    double unl_last_s;      /* when the last unlocked slot was seen */
    /* ... while a capture writes, those lines are warnings (the CLI's console shows them): the
     * capture they are for (its start), how many it had, and whether the open stretch had one */
    double unl_cap_t;
    unsigned unl_warns;
    int unl_warned;
} analog_ctx_t;

/* The cause of frames the decoder made none for, once ctx->gap has decided it: n where the
 * source's sync changed, d elsewhere. They were counted as dropped when they arrived
 * (analog_video_cb()); this only logs why. (One still waiting when a capture ends is dropped but
 * in no cause of its summary.) Caller holds the lock. */
static void analog_missing(marvin_session_t *s, int n, int d)
{
    if (n > 0)
        log_drop(s, MARVIN_DROP_ANALOG_SIGNAL, (uint64_t)n, NULL, NULL);
    if (d > 0)
        log_drop(s, MARVIN_DROP_ANALOG_MISSING, (uint64_t)d, NULL, NULL);
}

static int analog_video_cb(const marvin_asrc_frame_t *f, void *user)
{
    analog_ctx_t *ctx = user;
    marvin_session_t *s = ctx->s;
    ctx->video_index = f->index;

    marvin_session_lock(s);
    s->stream_kind = MARVIN_KIND_ANALOG;
    int kind_newly_known = !s->stream_kind_known;
    s->stream_kind_known = 1;
    /* With FOET (marvin_hw_analog.c) the decoder free-runs when it loses the signal and frames
     * keep coming: a frame is a signal only while the decoder is locked (analog_tick() polls it).
     * Without that the no-signal stop would never run and the GUIs would never say so. */
    int has_signal = ctx->locked != 0;
    if (has_signal)
        s->signal = 1;
    s->video_unlocked = f->unlocked;
    s->width = (int)f->width; s->height = (int)f->height;
    marvin_aspect_t asp = s->aspect_override;
    s->dar_num = asp == MARVIN_ASPECT_16_9 ? 16 : 4;
    s->dar_den = asp == MARVIN_ASPECT_16_9 ? 9 : 3;

    if (has_signal) {
        s->last_data_s = marvin_session_now();
        s->idle_s = 0;
    }
    if (s->capture_start_s > 0)
        s->elapsed_s = marvin_session_now() - s->capture_start_s;

    /* a stand-in that repeats the frame before shows nothing new */
    if (!f->same_as_previous)
        marvin_previewer_push_analog(s->preview, f->yuyv, f->width, f->height, !s->is_60hz);

    /* A stand-in equal to the frame this writer took just before goes in as a repeat of it. */
    int repeat = f->same_as_previous && s->writer && s->repeat_gen == s->writer_gen &&
                 s->repeat_index + 1 == f->index;
    int queued = 0;
    if (s->writer) {
        queued = repeat ? marvin_writer_push_repeat(s->writer, f->index, 1)
                        : marvin_writer_push(s->writer, MARVIN_UNIT_VIDEO, f->index, f->yuyv,
                                             (size_t)f->width * f->height * 2);
        s->repeat_gen = queued ? s->writer_gen : 0;
        s->repeat_index = f->index;
        if (queued)
            s->av_frames++;
    }
    if (s->writer && !queued) {
        /* not in the file: dropped by the queue, and only that (a repeated frame too) */
        if (counting(s)) {
            s->write_dropped++;
            s->clip_write_dropped++;
        }
    } else {
        /* a repeated frame is a dropped one, and so is one the device sent twice (a bit-exact
         * duplicate of the frame before: the decoder or FPGA lost the frame and repeated), but not
         * the decoder's flat black while it has no signal: that is the same every frame */
        /* a repeated frame is a dropped one */
        int lost = f->repeated;
        /* One the decoder never made (the device's counter ran on, nothing arrived): at a change
         * of the source's sync or not, which may be known only once the next status polls are
         * in (analog_tick()); its cause is logged then. */
        int missing = f->repeated && !f->received;
        /* a stand-in is dropped only, not "with error": what the file gets is a whole, good
         * picture (the one before it). A fresh frame with rows patched from the frame before (or
         * shown as received) is one with errors (the concealment policy, marvin_anacap.h). One that
         * came while the decoder was unlocked is counted as that only (each frame has one cause). */
        int c = counting(s);
        count_frame(s, f->damaged && !lost && !f->unlocked, 0, 0, lost);
        /* No frame for a frame period and nothing lost on the way: the signal had none (it jumped or
         * stopped). That is a lost sync too, also where the decoder's status did not say so. */
        if (f->unlocked || (missing && !f->lost_in_transport)) {
            if (c) {
                s->frames_unlocked++;
                s->clip_frames_unlocked++;
                if (f->repeated) s->frames_unlocked_rep++;
            }
        } else if (missing) {
            if (c) s->frames_lost_transfer++;   /* no frame, and data lost on the way meanwhile */
        } else if (f->repeated && f->received && c) {
            s->frames_damaged++;            /* ...because too much of it was lost or damaged */
        }
        if (missing && !f->unlocked && f->lost_in_transport) {
            log_drop(s, MARVIN_DROP_ANALOG_LOST, 1, NULL, NULL);
        } else if (missing) {
            int r = marvin_siggap_missing(&ctx->gap, marvin_session_now());
            analog_missing(s, r > 0, r < 0);
        } else if (lost) {
            /* a frame repeated for its missing / damaged rows: the USB transfer's doing only if
             * records were lost on the way; otherwise the source gave none (tape, sync) */
            marvin_drop_cause_t cause = f->lost_in_transport ? MARVIN_DROP_ANALOG_SHORT : MARVIN_DROP_ANALOG_DAMAGED;
            log_drop(s, cause, 1, NULL, cause == MARVIN_DROP_ANALOG_SHORT ? "it arrived short" : NULL);
        }
    }

    if (kind_newly_known)
        maybe_begin_capture(s, 0); /* analog has no deck/camera_node */
    marvin_session_unlock(s);
    return s->loop_stop ? 1 : 0;
}

/* The part of a tick both analog paths share (session locked): idle time, elapsed time, file
 * and writer status, the capture guard, and whether the capture has to stop. */
static void analog_housekeeping_locked(marvin_session_t *s, double now, int *idle_stop_out, int *should_stop_out)
{
    /* Idle: time since the last real (non-repeated) frame with a signal. */
    if (!s->signal)
        s->idle_s = now - s->last_data_s;
    if (s->state == MARVIN_STATE_CAPTURING && s->capture_start_s > 0)
        s->elapsed_s = now - s->capture_start_s;
    closer_collect_counts(s);
    if (s->writer) {
        marvin_writer_stats_t wst;
        marvin_writer_get_stats(s->writer, &wst);
        s->writer_backlog = wst.backlog_bytes;
        s->writer_backlog_max = wst.backlog_high_water;
        /* See the analog tick handler's identical comment above sst: prefer
         * the sink's actual on-disk byte count over the writer's raw,
         * pre-encode push count. */
        if (s->sink && s->sink->get_status) {
            marvin_sink_status_t sst;
            s->sink->get_status(s->sink, &sst);
            s->bytes_written = sst.bytes_written;
        } else {
            s->bytes_written = wst.bytes_pushed;
        }
        file_announce(s);
        rate_sample(s);
    }
    if (s->writer || s->open_fail_pending)
        capture_guard(s, 0);
    int idle_stop = s->capture_opts.idle_stop_minutes > 0 &&
                    now - s->last_data_s > s->capture_opts.idle_stop_minutes * 60.0;
    int should_stop = s->state == MARVIN_STATE_CAPTURING &&
                      (idle_stop || (s->capture_opts.max_duration_minutes > 0 &&
                                     s->elapsed_s > s->capture_opts.max_duration_minutes * 60.0));
    *idle_stop_out = idle_stop;
    *should_stop_out = should_stop;
}

/* Ends the capture the housekeeping said has to stop (no lock held). */
static void analog_stop_check(marvin_session_t *s, int idle_stop, int should_stop)
{
    if (should_stop) {
        marvin_session_lock(s);
        char mins[32], detail[MARVIN_TEXT_MAX];
        if (idle_stop) {
            minutes_text(s->capture_opts.idle_stop_minutes, mins, sizeof(mins));
            snprintf(detail, sizeof(detail), "there was no video signal for %s", mins);
        } else {
            minutes_text(s->capture_opts.max_duration_minutes, mins, sizeof(mins));
            snprintf(detail, sizeof(detail), "the time limit of %s was reached", mins);
        }
        capture_end(s, idle_stop ? MARVIN_STOP_NO_SIGNAL : MARVIN_STOP_TIME_LIMIT, detail, 0);
        set_state(s, MARVIN_STATE_READY);
        marvin_session_unlock(s);
        rate_flush(s);
    }
}

/* Runs at least every 50 ms whether or not frames arrive: without an input
 * signal the SAA7113 sends nothing at all, so commands, signal / standard
 * polling and the idle timeout must not depend on analog_video_cb(). */
static void analog_unlock_log(analog_ctx_t *ctx, const marvin_anacap_stats_t *a, marvin_anacap_conceal_t pol);
static marvin_anacap_conceal_t unlocked_conceal(int v);

static int analog_tick(void *user)
{
    analog_ctx_t *ctx = user;
    marvin_session_t *s = ctx->s;
    double now = marvin_session_now();

    /* The I2C transfers run outside the session lock: each can wait out a 2 s USB timeout (a
     * unit that stopped answering, after a sleep or a USB glitch), and marvin_get_status(), which a
     * GUI calls from its UI thread many times a second, needs the lock. Only this thread uses
     * s->analog's transfers. */
    marvin_session_lock(s);
    int set_picture = s->ctl_dirty_picture, set_gain = s->ctl_dirty_gain, set_policy = s->ctl_dirty_policy;
    marvin_hw_picture_t picture = s->want_picture;
    mcd_config_t swopts;
    int sw_auto_gain = swdec_opts_locked(s, &swopts);
    int gain_db10 = s->want_gain_db10;
    marvin_anacap_policy_t policy = session_policy_locked(s);
    s->ctl_dirty_picture = 0;
    s->ctl_dirty_gain = 0;
    s->ctl_dirty_policy = 0;
    marvin_session_unlock(s);
    /* the unlocked choice: live, from the running stream's next slot on (this thread runs it) */
    if (set_policy && s->asrc && s->asrc->set_policy && s->asrc_ctx)
        s->asrc->set_policy(s->asrc_ctx, &policy);
    if (set_picture) {
        /* the software decoder's options too (they were taken at open only, so a change did
         * nothing until the next bring-up); before the picture, which then leaves the gain to
         * the decoder or puts the user's back */
        ASRC(s, set_swdec, &swopts, sw_auto_gain);
        ASRC(s, set_picture, &picture);
    }
    if (set_gain)
        ASRC(s, set_audio_gain, gain_db10);
    /* Decoder status is one I2C byte; polling it a few times a second is
     * cheap and is the only way to see a signal come and go. */
    marvin_hw_analog_status_t ast;
    int have_status = 0;
    if (now - ctx->last_status_s >= 0.25) {
        ctx->last_status_s = now;
        have_status = ASRC(s, get_status, &ast) == MARVIN_HW_OK;
    }

    marvin_session_lock(s);
    /* The input's kind and geometry are known from the moment the decoder
     * is up, signal or not, so a capture can start (and wait) without one. */
    if (!s->stream_kind_known) {
        s->stream_kind = MARVIN_KIND_ANALOG;
        s->stream_kind_known = 1;
        s->width = (int)s->analog_width;
        s->height = (int)s->analog_height;
        maybe_begin_capture(s, 0);
    }

    {
        /* missing frames that waited MARVIN_SIGGAP_BEFORE_S with no change in the decoder's bits:
         * not at a signal change */
        analog_missing(s, 0, marvin_siggap_expire(&ctx->gap, now));
        if (have_status) {
            /* SAA7113 reg 0x1f: INTL, HLVLN (not locked), FIDT (60 Hz), RDCAP; the other bits
             * (gain and white-peak limits, copy protection) follow the picture */
            int bits = ast.raw & 0xe1;
            if (bits != ctx->dbg_status) {
                if (now - ctx->dbg_win_s >= 10.0) {
                    ctx->dbg_win_s = now;
                    ctx->dbg_win_n = 0;
                }
                if (ctx->dbg_win_n < 10) {
                    ctx->dbg_win_n++;
                    marvin_logf(MARVIN_LOG_DEBUG, "session: analog decoder status %02x: %s, %s, %s, %s "
                                "(%d earlier change(s) not logged); about output frame %u\n", ast.raw,
                                ast.locked ? "locked" : "NOT locked", ast.is_60hz ? "60 Hz" : "50 Hz",
                                ast.interlaced ? "interlaced" : "not interlaced",
                                (ast.raw & 0x01) ? "ready" : "not ready", ctx->dbg_skipped,
                                (unsigned)ctx->video_index);
                    ctx->dbg_skipped = 0;
                } else {
                    ctx->dbg_skipped++;
                }
                ctx->dbg_status = bits;
            }
            if (s->signal != ast.locked)
                marvin_session_push_event(s, MARVIN_EVT_INPUT_FORMAT, 0, NULL);
            s->signal = ast.locked;
            ctx->locked = ast.locked;
            /* missing frames that waited for this poll: signal gaps if the lock or interlace
             * bits changed now (those that waited too long were dropped just above) */
            analog_missing(s, marvin_siggap_status(&ctx->gap, now, ast.locked, ast.interlaced), 0);
            if (s->requested_std == MARVIN_STD_AUTO) {
                /* FIDT is meaningless without lock; keep the last answer. */
                if (ast.locked && s->is_60hz != ast.is_60hz) {
                    s->is_60hz = ast.is_60hz;
                    marvin_session_push_event(s, MARVIN_EVT_INPUT_FORMAT, 0, NULL);
                }
                /* the colour system at 60 Hz: found by the software decoder itself, or by the
                 * search on the hardware one (below, outside the lock: I2C) */
                marvin_hw_std_t is = !s->is_60hz ? MARVIN_HW_STD_PAL
                                    : !s->analog_raw ? ctx->colstd.found
                                    : ast.sw_std >= 0 && marvin_hw_std_is_60hz((marvin_hw_std_t)ast.sw_std)
                                        ? (marvin_hw_std_t)ast.sw_std
                                        : MARVIN_HW_STD_NTSC;
                if (s->detected_std != (marvin_std_t)(is + 1)) {
                    s->detected_std = (marvin_std_t)(is + 1);
                    marvin_logf(MARVIN_LOG_DEBUG, "session: auto standard: the source is %s\n", marvin_hw_std_name(is));
                    marvin_session_push_event(s, MARVIN_EVT_INPUT_FORMAT, 0, NULL);
                }
            }

            /* Put the decoder and the frame geometry on the standard the
             * user chose, or (Auto) the one the source turns out to have;
             * do_run_analog() restarts the video at that standard. */
            marvin_hw_std_t want = s->analog_cfg.standard;
            if (s->requested_std != MARVIN_STD_AUTO) {
                want = (marvin_hw_std_t)(s->requested_std - 1);
            } else if (ast.locked && ast.is_60hz != marvin_hw_std_is_60hz(want)) {
                if (++ctx->auto_mismatch >= 3)
                    want = ast.is_60hz ? MARVIN_HW_STD_NTSC : MARVIN_HW_STD_PAL;
            } else {
                ctx->auto_mismatch = 0;
            }
            if (want != s->analog_cfg.standard && s->state == MARVIN_STATE_READY) {
                s->analog_restart = 1;
                s->analog_target_std = want;
            }
        }
    }
    if (s->requested_std != MARVIN_STD_AUTO) {
        s->detected_std = s->requested_std;
        s->is_60hz = s->requested_std == MARVIN_STD_NTSC || s->requested_std == MARVIN_STD_NTSC_443 ||
                     s->requested_std == MARVIN_STD_NTSC_J || s->requested_std == MARVIN_STD_PAL_60 ||
                     s->requested_std == MARVIN_STD_PAL_M;
    }

    int idle_stop = 0, should_stop = 0;
    analog_housekeeping_locked(s, now, &idle_stop, &should_stop);
    /* A chosen standard not on the decoder yet (set while READY, say by the CLI right before its
     * capture start): restart at it now, so a capture start posted with it waits for the restart
     * (handle_inline_commands()) instead of starting at the old standard, as it did when only the
     * next status poll (above) noticed. */
    if (s->state == MARVIN_STATE_READY && s->requested_std != MARVIN_STD_AUTO &&
        (marvin_hw_std_t)(s->requested_std - 1) != s->analog_cfg.standard) {
        s->analog_restart = 1;
        s->analog_target_std = (marvin_hw_std_t)(s->requested_std - 1);
    }
    /* The decoder choice (or the standard, for the software decoder) asks for the other image
     * (acap / araw): a new bring-up, started here, before the commands below, so a capture start
     * posted with the change waits for it (handle_inline_commands()) instead of starting on the
     * image that runs now. The choice kept without one (the software decoder chosen where it
     * cannot run): said once. */
    {
        char dwhy[MARVIN_TEXT_MAX];
        int sw = SW_OPT(s, MARVIN_CTL_DECODER) != 0;
        int cur = analog_image_current_locked(s, analog_target_std(s), dwhy, sizeof(dwhy));
        if (!cur && s->state == MARVIN_STATE_READY) {
            s->decoder_restart = 1;
        } else if (cur && !s->is_replay && sw != (s->analog_sw_at_open != 0)) {
            if (dwhy[0])
                marvin_logf(MARVIN_LOG_WARN, "session: software decoder chosen, but %s\n", dwhy);
            s->analog_sw_at_open = sw;
        }
    }
    /* The field rate is fixed to the standard while a capture runs, Auto too: the file's frame
     * rate cannot change, and with automatic field detection the decoder free-runs at 50 Hz
     * without a signal, so a 60 Hz capture would get a fill every fifth frame. Outside a capture
     * Auto keeps the detection on, which is how it finds the source's 50 / 60 Hz.
     * TODO: an Auto capture whose source changes standard partway through goes on at the first
     * standard (with the rate fixed the decoder does not follow it). A new file in the new
     * standard, as DV / HDV do (NAME-0002), would need the detection on during the capture
     * (or FIDT still reporting with AUFD off, untested), a restart at the new standard while
     * capturing, and the writer's format-change cut. */
    /* Auto on the hardware decoder, 60 Hz: the next colour system to try, if the chip does not lock
     * to the present one (not while a restart is due: that sets the standard) */
    int set_colstd = have_status && s->requested_std == MARVIN_STD_AUTO && !s->analog_raw && !s->analog_restart &&
                     !s->decoder_restart && marvin_hw_std_is_60hz(s->analog_cfg.standard) &&
                     marvin_colstd_poll(&ctx->colstd, now, ast.locked && ast.is_60hz, ast.colour, capture_active(s));
    int want_fixed = s->requested_std != MARVIN_STD_AUTO ||
                     s->state == MARVIN_STATE_CAPTURING || s->state == MARVIN_STATE_STOPPING;
    marvin_session_unlock(s);
    if (set_colstd && ASRC(s, set_colour_standard, ctx->colstd.cur) == MARVIN_HW_OK) {
        s->analog_cfg.standard = ctx->colstd.cur;
        marvin_logf(MARVIN_LOG_DEBUG, "session: auto standard: no colour lock, trying %s\n",
                    marvin_hw_std_name(ctx->colstd.cur));
    }
    /* not before a restart: that sets the field rate along with the new standard */
    if (!s->analog_restart && want_fixed != s->analog_cfg.fixed_field_rate &&
        ASRC(s, set_fixed_field_rate, want_fixed) == MARVIN_HW_OK) {
        /* the session's copy follows the source's (the source keeps its own cfg): without this the
         * SAA7113 register 08 was written and this line logged on every tick (round 13, 40 / s) */
        s->analog_cfg.fixed_field_rate = want_fixed;
        marvin_logf(MARVIN_LOG_DEBUG, "session: analog field rate %s\n",
                    want_fixed ? (marvin_hw_std_is_60hz(s->analog_cfg.standard) ? "fixed at 60 Hz" : "fixed at 50 Hz")
                            : "detected from the source");
    }
    rate_flush(s);

    if (handle_inline_commands(s, 0)) {
        s->loop_stop = 1;
        rate_flush(s);
        return 1;
    }
    if (s->analog_restart)
        return 1;
    marvin_anacap_stats_t ast_c;
    int raw_c = 0;
    int have_c = s->asrc->counters && s->asrc->counters(s->asrc_ctx, &ast_c, &raw_c) == 0;
    marvin_asrc_hostbuf_t hb;
    memset(&hb, 0, sizeof(hb));
    int have_hb = s->asrc->hostbuf && s->asrc->hostbuf(s->asrc_ctx, &hb) == 0;
    int live_gain = 0;
    int have_gain = s->asrc->live_gain && s->asrc->live_gain(s->asrc_ctx, &live_gain) == 0;
    int peak_now = 0, peak_recent = 0;
    if (!s->asrc->live_peaks || s->asrc->live_peaks(s->asrc_ctx, &peak_now, &peak_recent) != 0)
        peak_now = peak_recent = 0;
    marvin_session_lock(s);
    s->analog_peak_now = peak_now;
    s->analog_peak_recent = peak_recent;
    s->analog_gain_valid = have_gain;
    if (have_gain)
        s->analog_gain_live = live_gain;
    if (have_c) {
        /* the stream's own counters start again with each stream; the session's totals add what
         * came since the last tick while they count */
        uint64_t df = ast_c.audio_fill >= s->ana_seen_fill ? ast_c.audio_fill - s->ana_seen_fill : ast_c.audio_fill;
        uint64_t dj = ast_c.audio_jumps >= s->ana_seen_jumps ? ast_c.audio_jumps - s->ana_seen_jumps : ast_c.audio_jumps;
        s->ana_seen_fill = ast_c.audio_fill;
        s->ana_seen_jumps = ast_c.audio_jumps;
        if (counting(s)) {
            s->audio_fill_total += df;
            s->audio_jumps_total += dj;
        }
        s->analog_stats = ast_c;
        s->analog_stats_valid = 1;
        analog_unlock_log(ctx, &ast_c, unlocked_conceal(SW_OPT(s, MARVIN_CTL_UNLOCKED)));
    }
    if (have_hb)
        s->analog_hb = hb;
    if (have_c && marvin_session_now() - s->devbuf_t >= 1.0) {
        int cdc = -1, fq = 0;
        unsigned fifo = marvin_devbuf_fifo_bytes(0);
        if (!s->asrc->dev_fifo || s->asrc->dev_fifo(s->asrc_ctx, &cdc, &fq, &fifo) != 0)
            cdc = -1, fq = 0;
        uint64_t pos = devbuf_begin(s, 1, ast_c.slots);
        marvin_devbuf_feed_analog(&s->devbuf, pos, cdc, ast_c.lines_vdrop, ast_c.fpga_dropped_records,
                                  marvin_devbuf_vdrop_pct(fifo), fq ? ast_c.fillq : NULL);
        usb_rate_feed(s, ast_c.usb_bytes);
    }
    /* The host does not keep up (marvin_keepup.h): the software decoder slower than real time, or a
     * stall longer than the host buffer holds. Stopped before (or as soon as) a frame is lost, the
     * file closed and complete up to there, never silently going on with repeated frames. */
    int decode_slow = have_hb && hb.state == MARVIN_KEEPUP_CANNOT && s->state == MARVIN_STATE_CAPTURING;
    if (decode_slow) {
        char detail[MARVIN_TEXT_MAX];
        marvin_stop_decode_slow_text(s->analog_raw, hb.why, detail, sizeof(detail));
        capture_end(s, MARVIN_STOP_DECODE_SLOW, detail, 0);
        set_state(s, MARVIN_STATE_READY);
    }
    marvin_session_unlock(s);
    if (decode_slow)
        rate_flush(s);
    if (s->decoder_restart)
        return 1;
    analog_stop_check(s, idle_stop, should_stop);
    return s->loop_stop ? 1 : 0;
}

/* Warnings about the sync per capture; the rest are info lines (the log file only). */
#define UNLOCK_WARNS_PER_CAPTURE 10u

/* One log line when the decoder is taken as vertically unlocked (V periods out of range, or its own
 * status: no signal) and one when it is locked again, with the frames in between (counters restart
 * with the stream: then only the new ones count). While a capture writes they are warnings, so the
 * console says that the file gets frames without a picture (a capture that starts without sync
 * says so at its start); at most UNLOCK_WARNS_PER_CAPTURE stretches a capture, so a worn tape does
 * not flood it. Caller holds the lock. */
static void analog_unlock_log(analog_ctx_t *ctx, const marvin_anacap_stats_t *a, marvin_anacap_conceal_t pol)
{
    marvin_session_t *s = ctx->s;
    if (a->unlocks < ctx->unl_events || a->slots_unlocked < ctx->unl_slots) {
        ctx->unl_events = ctx->unl_slots = ctx->unl_from = 0;   /* a new stream */
        ctx->unl_in = 0;
    }
    int writing = s->sink != NULL && s->state == MARVIN_STATE_CAPTURING;
    if (writing && ctx->unl_cap_t != s->capture_start_s) {   /* a new capture */
        ctx->unl_cap_t = s->capture_start_s;
        ctx->unl_warns = 0;
        ctx->unl_warned = 0;
    }
    int more = a->slots_unlocked > ctx->unl_slots;
    double now = marvin_session_now();
    if (more)
        ctx->unl_last_s = now;
    const char *shown = pol == MARVIN_ANACAP_C_BLACK ? "black" : pol == MARVIN_ANACAP_C_REPEAT ? "the last frame repeated"
                                                                                         : "kept as the decoder made them";
    int warn = writing && ctx->unl_warns < UNLOCK_WARNS_PER_CAPTURE;
    const char *last = warn && ctx->unl_warns + 1 == UNLOCK_WARNS_PER_CAPTURE
                           ? " (further ones in this capture: in the log file only)" : "";
    if (more && !ctx->unl_in) {
        ctx->unl_in = 1;
        ctx->unl_from = ctx->unl_slots;
        if (warn) {
            ctx->unl_warns++;
            ctx->unl_warned = 1;
        }
        marvin_logf(warn ? MARVIN_LOG_WARN : MARVIN_LOG_INFO, "session: analog: the video decoder lost the vertical sync "
                    "(no signal, tape snow, no sync between recordings, a new recording rolling in); its frames "
                    "are %s%s\n", shown, last);
    } else if (ctx->unl_in && warn && !ctx->unl_warned) {
        /* the capture began in such a stretch */
        ctx->unl_warns++;
        ctx->unl_warned = 1;
        marvin_logf(MARVIN_LOG_WARN, "session: analog: the capture starts without a picture: the video decoder has no "
                    "signal or no vertical sync (tape snow); its frames are %s%s\n", shown, last);
    } else if (!more && ctx->unl_in && now - ctx->unl_last_s >= 1.0) {   /* a second without one */
        ctx->unl_in = 0;
        int w = ctx->unl_warned && writing;
        ctx->unl_warned = 0;
        marvin_logf(w ? MARVIN_LOG_WARN : MARVIN_LOG_INFO, "session: analog: the video decoder is locked again after "
                    "%llu frame(s) (unlocked %llu time(s) in this stream, %llu field(s) started at V blanking)\n",
                    (unsigned long long)(a->slots_unlocked - ctx->unl_from), (unsigned long long)a->unlocks,
                    (unsigned long long)a->fields_vcut);
    }
    ctx->unl_events = a->unlocks;
    ctx->unl_slots = a->slots_unlocked;
}

static int analog_audio_cb(const marvin_asrc_audio_t *b, void *user)
{
    analog_ctx_t *ctx = user;
    marvin_session_t *s = ctx->s;

    marvin_session_lock(s);
    /* b->pcm is documented as "16-bit LE stereo, interleaved" raw bytes;
     * reinterpret as int16_t (valid on every platform this project targets,
     * all little-endian) rather than the byte-at-a-time reads the inline
     * version of this code used to do before being factored out. */
    if (b->samples && !b->silence)
        feed_audio_locked(s, (const int16_t *)b->pcm, b->samples);
    else if (b->samples)
        monitor_push_locked(s, NULL, b->samples);
    if (b->silence || b->padded) {
        /* A lost audio packet is not a frame (the video side counts the frames it had to stand
         * in for as dropped). It is counted as the audio block it is; so is one that arrived
         * short and was padded with silence. */
        if (counting(s))
            s->err_audio_blocks++;
    }
    /* Audio before the file's first frame is not written (sink_lazy.c drops it: the file opens
     * on its first frame), so it is left out here and not counted for level_analog_file(). */
    if (s->writer && b->samples && s->av_frames) {
        if (marvin_writer_push(s->writer, MARVIN_UNIT_AUDIO, b->seq, (const uint8_t *)b->pcm,
                               (size_t)b->samples * 4))
            s->av_samples += b->samples;
        else
            s->audio_write_dropped++;   /* not a frame: kept apart from the "Dropped" count */
    }
    marvin_session_unlock(s);
    return 0;
}

/* The analog source's geometry into the session (session lock held). */
static void asrc_geometry_locked(marvin_session_t *s)
{
    unsigned w = 720, h = marvin_hw_std_is_60hz(s->analog_cfg.standard) ? 480 : 576;
    if (s->asrc && s->asrc->geometry && s->asrc_ctx)
        s->asrc->geometry(s->asrc_ctx, &w, &h);
    s->analog_width = w;
    s->analog_height = h;
}

/* The concealment policy from the settings ([Analog] conceal_heavy_percent, conceal_light /
 * _heavy / _missing / _novideo = patch | repeat | black | pass); the defaults otherwise
 * (marvin_anacap_policy_default: the owner's rule of 2026-12-19). */
static marvin_anacap_conceal_t conceal_word(const char *w, marvin_anacap_conceal_t def)
{
    if (!w || !w[0]) return def;
    if (!strcasecmp(w, "patch")) return MARVIN_ANACAP_C_PATCH;
    if (!strcasecmp(w, "repeat")) return MARVIN_ANACAP_C_REPEAT;
    if (!strcasecmp(w, "black")) return MARVIN_ANACAP_C_BLACK;
    if (!strcasecmp(w, "pass")) return MARVIN_ANACAP_C_PASS;
    marvin_logf(MARVIN_LOG_WARN, "session: [Analog] concealment \"%s\" unknown (patch, repeat, black, pass)\n", w);
    return def;
}

/* MARVIN_CTL_UNLOCKED's value <-> the policy's strategy: 0 pass, 1 repeat. Black is no longer a
 * choice (owner 2026-12-21): a value saved when it was (1 black, 2 repeat) hides the picture
 * too, as repeat. */
static marvin_anacap_conceal_t unlocked_conceal(int v)
{
    return v >= 1 ? MARVIN_ANACAP_C_REPEAT : MARVIN_ANACAP_C_PASS;
}

static int unlocked_ctl(marvin_anacap_conceal_t c)
{
    return c == MARVIN_ANACAP_C_PASS ? 0 : 1;
}

/* The policy the source gets: the concealment rules, the unlocked choice from its control
 * (session locked). */
static marvin_anacap_policy_t session_policy_locked(const marvin_session_t *s)
{
    marvin_anacap_policy_t p = s->conceal;
    p.unlocked = unlocked_conceal(SW_OPT(s, MARVIN_CTL_UNLOCKED));
    return p;
}

/* ... and [Analog] unlocked = pass | repeat (the decoder vertically unlocked: the default of
 * MARVIN_CTL_UNLOCKED; owner 2026-12-19: pass; an old "black" is taken as repeat) */
static void conceal_from_settings(marvin_anacap_policy_t *p)
{
    marvin_anacap_policy_default(p);
    char settings_path[MARVIN_PATH_MAX];
    marvin_settings_t st;
    marvin_settings_init(&st);
    if (marvin_settings_default_path(settings_path, sizeof(settings_path)) == 0 &&
        marvin_settings_load(&st, settings_path) == 0) {
        int pc = marvin_settings_get_int(&st, "Analog", "conceal_heavy_percent", -1);
        if (pc >= 0 && pc <= 100)
            p->heavy_frac = pc / 100.0;
        p->light = conceal_word(marvin_settings_get_string(&st, "Analog", "conceal_light", ""), p->light);
        p->heavy = conceal_word(marvin_settings_get_string(&st, "Analog", "conceal_heavy", ""), p->heavy);
        p->missing = conceal_word(marvin_settings_get_string(&st, "Analog", "conceal_missing", ""), p->missing);
        p->novideo = conceal_word(marvin_settings_get_string(&st, "Analog", "conceal_novideo", ""), p->novideo);
        const char *u = marvin_settings_get_string(&st, "Analog", "unlocked", "");
        if (u && u[0]) {
            if (!strcasecmp(u, "pass") || !strcasecmp(u, "repeat"))
                p->unlocked = conceal_word(u, p->unlocked);
            else if (!strcasecmp(u, "black"))
                p->unlocked = MARVIN_ANACAP_C_REPEAT;
            else
                marvin_logf(MARVIN_LOG_WARN, "session: [Analog] unlocked \"%s\" unknown (pass, repeat)\n", u);
        }
    }
    marvin_settings_free(&st);
}

/* The software decoder's own options as the user set them (MARVIN_CTL_SW_*, the force-colour
 * control) into a zeroed *mc; returns whether it steers the front-end gain. Caller holds the
 * lock. At open and while running (analog_tick(): marvin_asrc_ops_t.set_swdec). */
static int swdec_opts_locked(const marvin_session_t *s, mcd_config_t *mc)
{
    memset(mc, 0, sizeof(*mc));
    mc->size = sizeof(*mc);
    mc->chroma_delay = -SW_OPT(s, MARVIN_CTL_CHROMA_DELAY) / 10.0f;  /* samples; the decoder reads the chroma that much later = moves it left */
    mc->h_offset = (float)SW_OPT(s, MARVIN_CTL_SW_H_POSITION);
    mc->flags = (SW_OPT(s, MARVIN_CTL_SW_DELAY_LINE) ? 0u : MCD_NO_DELAY_LINE) |
                (SW_OPT(s, MARVIN_CTL_FIELD_ORDER) ? MCD_BFF : 0u) |
                (SW_OPT(s, MARVIN_CTL_SW_FULL_FRAME) ? MCD_FULL_FRAME : 0u) |
                (s->requested_std == MARVIN_STD_AUTO ? MCD_AUTO_COLOUR : 0u) |
                (s->want_picture.force_colour ? MCD_FORCE_COLOUR : 0u);
    return SW_OPT(s, MARVIN_CTL_SW_AUTO_GAIN) != 0;
}

/* The analog source opened for cfg: which image (marvin_asrc_use_raw: acap, or araw where the user
 * chose the software decoder and it can run), the image loaded (marvin_hw_bringup_load: our
 * firmware, the manifest, the platform rule), the USB queue (session_usbq), the concealment
 * policy. A replay session opens the source on its dump (its design decides acap / araw).
 * 0, or -1 after the error was set. Worker thread, without the lock. */
static void raw_samples_close(marvin_session_t *s);

static int analog_open(marvin_session_t *s, const marvin_hw_analog_config_t *cfg)
{
    marvin_session_lock(s);
    int sw = SW_OPT(s, MARVIN_CTL_DECODER) != 0;
    marvin_anacap_policy_t policy = session_policy_locked(s);
    mcd_config_t mc;
    int sw_auto_gain = swdec_opts_locked(s, &mc);
    s->analog_sw_at_open = sw;
    int bff = SW_OPT(s, MARVIN_CTL_FIELD_ORDER) != 0;
    s->analog_bff = bff;
    s->analog_full = SW_OPT(s, MARVIN_CTL_SW_FULL_FRAME) != 0;
    marvin_session_unlock(s);
    marvin_previewer_set_analog_bff(s->preview, bff);

    const marvin_swdec_t *lib = NULL;
    int raw = 0;
    char why[MARVIN_TEXT_MAX] = "";
    if (s->is_replay) {
        raw = marvin_asrc_dump_design(s->device_id + 7) == MARVIN_FPKT_DESIGN_ARAW;
        if (raw && !(lib = marvin_session_swdec(why, sizeof(why)))) {
            char msg[MARVIN_TEXT_MAX + 64];
            snprintf(msg, sizeof(msg), "The replayed dump is a raw capture (araw): %s", why);
            worker_error(s, MARVIN_ERR_UNSUPPORTED, msg);
            return -1;
        }
    } else {
        char mwhy[MARVIN_TEXT_MAX];
        int offered = marvin_hw_mode_image(s->dev.model, MARVIN_HW_MODE_ARAW, mwhy, sizeof(mwhy)) != NULL;
        if (sw && offered)
            lib = marvin_session_swdec(NULL, 0);
        raw = marvin_asrc_use_raw(sw, offered, lib != NULL, cfg->input == MARVIN_HW_INPUT_SVIDEO, (int)cfg->standard, why,
                                  sizeof(why));
        /* what decided it, for a later change of the choice or the standard (the library is
         * only looked for once the software decoder is chosen: until then -1, taken as there) */
        marvin_session_lock(s);
        s->analog_araw_offered = offered;
        s->analog_swdec_loaded = sw && offered ? lib != NULL : -1;
        marvin_session_unlock(s);
        if (why[0])
            marvin_logf(MARVIN_LOG_WARN, "session: software decoder chosen, but %s\n", why);
        marvin_hw_status_t pst = session_bringup_open(s);
        if (pst == MARVIN_HW_OK)
            pst = session_load_mode(s, raw ? MARVIN_HW_MODE_ARAW : MARVIN_HW_MODE_ACAP);
        if (pst != MARVIN_HW_OK) {
            set_init_error(s, pst);
            return -1;
        }
    }
    if (raw && lib && lib->config_defaults) {
        /* the decoder's own defaults under the user's options */
        mcd_config_t d;
        memset(&d, 0, sizeof(d));
        d.size = sizeof(d);
        if (lib->config_defaults(&d) == 0) {
            d.chroma_delay = mc.chroma_delay;
            d.h_offset = mc.h_offset;
            d.flags = mc.flags;
            d.contrast = (float)cfg->picture.contrast / 64.0f;
            d.saturation = (float)cfg->picture.saturation / 64.0f;
            d.brightness = (float)(cfg->picture.brightness - 128);
            mc = d;
        }
    }
    marvin_hw_usbq_t q;
    marvin_session_usbq(raw ? MARVIN_HW_MODE_ARAW : MARVIN_HW_MODE_ACAP, &q);
    marvin_asrc_open_t o;
    memset(&o, 0, sizeof(o));
    o.bu = s->is_replay ? NULL : &s->bu;
    o.replay_path = s->is_replay ? s->device_id + 7 : NULL;
    o.raw = raw;
    o.bff = bff;
    o.cfg = cfg;
    o.usb_transfers = q.transfers;
    o.usb_transfer_bytes = q.transfer_bytes;
    o.policy = policy;
    o.swdec = raw ? lib : NULL;
    o.swdec_cfg = raw ? &mc : NULL;
    o.swdec_auto_gain = sw_auto_gain;
    if (s->raw_samples_base[0]) {
        if (!raw) {
            marvin_logf(MARVIN_LOG_WARN, "session: raw samples (%s) are written only with the software decoder: "
                        "this input runs the hardware decoder, nothing is written\n", s->raw_samples_base);
        } else {
            if (!s->raw_samples && !(s->raw_samples = marvin_rawsamples_new(s->raw_samples_base)))
                marvin_logf(MARVIN_LOG_WARN, "session: raw samples: cannot write %s\n", s->raw_samples_base);
            o.raw_samples = s->raw_samples;
        }
    }
    {
        char sp[MARVIN_PATH_MAX];
        marvin_settings_t st;
        marvin_settings_init(&st);
        int loaded = marvin_settings_default_path(sp, sizeof(sp)) == 0 && marvin_settings_load(&st, sp) == 0;
        o.loop_through = marvin_settings_loop_through(loaded ? &st : NULL);
        marvin_settings_free(&st);
    }
    char owhy[MARVIN_TEXT_MAX] = "";
    marvin_hw_status_t pst = s->asrc->open(&s->asrc_ctx, &o, owhy, sizeof(owhy));
    if (pst != MARVIN_HW_OK) {
        s->asrc_ctx = NULL;
        if (owhy[0])
            snprintf(s->bu.msg, sizeof(s->bu.msg), "%s", owhy);
        if (s->is_replay) {
            char msg[MARVIN_TEXT_MAX + 32];
            snprintf(msg, sizeof(msg), "Replay: %s", owhy[0] ? owhy : marvin_hw_strerror(pst));
            worker_error(s, MARVIN_ERR_ARG, msg);
        } else {
            set_init_error(s, pst);
        }
        return -1;
    }
    marvin_session_lock(s);
    s->analog_raw = raw;
    s->analog_stats_valid = 0;
    memset(&s->analog_hb, 0, sizeof(s->analog_hb));
    s->analog_gain_valid = 0;
    s->analog_peak_now = s->analog_peak_recent = 0;
    marvin_session_unlock(s);
    if (s->is_replay)
        marvin_logf(MARVIN_LOG_INFO, "session: analog: replaying an %s dump (decoder chosen: %s)\n", raw ? "araw" : "acap",
                    sw ? "software" : "hardware");
    else
        marvin_logf(MARVIN_LOG_INFO, "session: analog: the %s decoder (%s)\n", raw ? "software" : "hardware",
                    raw ? "araw" : "acap");
    return 0;
}

static void do_run_analog(marvin_session_t *s, marvin_input_t input, int reuse)
{
    if (!s->asrc) {
        /* no analog source in this build yet (marvin_asrc.h): marvin_set_input() refuses analog inputs
         * already; this only guards a direct call */
        worker_error(s, MARVIN_ERR_UNSUPPORTED, marvin_session_analog_unavailable_text());
        return;
    }
    if (s->dvlink) {
        /* DV -> analog: the DV link goes first (the image changes) */
        marvin_dvlink_down(s->dvlink);
        marvin_dvlink_free(s->dvlink);
        s->dvlink = NULL;
    }
    marvin_hw_analog_config_t cfg;
    marvin_hw_analog_config_defaults(&cfg);
    cfg.input = input == MARVIN_INPUT_SVIDEO ? MARVIN_HW_INPUT_SVIDEO : MARVIN_HW_INPUT_COMPOSITE;
    marvin_session_lock(s);
    cfg.picture = s->want_picture;
    s->ctl_dirty_picture = 0;
    s->ctl_dirty_gain = 1; /* the gain goes on after the source started */
    marvin_session_unlock(s);
    if (s->requested_std != MARVIN_STD_AUTO)
        cfg.standard = (marvin_hw_std_t)(s->requested_std - 1); /* enums line up 1:1, see marvin_std_t */
    else if (s->is_60hz)
        cfg.standard = MARVIN_HW_STD_NTSC;  /* Auto: the source's 50 / 60 Hz as last detected */
    cfg.fixed_field_rate = s->requested_std != MARVIN_STD_AUTO;

    marvin_hw_status_t pst = MARVIN_HW_OK;
    s->analog_valid = 0;
    if (reuse && s->asrc_ctx) {
        /* not when the decoder choice changed meanwhile: the other image needs a bring-up */
        marvin_session_lock(s);
        reuse = analog_image_current_locked(s, cfg.standard, NULL, 0);
        marvin_session_unlock(s);
    }
    if (reuse && s->asrc_ctx) {
        /* Input switch between S-Video and composite: the image, the codec and the source are as
         * the last run left them (stopped). Only the decoder's input (and the standard / picture,
         * which a user may have changed meanwhile) are set. */
        marvin_logf(MARVIN_LOG_DEBUG, "session: switching the analog input without a new bring-up\n");
        marvin_hw_progress(&s->dev, "Switching the input", -1);
        s->analog_cfg.picture = s->want_picture;
        s->analog_cfg.fixed_field_rate = cfg.fixed_field_rate;
        s->analog_cfg.input = cfg.input;
        pst = ASRC(s, set_input, cfg.input);
        if (pst == MARVIN_HW_OK && s->requested_std != MARVIN_STD_AUTO) {
            pst = ASRC(s, set_standard, cfg.standard);
            s->analog_cfg.standard = cfg.standard;
        } else if (pst == MARVIN_HW_OK) {
            pst = ASRC(s, set_picture, &s->want_picture);
        }
        if (pst != MARVIN_HW_OK) {
            marvin_logf(MARVIN_LOG_WARN, "session: input switch failed (%s), opening the device again\n",
                        marvin_hw_strerror(pst));
            reuse = 0;
        }
    } else {
        reuse = 0;
    }
    if (!reuse) {
        if (s->asrc_ctx) {
            s->asrc->close(s->asrc_ctx);
            s->asrc_ctx = NULL;
        }
        if (analog_open(s, &cfg) != 0)
            return;
        s->analog_cfg = cfg;
    }
    marvin_hw_lock_update(s->lock, MARVIN_HW_LOCK_READY, s->dev.guid_hi, s->dev.guid_lo);

    /* Auto: start on the source's own 50/60 Hz rather than the PAL default.
     * analog_tick() only switches while READY, so a capture started before
     * its re-check would keep the wrong geometry. The decoder needs a
     * moment to lock after the input is selected. */
    marvin_colstd_t colstd;
    marvin_colstd_init(&colstd, s->analog_cfg.standard);
    if (s->requested_std == MARVIN_STD_AUTO) {
        marvin_hw_analog_status_t ast = { 0 };
        for (int i = 0; i < 20; i++) {
            if (ASRC(s, get_status, &ast) == MARVIN_HW_OK && ast.locked)
                break;
            sleep_ms(50);
        }
        if (ast.locked && ast.is_60hz != marvin_hw_std_is_60hz(s->analog_cfg.standard)) {
            marvin_hw_std_t st = ast.is_60hz ? MARVIN_HW_STD_NTSC : MARVIN_HW_STD_PAL;
            if (ASRC(s, set_standard, st) == MARVIN_HW_OK)
                s->analog_cfg.standard = st;
        }
        /* 60 Hz on the hardware decoder: the colour system too (the software decoder finds it in
         * its first field), so a capture that starts at once has its colours. analog_tick() goes
         * on from here: also with a source that has none (black and white), after one round. */
        marvin_colstd_init(&colstd, s->analog_cfg.standard);
        if (!s->analog_raw && ast.locked && ast.is_60hz)
            for (int i = 0; i < 60 && !colstd.held && colstd.tries < MARVIN_COLSTD_N; i++) {
                if (i)
                    sleep_ms(50);
                if (ASRC(s, get_status, &ast) == MARVIN_HW_OK &&
                    marvin_colstd_poll(&colstd, marvin_session_now(), ast.locked && ast.is_60hz, ast.colour, 0) &&
                    ASRC(s, set_colour_standard, colstd.cur) == MARVIN_HW_OK)
                    s->analog_cfg.standard = colstd.cur;
            }
        marvin_logf(MARVIN_LOG_DEBUG, "session: auto standard: %s, field rate %s -> %s\n",
                    ast.locked ? "decoder locked" : "no signal", ast.locked ? (ast.is_60hz ? "60 Hz" : "50 Hz") : "unknown",
                    marvin_hw_std_name(s->analog_cfg.standard));
        marvin_session_lock(s);
        s->is_60hz = marvin_hw_std_is_60hz(s->analog_cfg.standard);
        s->detected_std = s->is_60hz ? (marvin_std_t)(colstd.found + 1) : MARVIN_STD_PAL;
        marvin_session_unlock(s);
    }
    marvin_session_lock(s);
    asrc_geometry_locked(s);
    marvin_session_unlock(s);
    s->analog_valid = 1;
    worker_ready(s);

    analog_ctx_t ctx = { .s = s, .dbg_status = -1, .locked = -1, .colstd = colstd };
    marvin_siggap_init(&ctx.gap);
    marvin_asrc_sink_t sink = { .video = analog_video_cb, .audio = analog_audio_cb, .tick = analog_tick, .user = &ctx };
    marvin_asrc_stats_t stats;
    s->loop_stop = 0;
    s->last_data_s = marvin_session_now();

    int device_gone = 0;
    for (;;) {
        memset(&stats, 0, sizeof(stats));
        if (s->asrc->set_policy) {
            marvin_session_lock(s);
            marvin_anacap_policy_t pol = session_policy_locked(s);
            s->ctl_dirty_policy = 0;
            marvin_session_unlock(s);
            s->asrc->set_policy(s->asrc_ctx, &pol);
        }
        marvin_hw_status_t lst = s->asrc->run(s->asrc_ctx, &sink, &stats, &s->loop_stop);
        if (lst != MARVIN_HW_OK && !s->loop_stop && !s->analog_restart && !s->decoder_restart) {
            s->analog_valid = 0;
            device_gone = stream_failed(s, (int)lst);
            break;
        }
        marvin_session_lock(s);
        /* a capture start waits for the restart (handle_inline_commands()); an input switch or
         * close does not */
        int restart = s->analog_restart && !s->decoder_restart && !s->loop_stop && !superseded(s);
        marvin_hw_std_t target = s->analog_target_std;
        s->analog_restart = 0;
        marvin_session_unlock(s);
        if (!restart)
            break;
        /* new standard: geometry and audio slots are fixed at start */
        s->analog_cfg.fixed_field_rate = s->requested_std != MARVIN_STD_AUTO;
        ASRC(s, set_fixed_field_rate, s->analog_cfg.fixed_field_rate);
        marvin_hw_status_t sst = ASRC(s, set_standard, target);
        if (sst == MARVIN_HW_OK) {
            s->analog_cfg.standard = target;
        } else if (s->analog_raw && !marvin_asrc_raw_standard((int)target)) {
            /* a standard the software decoder does not do: brought up again with acap */
            marvin_session_lock(s);
            s->decoder_restart = 1;
            if (s->requested_std == MARVIN_STD_AUTO)
                s->is_60hz = 1;
            marvin_session_unlock(s);
            break;
        }
        marvin_session_lock(s);
        asrc_geometry_locked(s);
        s->width = (int)s->analog_width;
        s->height = (int)s->analog_height;
        s->is_60hz = marvin_hw_std_is_60hz(target);
        s->detected_std = (marvin_std_t)(target + 1);
        marvin_session_push_event(s, MARVIN_EVT_INPUT_FORMAT, 0, NULL);
        marvin_session_unlock(s);
        ctx.auto_mismatch = 0;
        marvin_colstd_init(&ctx.colstd, target);
        s->ctl_dirty_gain = 1;
    }

    marvin_session_lock(s);
    capture_end(s, MARVIN_STOP_USER, NULL, 0); /* input switch / close */
    marvin_session_unlock(s);
    rate_flush(s);
    if (device_gone && s->asrc_ctx) {
        s->asrc->close(s->asrc_ctx);
        s->asrc_ctx = NULL;
    }
}

/* The analog input; again when the decoder choice changes while READY (the source takes it). */
static void do_run_analog_any(marvin_session_t *s, marvin_input_t input, int reuse)
{
    for (;;) {
        marvin_session_lock(s);
        s->decoder_restart = 0;
        marvin_session_unlock(s);
        do_run_analog(s, input, reuse);
        marvin_session_lock(s);
        int again = s->decoder_restart && !s->loop_stop && !superseded(s) && s->state != MARVIN_STATE_ERROR;
        s->decoder_restart = 0;
        if (again) {
            marvin_logf(MARVIN_LOG_INFO, "session: switching to the %s decoder\n",
                        SW_OPT(s, MARVIN_CTL_DECODER) ? "software" : "hardware");
            strncpy(s->step_text, "Switching the decoder", sizeof(s->step_text) - 1);
            s->progress_pct = -1;
            set_state(s, MARVIN_STATE_PREPARING);
        }
        marvin_session_unlock(s);
        if (!again)
            break;
        reuse = 0;
    }
}

/* ========================================================================
 * replay (virtual device)
 * ==================================================================== */

/* EOT of a replay: the end of the tape. Shared by every replay source mode (DV frames, raw EP
 * 0x88 dump, HDV .ts). */
static void replay_handle_eot(marvin_session_t *s)
{
    marvin_session_lock(s);
    s->deck = MARVIN_DECK_STOPPED;
    marvin_session_push_event(s, MARVIN_EVT_DECK, (int32_t)s->deck, NULL);
    if (s->sink) {
        /* the end of the recording: the capture ends */
        capture_end(s, MARVIN_STOP_END_OF_TAPE, NULL, 0);
        set_state(s, MARVIN_STATE_READY);
    } else {
        /* no capture attached: just a looping preview source */
        s->deck = MARVIN_DECK_PLAYING;
    }
    marvin_session_unlock(s);
}

/* The replay deck's simulated rewind time (2 s), without sleeping through it: the loop goes
 * on taking commands meanwhile. *until: when this rewind ends, 0 before it began. Returns 1
 * while it still runs. */
static int replay_rewinding(double *until)
{
    double now = marvin_session_now();
    if (*until == 0)
        *until = now + (replay_fast() ? 0.1 : 2.0);
    if (now < *until) {
        sleep_ms(50);
        return 1;
    }
    *until = 0;
    return 0;
}

/* Test seam: MARVIN_REPLAY_UNPLUG_AFTER=<frames> makes the replay device behave as if it
 * were unplugged once a capture has written that many frames (stream_failed() then
 * ends the capture with MARVIN_STOP_DEVICE_LOST, as for a real USB disconnect). */
static uint64_t replay_unplug_after(void)
{
    const char *v = getenv("MARVIN_REPLAY_UNPLUG_AFTER");
    return v && v[0] ? (uint64_t)strtoull(v, NULL, 10) : 0;
}

/* Test seam: MARVIN_REPLAY_HOLD_MS=<ms> keeps the DV replay from sending its first byte for that
 * long, so a capture can be asked for before the first frame arrives. */
static double replay_hold_s(void)
{
    const char *v = getenv("MARVIN_REPLAY_HOLD_MS");
    return v && v[0] ? (double)strtoul(v, NULL, 10) / 1000.0 : 0;
}

/* Test seams for the order of things on a loaded machine, read as a replay starts:
 * MARVIN_REPLAY_PLAY_WAITS_CAPTURE=1: after PLAY the DV replay sends nothing until a capture is
 *   running or asked for, so a test's "PLAY, then capture start" gets the tape's first frame however
 *   late its thread posts the capture start;
 * MARVIN_REPLAY_END_HOLD_FILE=<path>: at the end of its file the DV replay waits while that file exists
 *   (the capture goes on without data), so a test can look at a running capture's status after the
 *   last frame; it removes the file to let the tape end. */
static int replay_play_waits_capture(void)
{
    const char *v = getenv("MARVIN_REPLAY_PLAY_WAITS_CAPTURE");
    return v && v[0] == '1';
}

static int replay_end_held(void)
{
    const char *p = getenv("MARVIN_REPLAY_END_HOLD_FILE");
    if (!p || !p[0])
        return 0;
    FILE *f = fopen(p, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

/* The replay loops' share of what a hardware loop keeps up to date in the status (the DV and
 * analog ticks): the capture time, the writer backlog, the bytes on disk, the file-opened event
 * the signal going off without data, and the rate window behind the time-left estimate. At most every 100 ms (*last: the loop's
 * own timestamp; the HDV loop runs per 188-byte packet). Status only: the replay device ends a
 * capture at the end of its file, not by the time limits. Caller holds the lock. */
static void replay_stats(marvin_session_t *s, double *last)
{
    double now = marvin_session_now();
    if (now - *last < 0.1)
        return;
    *last = now;
    dv_signal_expire(s, now);
    slow_clock(s, now);
    if (s->state == MARVIN_STATE_CAPTURING && s->capture_start_s > 0)
        s->elapsed_s = now - s->capture_start_s;
    s->idle_s = now - idle_since(s);
    closer_collect_counts(s);
    if (!s->writer)
        return;
    marvin_writer_stats_t wst;
    marvin_writer_get_stats(s->writer, &wst);
    s->writer_backlog = wst.backlog_bytes;
    s->writer_backlog_max = wst.backlog_high_water;
    if (s->sink && s->sink->get_status) {
        marvin_sink_status_t sst;
        memset(&sst, 0, sizeof(sst));
        s->sink->get_status(s->sink, &sst);
        s->bytes_written = sst.bytes_written;
    } else {
        s->bytes_written = wst.bytes_pushed;
    }
    file_announce(s);
    rate_sample(s);
}

/* HDV .ts replay: the file is already a plain, 188-byte-aligned MPEG2-TS
 * (unlike a dv image USB dump, it carries no record / packet framing), so
 * the dump path does not apply. Instead this mirrors what
 * marvin_dvunits.c does for HDV (see its file header comment
 * and hdv_aux.h): track the PAT/PMT to learn the video PID, then cut a new
 * "picture" unit every time a TS packet on that PID has
 * payload_unit_start_indicator set (a video PES start). Each accumulated
 * picture is handed to dv_write_cb()/dv_on_unit() exactly as
 * marvin_dvunits would during a real capture. */
static int replay_run_ts(marvin_session_t *s, FILE *f)
{
    p1394_init(&s->link, &s->dev);
    marvin_session_lock(s);
    s->camera_present = 1;
    s->deck = MARVIN_DECK_PLAYING;
    marvin_session_unlock(s);
    worker_ready(s);

    dv_ctx_t ctx = { .s = s };
    memset(&s->hdv_psi, 0, sizeof(s->hdv_psi));
    double next_t = 0; /* pace_frame() deadline */
    hdv_pid_map_t map;
    memset(&map, 0, sizeof(map));
    map.pmt_pid = -1; map.video_pid = -1; map.aux_pid = -1; map.audio_pid = -1;

    uint8_t *pic = NULL;
    size_t pic_len = 0, pic_cap = 0;
    int pic_is_video = 0; /* pic starts with a video PES start; else it is what precedes the
                             first picture (SDT, PAT, PMT, audio) */
    uint8_t pkt[HDV_TS_PACKET_SIZE];
    uint64_t unplug_after = replay_unplug_after();
    int unplugged = 0;
    double stats_t = 0;
    double rewind_until = 0;

    s->loop_stop = 0;
    while (!s->loop_stop) {
        if (handle_inline_commands(s, 0)) { s->loop_stop = 1; break; }

        marvin_session_lock(s);
        capture_guard(s, 0);
        replay_stats(s, &stats_t);
        marvin_deck_state_t d = s->deck;
        if (unplug_after && s->sink && s->frames >= unplug_after)
            unplugged = 1;
        marvin_session_unlock(s);
        if (unplugged) { s->loop_stop = 1; break; }
        if (d != MARVIN_DECK_REWINDING)
            rewind_until = 0;
        if (d == MARVIN_DECK_STOPPED || d == MARVIN_DECK_PAUSED) { sleep_ms(50); continue; }
        if (d == MARVIN_DECK_REWINDING && replay_rewinding(&rewind_until))
            continue;
        if (d == MARVIN_DECK_REWINDING) {
            fseek(f, 0, SEEK_SET);
            pic_len = 0;
            memset(&map, 0, sizeof(map)); map.pmt_pid = -1; map.video_pid = -1; map.aux_pid = -1; map.audio_pid = -1;
            marvin_session_lock(s);
            s->deck = MARVIN_DECK_STOPPED;
            marvin_session_push_event(s, MARVIN_EVT_DECK, (int32_t)s->deck, NULL);
            marvin_session_unlock(s);
            continue;
        }
        if (d == MARVIN_DECK_FAST_FORWARD) {
            fseek(f, (long)HDV_TS_PACKET_SIZE * 4000, SEEK_CUR);
            sleep_ms(20);
            continue;
        }

        size_t n = fread(pkt, 1, sizeof(pkt), f);
        if (n != sizeof(pkt)) {
            /* the file's last picture ends with the file: it goes into the pass that is ending */
            if (pic_len > 0) {
                dv_write_cb(pic, pic_len, &ctx);
                if (pic_is_video)
                    dv_on_unit(MARVIN_DVUNITS_FMT_HDV, pic, pic_len, &ctx);
            }
            replay_handle_eot(s);
            fseek(f, 0, SEEK_SET);
            pic_len = 0;
            memset(&map, 0, sizeof(map)); map.pmt_pid = -1; map.video_pid = -1; map.aux_pid = -1; map.audio_pid = -1;
            continue;
        }

        hdv_scan_pat_pmt(pkt, 1, &map);
        int pid = ((pkt[1] & 0x1f) << 8) | pkt[2];
        int pusi = (pkt[1] & 0x40) != 0;
        int is_video_start = pusi && map.video_pid > 0 && pid == map.video_pid;

        if (is_video_start && pic_len > 0) {
            dv_write_cb(pic, pic_len, &ctx);
            /* What precedes the first picture is no picture: like the reassembler's PAT/PMT
             * unit, it goes to the write callback only (which keeps its PAT/PMT for the
             * file starts), not counted as a picture. */
            if (pic_is_video) {
                dv_on_unit(MARVIN_DVUNITS_FMT_HDV, pic, pic_len, &ctx);
                /* one picture emitted: real time at the stream's own rate (its sequence header) */
                int fn, fd;
                marvin_session_lock(s);
                hdv_frame_rate(s, &fn, &fd);
                marvin_session_unlock(s);
                pace_frame(&next_t, (double)fd / fn);
            }
            pic_len = 0;
        }
        if (pic_len == 0)
            pic_is_video = is_video_start;
        if (pic_len + sizeof(pkt) > pic_cap) {
            pic_cap = (pic_len + sizeof(pkt)) * 2 + 4096;
            uint8_t *grown = realloc(pic, pic_cap);
            if (!grown) { free(pic); pic = NULL; pic_cap = pic_len = 0; break; }
            pic = grown;
        }
        memcpy(pic + pic_len, pkt, sizeof(pkt));
        pic_len += sizeof(pkt);
    }
    free(pic);

    if (unplugged) {
        stream_failed(s, 0); /* the same path as a real unplug */
    } else {
        marvin_session_lock(s);
        capture_end(s, MARVIN_STOP_USER, NULL, 0);
        marvin_session_unlock(s);
    }
    fclose(f);
    return 0;
}

/* A plain MPEG-2 TS: the sync byte 0x47 at the start of each of its first (up to) four
 * 188-byte packets, whatever the file is called (a .dv file starts with a DIF header
 * block, 0x1F; a dv image USB dump starts with its magic, MCDVUSB1). */
static int replay_looks_like_ts(const uint8_t *head, size_t n)
{
    size_t packets = 0;
    for (size_t off = 0; off < n && packets < 4; off += HDV_TS_PACKET_SIZE, packets++)
        if (head[off] != HDV_TS_SYNC_BYTE)
            return 0;
    return packets > 0;
}

/* A dv image USB dump's records (marvin_fpkt's callback): a USB-side loss of stream 1 is reported
 * before the next record, as the live link does (marvin_dvlink_take_iso). */
typedef struct {
    marvin_fpkt_t *fp;
    marvin_dvunits_t *units;
    uint64_t bad_seen;
} replay_dump_t;

static void replay_dump_record(void *user, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len)
{
    replay_dump_t *rd = user;
    if (stream != MARVIN_FPKT_ST_ISO)
        return;
    const marvin_fpkt_stream_stats_t *s1 = &marvin_fpkt_stats(rd->fp)->stream[MARVIN_FPKT_ST_ISO];
    uint64_t bad = s1->lost + s1->dropped + s1->framing_errors;
    if (bad != rd->bad_seen) {
        rd->bad_seen = bad;
        marvin_dvunits_usb_loss(rd->units);
    }
    marvin_dvunits_record(rd->units, stream, rtype, p, len);
}

static int replay_run(marvin_session_t *s)
{
    const char *path = s->device_id + 7; /* "replay:<file>" */
    FILE *f = marvin_fs_fopen(path, "rb");
    if (!f) {
        worker_error(s, MARVIN_ERR_NOT_FOUND, "replay file not found");
        return -1;
    }
    uint8_t head[4 * HDV_TS_PACKET_SIZE];
    size_t head_len = fread(head, 1, sizeof(head), f);
    fseek(f, 0, SEEK_SET);
    double next_t = 0; /* pace_frame() deadline */

    /* What the file is: an HDV transport stream (by its content, or a .ts / .m2t name),
     * whole DV frames (.dv), or a dump of our dv image's USB stream (marvin_dvsynth.h: the
     * device's own format, through marvin_fpkt and marvin_dvunits as the live path). Anything else is
     * refused. */
    const char *ext = strrchr(path, '.');
    int is_dv_frames = ext && strcasecmp(ext, ".dv") == 0;
    int is_ts = replay_looks_like_ts(head, head_len) ||
                (ext && (strcasecmp(ext, ".ts") == 0 || strcasecmp(ext, ".m2t") == 0));
    if (is_ts)
        return replay_run_ts(s, f); /* closes f itself */

    int is_dump = marvin_dvusb_is_dump(head, head_len);
    if (!is_dv_frames && !is_dump) {
        fclose(f);
        worker_error(s, MARVIN_ERR_ARG, marvin_asrc_dump_design(path)
                     ? "the replay file is an analog capture dump: choose S-Video or composite"
                     : "the replay file is no DV (.dv), HDV (.ts / .m2t) or dv image USB dump");
        return -1;
    }
    p1394_init(&s->link, &s->dev); /* no transport: no real 1394 for replay */
    marvin_session_lock(s);
    s->camera_present = 1;
    s->deck = MARVIN_DECK_PLAYING;
    marvin_session_unlock(s);
    worker_ready(s);

    dv_ctx_t ctx = { .s = s };
    marvin_dvunits_out_t out = { .write = dv_write_cb, .on_unit = dv_on_unit, .on_loss = dv_on_loss, .user = &ctx };
    marvin_dvunits_t *units = is_dump ? marvin_dvunits_new(&out) : NULL;
    marvin_fpkt_t *fpk = NULL;
    replay_dump_t rd = { NULL, NULL, 0 };
    if (is_dump) {
        marvin_fpkt_config_t pc;
        memset(&pc, 0, sizeof(pc));
        pc.expect_design = MARVIN_FPKT_DESIGN_DV;
        pc.on_record = replay_dump_record;
        pc.user = &rd;
        fpk = units ? marvin_fpkt_new(&pc) : NULL;
        rd.fp = fpk;
        rd.units = units;
        if (!fpk) {
            marvin_dvunits_free(units);
            fclose(f);
            worker_error(s, MARVIN_ERR_NOMEM, "not enough memory for the replay");
            return -1;
        }
    }
    ctx.units = units;
    memset(&s->hdv_psi, 0, sizeof(s->hdv_psi));

    /* DV frames: PAL (144,000 bytes) or NTSC (120,000) by the DSF bit of the first frame's
     * header block (byte 3, bit 7), not by the file size: a whole number of NTSC frames can
     * be a whole number of PAL frames too (any multiple of 6). */
    long frame_size = 0;
    if (is_dv_frames && head_len >= 4 && (head[0] & 0xE0) == 0 && head[2] == 0) /* SCT 0, DBN 0 */
        frame_size = (head[3] & 0x80) ? DV_SEQ_COUNT_PAL * DV_SEQ_SIZE : DV_SEQ_COUNT_NTSC * DV_SEQ_SIZE;

    /* a dump: 128 units of the 8-byte magic + (endpoint, 512-byte packet) at a time */
    const size_t dump_chunk = 128u * MARVIN_DVUSB_UNIT;
    uint8_t *chunk = malloc(frame_size ? (size_t)frame_size : dump_chunk);
    unsigned units_paced = 0;
    int chunks_idle = 0; /* raw dump: chunks in a row that ended no frame */
    uint64_t unplug_after = replay_unplug_after();
    int unplugged = 0;
    double stats_t = 0;
    double hold_until = marvin_session_now() + replay_hold_s();
    int play_waits = replay_play_waits_capture();
    double rewind_until = 0;
    s->loop_stop = 0;
    while (!s->loop_stop) {
        if (handle_inline_commands(s, 0)) { s->loop_stop = 1; break; }
        if (marvin_session_now() < hold_until) {
            /* a unit that sends nothing yet: its status goes on (the no-signal time) */
            marvin_session_lock(s);
            replay_stats(s, &stats_t);
            marvin_session_unlock(s);
            sleep_ms(10);
            continue;
        }

        marvin_session_lock(s);
        capture_guard(s, 0);
        replay_stats(s, &stats_t);
        marvin_deck_state_t d = s->deck;
        int cap_on = capture_active(s);
        if (unplug_after && s->sink && s->frames >= unplug_after)
            unplugged = 1;
        marvin_session_unlock(s);
        if (unplugged) { s->loop_stop = 1; break; }
        if (d != MARVIN_DECK_REWINDING)
            rewind_until = 0;
        if (d == MARVIN_DECK_STOPPED || d == MARVIN_DECK_PAUSED) { sleep_ms(50); continue; }
        if (d == MARVIN_DECK_PLAYING && play_waits && !cap_on) { sleep_ms(5); continue; }  /* test seam */
        if (d == MARVIN_DECK_REWINDING && replay_rewinding(&rewind_until))
            continue;
        if (d == MARVIN_DECK_REWINDING) {
            fseek(f, is_dump ? MARVIN_DVUSB_MAGIC_LEN : 0, SEEK_SET);
            /* the tape starts over: so does the assembly (no half frame from before the
             * rewind glued to the first one; a real deck sends nothing while winding) */
            if (units)
                marvin_dvunits_restart(units);
            marvin_session_lock(s);
            s->deck = MARVIN_DECK_STOPPED;
            marvin_session_push_event(s, MARVIN_EVT_DECK, (int32_t)s->deck, NULL);
            marvin_session_unlock(s);
            continue;
        }
        if (d == MARVIN_DECK_FAST_FORWARD) {
            fseek(f, frame_size ? frame_size * 25 : (long)dump_chunk * 25, SEEK_CUR);
            if (units)
                marvin_dvunits_ir_restart(units);  /* a jump: what follows is no continuation */
            sleep_ms(20);
            continue;
        }

        if (is_dump && ftell(f) < MARVIN_DVUSB_MAGIC_LEN)
            fseek(f, MARVIN_DVUSB_MAGIC_LEN, SEEK_SET);
        size_t want = frame_size ? (size_t)frame_size : dump_chunk;
        size_t n = fread(chunk, 1, want, f);
        if (is_dump)
            n -= n % MARVIN_DVUSB_UNIT;
        if (n == 0 || (frame_size && n != (size_t)frame_size)) {
            if (replay_end_held()) {   /* test seam: the tape's end waits */
                if (n)
                    fseek(f, -(long)n, SEEK_CUR);
                sleep_ms(10);
                continue;
            }
            if (units) {
                /* the dump's last frame goes into the pass that is ending, and the next pass
                 * starts afresh (no half frame from the end glued to the start) */
                marvin_dvunits_restart(units);
            }
            slow_flush(&ctx, 1);
            replay_handle_eot(s);
            /* Loop the source file either way (the plan's "and loops"),
             * whether or not a capture is/was attached, so the preview
             * keeps something to show and a not-yet-multi-pass-finished
             * capture has a tape to rewind to. */
            fseek(f, is_dump ? MARVIN_DVUSB_MAGIC_LEN : 0, SEEK_SET);
            continue;
        }
        if (frame_size) {
            dv_write_cb(chunk, n, &ctx);
            dv_on_unit(MARVIN_DVUNITS_FMT_DV, chunk, n, &ctx);
        } else {
            uint64_t now = (uint64_t)(marvin_session_now() * 1000.0);
            for (size_t o = 0; o + MARVIN_DVUSB_UNIT <= n; o += MARVIN_DVUSB_UNIT) {
                marvin_fpkt_feed(fpk, chunk[o] ? 1u : 0u, chunk + o + 1, MARVIN_FPKT_SIZE, now);
            }
        }
        /* real-time pacing (NTSC 29.97 / PAL 25 fps): per frame in frame mode;
         * a raw dump per frame the reassembler emitted, so it runs at the true
         * rate too (the preview's jitter buffer and audio monitoring count on
         * it). A frame spans a few chunks; only a dump that yields no frames
         * at all sleeps, so it doesn't spin a core at full tilt. */
        if (frame_size) {
            pace_frame(&next_t, frame_size == 144000 ? 1.0 / 25.0 : 1001.0 / 30000.0);
        } else if (units_paced == ctx.units_out) {
            if (++chunks_idle > 16)
                sleep_ms(5);
        } else {
            chunks_idle = 0;
            marvin_session_lock(s);
            double period = s->is_60hz ? 1001.0 / 30000.0 : 1.0 / 25.0;
            marvin_session_unlock(s);
            while (units_paced != ctx.units_out) {
                pace_frame(&next_t, period);
                units_paced++;
            }
        }
    }
    free(chunk);

    if (units)
        marvin_dvunits_finish(units);
    marvin_fpkt_free(fpk);
    marvin_dvunits_free(units);
    if (unplugged) {
        stream_failed(s, 0); /* the same path as a real unplug */
    } else {
        marvin_session_lock(s);
        capture_end(s, MARVIN_STOP_USER, NULL, 0);
        marvin_session_unlock(s);
    }
    fclose(f);
    return 0;
}

/* ========================================================================
 * worker thread
 * ==================================================================== */

/* The worker should leave what it is waiting for: the session closes, or a newer input switch
 * came (another command, e.g. a capture stop, is handled by the bring-up that follows). */
static int worker_interrupted(marvin_session_t *s)
{
    marvin_session_lock(s);
    int stop = superseded(s);
    marvin_session_unlock(s);
    return stop;
}

/* After failed bring-ups of this unit (marvin_handover.h): waits before the next one, so a GUI
 * that reopens a unit failing its bring-up does not hammer it. 0 to go on, -1 interrupted. */
static int bringup_backoff(marvin_session_t *s)
{
    double wait = marvin_handover_backoff_s(s->device_id, marvin_session_now());
    if (wait <= 0)
        return 0;
    marvin_logf(MARVIN_LOG_INFO, "session: the last bring-up of %s failed; trying again in %.1f s\n",
                s->device_id, wait);
    double end = marvin_session_now() + wait;
    unsigned seen = 0;
    for (;;) {
        double left = end - marvin_session_now();
        if (left <= 0)
            return 0;
        marvin_session_lock(s);
        int stop = superseded(s);
        snprintf(s->step_text, sizeof(s->step_text), "Trying again in %d s", (int)ceil(left));
        marvin_session_unlock(s);
        if (stop)
            return -1;
        marvin_handover_wait(&seen, left < 0.25 ? (int)(left * 1000) + 1 : 250);
    }
}

typedef struct {
    marvin_hw_lock_t *lock;
    marvin_hw_status_t err;
} lock_try_t;

static int try_device_lock(const char *id, void *user)
{
    lock_try_t *t = user;
    t->err = marvin_hw_lock_acquire(id, &t->lock);
    return t->err == MARVIN_HW_OK;
}

/* marvin_session_open() found the unit still being let go by another holder in this process (a
 * session closed with marvin_close_async(), a GUID probe): takes the lock once it is free.
 * 0 when the lock is ours, -1 interrupted or failed (the error is set). */
static int take_deferred_lock(marvin_session_t *s)
{
    if (!s->lock_deferred)
        return 0;
    marvin_session_lock(s);
    snprintf(s->step_text, sizeof(s->step_text), "Waiting for the device to be released");
    marvin_session_unlock(s);
    marvin_logf(MARVIN_LOG_INFO, "session: waiting for %s to be released\n", s->device_id);
    double t0 = marvin_session_now();
    unsigned seen = 0;
    for (;;) {
        if (worker_interrupted(s))
            return -1;
        lock_try_t t = { NULL, MARVIN_HW_OK };
        int releasing = 0;
        if (marvin_handover_try(s->device_id, try_device_lock, &t, &releasing)) {
            marvin_session_lock(s);
            s->lock = t.lock;
            s->lock_deferred = 0;
            marvin_session_unlock(s);
            marvin_logf(MARVIN_LOG_INFO, "session: %s released after %.1f s\n", s->device_id,
                        marvin_session_now() - t0);
            return 0;
        }
        if (t.err != MARVIN_HW_ERR_BUSY || !releasing) {
            marvin_session_lock(s);
            set_error(s, t.err == MARVIN_HW_ERR_BUSY ? MARVIN_ERR_BUSY : MARVIN_ERR_INTERNAL,
                      t.err == MARVIN_HW_ERR_BUSY ? "The device is in use by another program"
                                                 : "Cannot take the device lock");
            marvin_session_unlock(s);
            return -1;
        }
        marvin_handover_wait(&seen, 250);
    }
}

static void *worker_main(void *arg)
{
    marvin_session_t *s = arg;

    for (;;) {
        pthread_mutex_lock(&s->mtx);
        while (!s->worker_stop && !s->cmd.pending)
            pthread_cond_wait(&s->cmd_posted, &s->mtx);
        if (s->worker_stop && !s->cmd.pending) {
            pthread_mutex_unlock(&s->mtx);
            break;
        }
        marvin_cmd_t cmd = s->cmd;
        pthread_mutex_unlock(&s->mtx);

        if (cmd.kind == MARVIN_CMD_CLOSE) {
            pthread_mutex_lock(&s->mtx);
            s->cmd.pending = 0; s->cmd.kind = MARVIN_CMD_NONE;
            pthread_cond_broadcast(&s->cmd_idle);
            pthread_mutex_unlock(&s->mtx);
            break;
        }

        if (cmd.kind == MARVIN_CMD_SET_INPUT) {
            pthread_mutex_lock(&s->mtx);
            s->cmd.pending = 0; s->cmd.kind = MARVIN_CMD_NONE;
            pthread_cond_broadcast(&s->cmd_idle);
            /* marvin_set_input() set it to end the loop that ran; from here on it means "leave
             * this bring-up" (a newer input switch, or the close): the bring-up checks it */
            s->loop_stop = s->worker_stop;
            s->input = cmd.input;
            s->stream_kind_known = 0;
            marvin_fmtwatch_init(&s->fmtw); /* a new input: its format is learnt afresh */
            marvin_tapesys_reset(&s->tapesys);
            marvin_tapespeed_reset(&s->tapespeed);
            s->signal = 0;
            s->video_unlocked = 0;
            s->hdv_tc_live = 0;
            reset_frame_counters(s);
            s->camera_present = -1;
            s->eject_asked = 0;
            s->reconnecting = 0;
            s->dv_rescan = 0;
            s->analog_restart = 0;
            strncpy(s->step_text, "Preparing the device", sizeof(s->step_text) - 1);
            s->progress_pct = -1;
            s->capture_want_start = 0;
            s->rewind_before_capture = 0;
            set_state(s, MARVIN_STATE_PREPARING);
            pthread_mutex_unlock(&s->mtx);

            marvin_logf(MARVIN_LOG_DEBUG, "session: selecting the %s input\n",
                        cmd.input == MARVIN_INPUT_DV ? "DV/HDV" : cmd.input == MARVIN_INPUT_SVIDEO ? "S-Video" : "composite");
            if (!s->is_replay && !s->dev.handle) {
                /* a new session on a unit whose bring-up just failed: not at once again */
                if (bringup_backoff(s) != 0 || take_deferred_lock(s) != 0)
                    continue;
                marvin_hw_status_t pst = marvin_hw_open_by_id(&s->dev, s->device_id);
                if (pst != MARVIN_HW_OK) {
                    char omsg[MARVIN_TEXT_MAX], why[MARVIN_TEXT_MAX - 32];
                    marvin_hw_enum_entry_t others[16];
                    int connected = pst == MARVIN_HW_ERR_NOT_FOUND ? marvin_hw_enumerate(others, 16) : 0;
                    marvin_session_lock(s);
                    if (pst == MARVIN_HW_ERR_BUSY)  /* not our lock: another program has it */
                        snprintf(omsg, sizeof(omsg), "%s", marvin_ui_device_held_elsewhere_text());
                    else if (connected > 0) {
                        marvin_devsel_no_match_text(s->device_id, connected, why, sizeof(why));
                        snprintf(omsg, sizeof(omsg), "Cannot open the device: %s", why);
                    } else
                        snprintf(omsg, sizeof(omsg), "Cannot open the device: %s", marvin_hw_strerror(pst));
                    set_error(s, pst == MARVIN_HW_ERR_BUSY ? MARVIN_ERR_BUSY
                                 : pst == MARVIN_HW_ERR_BAD_FD ? MARVIN_ERR_NOT_FOUND
                                 : pst == MARVIN_HW_ERR_FD_UNSUPPORTED ? MARVIN_ERR_ARG : MARVIN_ERR_USB, omsg);
                    marvin_session_unlock(s);
                    continue;
                }
                /* Publish the unit's GUID in the lock record straight away,
                 * so other windows can label it; the analog bring-up never
                 * reads it on its own. */
                uint32_t ghi, glo;
                if (marvin_hw_read_guid(&s->dev, &ghi, &glo) == MARVIN_HW_OK)
                    marvin_hw_lock_update(s->lock, MARVIN_HW_LOCK_PREPARING, ghi, glo);
            }

            if (!s->is_replay) {
                s->dev.progress = session_progress;
                s->dev.progress_user = s;
                /* a newer input switch or the close leaves the bring-up at its next step */
                s->dev.cancel = &s->loop_stop;
            }

            if (cmd.input == MARVIN_INPUT_DV) {
                do_run_dv(s);
            } else if (s->is_replay && !marvin_asrc_dump_design(s->device_id + 7)) {
                /* a DV/HDV replay file: there is no analog hardware to bring up */
                marvin_session_lock(s);
                set_error(s, MARVIN_ERR_STATE, "The replay device only provides the DV / HDV input "
                          "(an analog input needs an analog capture dump, fw-acap-capture --raw)");
                marvin_session_unlock(s);
            } else if (s->is_replay) {
                /* an analog capture dump through the analog source, in real time */
                do_run_analog_any(s, cmd.input, 0);
            } else {
                /* S-Video <-> composite needs no new bring-up when the analog design is
                 * still up from the last run on this device. */
                do_run_analog_any(s, cmd.input, s->analog_valid && s->dev.handle != NULL);
            }
            /* returning here means the loop was told to stop (new
             * SET_INPUT, or CLOSE): go back to the top and process it. */
            continue;
        }

        /* Any other command with nothing streaming (e.g. capture/deck
         * posted before marvin_set_input has ever run): nothing to attach to. A
         * stop has nothing to stop, and after an error the error stays what
         * the session shows. */
        pthread_mutex_lock(&s->mtx);
        if (cmd.kind != MARVIN_CMD_CAPTURE_STOP && s->state != MARVIN_STATE_ERROR)
            set_error(s, MARVIN_ERR_STATE, "no input selected yet");
        s->cmd.pending = 0; s->cmd.kind = MARVIN_CMD_NONE;
        pthread_cond_broadcast(&s->cmd_idle);
        pthread_mutex_unlock(&s->mtx);
    }
    return NULL;
}

/* How long a command waits for the worker to take the one before it. The worker takes a
 * command within a tick while an input runs; it can take much longer while it finishes files
 * (closer_drain_unlocked()) or brings a device up, and an API call must not block that long. */
#define MARVIN_CMD_SLOT_WAIT_MS 1000

/* Makes room for a command of the given kind in the mailbox: waits (the lock released meanwhile)
 * until the worker took the one still pending, MARVIN_ERR_STATE if it does not in time. A new input
 * may replace an input switch not taken yet. The caller checks the session's state after this (it
 * may have changed while waiting) and then calls put_cmd() without releasing the lock in between.
 * Caller holds the lock. */
static marvin_status_t cmd_slot_wait(marvin_session_t *s, marvin_cmd_kind_t kind)
{
    if (kind == MARVIN_CMD_SET_INPUT && s->cmd.pending && s->cmd.kind == MARVIN_CMD_SET_INPUT)
        return MARVIN_OK;
    double deadline = marvin_session_now() + MARVIN_CMD_SLOT_WAIT_MS / 1000.0;
    const char *where = s->mtx_where;
    while (s->cmd.pending && !s->worker_stop) {
        double left = deadline - marvin_session_now();
        if (left <= 0)
            break;
        marvin_cond_timedwait_ms(&s->cmd_idle, &s->mtx, (long)(left * 1000.0) + 1);
        s->mtx_where = where;            /* the wait let the lock go: not held meanwhile */
        s->mtx_t0 = marvin_session_now();
    }
    return s->cmd.pending || s->worker_stop ? MARVIN_ERR_STATE : MARVIN_OK;
}

/* Hands a command to the worker (after cmd_slot_wait()); returns at once, the command runs
 * on the worker thread. Caller holds the lock. */
static void put_cmd(marvin_session_t *s, const marvin_cmd_t *cmd)
{
    s->cmd = *cmd;
    s->cmd.pending = 1;
    pthread_cond_signal(&s->cmd_posted);
}

/* ========================================================================
 * public (engine-level) API
 * ==================================================================== */

/* What marvin_session_open() made before the worker exists, and the session itself (a failed
 * open). Each part may be missing. */
static void session_free_parts(marvin_session_t *s)
{
    marvin_closer_destroy(s->closer);
    marvin_previewer_destroy(s->preview);
    marvin_hdv_audio_destroy(s->hdv_audio);
    dv_slow_free(&s->slow);
    marvin_monbuf_free(&s->mon);
    marvin_freeprobe_release(s->free_status);
    marvin_freeprobe_release(s->free_guard);
    pthread_mutex_destroy(&s->mtx);
    pthread_cond_destroy(&s->cmd_posted);
    pthread_cond_destroy(&s->cmd_idle);
    pthread_mutex_destroy(&s->evq_mtx);
    pthread_mutex_destroy(&s->mon_mtx);
    free(s);
}

marvin_status_t marvin_session_open(const char *device_id, marvin_session_t **out)
{
    if (!out)
        return MARVIN_ERR_ARG;
    /* "fd:N" is checked now (malformed, closed, or a platform that cannot use it), not at
     * the first marvin_set_input(), where the device is actually opened. */
    marvin_hw_status_t fdst = marvin_hw_check_fd_id(device_id);
    if (fdst != MARVIN_HW_OK) {
        marvin_logf(MARVIN_LOG_ERROR, "marvin_open: \"%s\": %s\n", device_id,
                    fdst == MARVIN_HW_ERR_BAD_FD
                     ? "expected fd:N, N being an open file descriptor of the USB device"
                     : marvin_hw_strerror(fdst));
        return MARVIN_ERR_ARG;
    }
    char resolved[MARVIN_PATH_MAX];
    int rr = resolve_device_id(device_id, resolved, sizeof(resolved));
    if (rr == -2)
        return MARVIN_ERR_BUSY;  /* by serial: the unit(s) not checked stayed in use (logged) */
    if (rr != 0)
        return MARVIN_ERR_NOT_FOUND;

    marvin_session_t *s = calloc(1, sizeof(*s));
    if (!s)
        return MARVIN_ERR_NOMEM;
    s->est_left_shown = -1;
    s->counters_t0 = marvin_session_now();
    marvin_str_copy(s->device_id, sizeof(s->device_id), resolved);
    s->opened_by_id = marvin_devsel_is_explicit_id(device_id);
    s->is_replay = strncmp(resolved, "replay:", 7) == 0;
    pthread_mutex_init(&s->mtx, NULL);
    pthread_cond_init(&s->cmd_posted, NULL);
    marvin_cond_init_timed(&s->cmd_idle);
    pthread_mutex_init(&s->evq_mtx, NULL);
    pthread_mutex_init(&s->mon_mtx, NULL);
    s->free_status = marvin_freeprobe_create(fat32_and_free);
    s->free_guard = marvin_freeprobe_create(fat32_and_free);
    s->requested_std = MARVIN_STD_AUTO;
    s->aspect_override = MARVIN_ASPECT_AUTO;
    marvin_tapeend_reset(&s->tapeend);
    s->tape_percent = -1;
    s->camera_present = -1;
    s->eject_asked = 0;
    s->progress_pct = -1;
    marvin_fmtwatch_init(&s->fmtw);
    marvin_tapesys_reset(&s->tapesys);
    marvin_tapespeed_reset(&s->tapespeed);
    s->preview = marvin_previewer_create();
    s->hdv_audio = marvin_hdv_audio_create(marvin_session_feed_monitor_audio, s);
    s->closer = marvin_closer_create(file_closed, s);
    marvin_monbuf_init(&s->mon);
    marvin_hw_analog_config_defaults(&s->analog_cfg);
    marvin_hw_picture_defaults(&s->want_picture);
    for (int c = MARVIN_CTL_DECODER; c < MARVIN_CTL_COUNT; c++)
        s->sw_opts[c - MARVIN_CTL_DECODER] = marvin_controls_desc((marvin_control_t)c)->def;
    conceal_from_settings(&s->conceal);
    s->sw_opts[MARVIN_CTL_UNLOCKED - MARVIN_CTL_DECODER] = unlocked_ctl(s->conceal.unlocked);
    s->asrc = g_asrc;   /* the analog source registered for the process (NULL: no analog input) */

    if (!s->closer || !s->mon.buf) {
        session_free_parts(s);
        return MARVIN_ERR_NOMEM;
    }

    if (!s->is_replay) {
        /* Still being let go by another holder in this process (marvin_close_async(), a GUID
         * probe): the worker takes the lock once it is free, so no caller waits for USB. */
        lock_try_t t = { NULL, MARVIN_HW_OK };
        int releasing = 0;
        /* Held by someone that has not published a GUID: most likely only for a moment (another
         * process reading the unit's serial for its own lookup, or listing it), so it is asked
         * again for up to MARVIN_DEVWAIT_LOCK_S. A session that has the unit open publishes its
         * GUID right after opening it: that is "in use" at once. */
        double lock_t0 = marvin_session_now();
        int lock_ok, lock_logged = 0;
        for (;;) {
            lock_ok = marvin_handover_try(resolved, try_device_lock, &t, &releasing);
            if (lock_ok || t.err != MARVIN_HW_ERR_BUSY || releasing)
                break;
            marvin_hw_lock_info_t li;
            int brief = marvin_hw_lock_query(resolved, &li) == MARVIN_HW_OK &&
                        (!li.held || !li.guid_known);
            if (!marvin_devwait_again(marvin_session_now() - lock_t0, MARVIN_DEVWAIT_LOCK_S, brief))
                break;
            if (!lock_logged) {
                lock_logged = 1;
                marvin_logf(MARVIN_LOG_DEBUG, "marvin_open: %s is held by process %u for a moment; "
                            "asking again\n", resolved, (unsigned)li.owner_pid);
            }
            sleep_ms(MARVIN_DEVWAIT_STEP_MS);
        }
        if (lock_ok) {
            s->lock = t.lock;
        } else if (t.err == MARVIN_HW_ERR_BUSY && releasing) {
            s->lock_deferred = 1;
            marvin_logf(MARVIN_LOG_DEBUG, "marvin_open: %s is still being released here; "
                        "the session takes it when it is free\n", resolved);
        } else {
            session_free_parts(s);
            return t.err == MARVIN_HW_ERR_BUSY ? MARVIN_ERR_BUSY : MARVIN_ERR_INTERNAL;
        }
    }

    s->state = MARVIN_STATE_CLOSED;
    if (marvin_thread_create_masked(&s->worker_thread, worker_main, s) != 0) {
        marvin_hw_lock_release(s->lock);
        session_free_parts(s);
        return MARVIN_ERR_INTERNAL;
    }
    s->worker_started = 1;
    *out = s;
    return MARVIN_OK;
}

void marvin_session_close(marvin_session_t *s)
{
    if (!s)
        return;
    marvin_session_script_shutdown(s); /* it needs the worker to finalise a capture */
    s->loop_stop = 1;
    marvin_cmd_t cmd = { .kind = MARVIN_CMD_CLOSE };
    pthread_mutex_lock(&s->mtx);
    s->worker_stop = 1;
    s->loop_stop = 1;   /* again under the lock: a worker taking a SET_INPUT just now resets it */
    s->cmd = cmd;
    s->cmd.pending = 1;
    pthread_cond_signal(&s->cmd_posted);
    pthread_mutex_unlock(&s->mtx);
    marvin_handover_kick();  /* a worker waiting for a hand-over or a back-off */
    if (s->worker_started)
        pthread_join(s->worker_thread, NULL);
    rate_flush(s);

    hand_over_file(s);
    marvin_closer_destroy(s->closer); /* before the event queue it reports to goes */
    marvin_holdback_free(&s->hold);
    marvin_split_free(&s->split);
    /* the worker is gone: the DV link and the analog source off, the image's outputs held (PA3) */
    if (s->dvlink) {
        marvin_dvlink_free(s->dvlink);  /* down first */
        s->dvlink = NULL;
    }
    if (s->asrc_ctx) {
        s->asrc->close(s->asrc_ctx);
        s->asrc_ctx = NULL;
    }
    raw_samples_close(s);
    if (s->bu_open)
        marvin_hw_bringup_quiesce(&s->bu);
    /* The interface is released before the lock, so whoever takes the lock next can claim it
     * at once instead of failing with a USB error. */
    if (!s->is_replay)
        marvin_hw_close(&s->dev);
    marvin_hw_lock_release(s->lock);
    marvin_previewer_destroy(s->preview);
    marvin_hdv_audio_destroy(s->hdv_audio);
    dv_slow_free(&s->slow);
    marvin_monbuf_free(&s->mon);
    free(s->hdv_unit_buf);
    pthread_mutex_destroy(&s->mtx);
    pthread_cond_destroy(&s->cmd_posted);
    pthread_cond_destroy(&s->cmd_idle);
    pthread_mutex_destroy(&s->evq_mtx);
    pthread_mutex_destroy(&s->mon_mtx);
    marvin_freeprobe_release(s->free_status);
    marvin_freeprobe_release(s->free_guard);
    free(s);
}

typedef struct {
    marvin_session_t *s;
    char id[MARVIN_PATH_MAX];
} async_close_t;

static void *async_close_main(void *arg)
{
    async_close_t *a = arg;
    double t0 = marvin_session_now();
    marvin_session_close(a->s);
    double took = marvin_session_now() - t0;
    marvin_logf(took > 2.0 ? MARVIN_LOG_INFO : MARVIN_LOG_DEBUG, "session: %s closed in %.1f s\n", a->id, took);
    marvin_handover_end(a->id);
    free(a);
    return NULL;
}

void marvin_session_close_async(marvin_session_t *s)
{
    if (!s)
        return;
    async_close_t *a = calloc(1, sizeof(*a));
    if (!a) {
        marvin_session_close(s);
        return;
    }
    a->s = s;
    snprintf(a->id, sizeof(a->id), "%s", s->device_id);
    /* Registered before anything is stopped, so a marvin_open() of the same unit made right after
     * this returns already finds it being released. */
    marvin_handover_begin(a->id);
    /* Stop the loops now, so the worker is on its way out before the close thread runs. */
    s->loop_stop = 1;
    marvin_handover_kick();
    pthread_t th;
    if (marvin_thread_create_masked(&th, async_close_main, a) == 0) {
        pthread_detach(th);
    } else {
        async_close_main(a);
    }
}

int marvin_session_close_wait(int timeout_ms)
{
    return marvin_handover_wait_all(timeout_ms);
}

marvin_status_t marvin_session_set_input(marvin_session_t *s, marvin_input_t input)
{
    if (!s) return MARVIN_ERR_ARG;
    if (input != MARVIN_INPUT_DV && input != MARVIN_INPUT_SVIDEO && input != MARVIN_INPUT_COMPOSITE)
        return MARVIN_ERR_ARG;
    /* no analog input until an analog source is registered (marvin_asrc.h): refused at once, the
     * running input stays */
    if (input != MARVIN_INPUT_DV && !s->asrc)
        return MARVIN_ERR_UNSUPPORTED;
    marvin_session_lock(s);
    if (cmd_slot_wait(s, MARVIN_CMD_SET_INPUT) != MARVIN_OK || s->state == MARVIN_STATE_CAPTURING) {
        marvin_session_unlock(s);
        return MARVIN_ERR_STATE;
    }
    /* Say so at once: stopping the running input can take a moment, and until
     * then the status would keep describing the old one. The command is posted
     * under the same lock, so the worker's READY for the old input cannot come
     * in between (worker_ready()). */
    s->input = input;
    if (s->state != MARVIN_STATE_PREPARING)
        set_state(s, MARVIN_STATE_PREPARING);
    snprintf(s->step_text, sizeof(s->step_text), "Stopping the current input");
    s->progress_pct = -1;
    s->signal = 0;
    s->video_unlocked = 0;
    s->camera_present = -1;
    s->eject_asked = 0;
    s->deck = MARVIN_DECK_UNKNOWN;
    s->deck_busy = 0;
    s->tape_percent = -1;
    s->timecode[0] = 0;
    s->loop_stop = 1;
    marvin_cmd_t cmd = { .kind = MARVIN_CMD_SET_INPUT, .input = input };
    put_cmd(s, &cmd);
    marvin_session_unlock(s);
    return MARVIN_OK;
}

marvin_status_t marvin_session_set_standard(marvin_session_t *s, marvin_std_t std)
{
    if (!s) return MARVIN_ERR_ARG;
    if ((unsigned)std >= MARVIN_STD_COUNT) return MARVIN_ERR_ARG;
    marvin_session_lock(s);
    /* the frame geometry of a running capture cannot change */
    if (s->state == MARVIN_STATE_CAPTURING || s->state == MARVIN_STATE_STOPPING) {
        marvin_session_unlock(s);
        return MARVIN_ERR_STATE;
    }
    s->requested_std = std;
    s->ctl_dirty_picture = 1;   /* the software decoder's own detection: on with Auto, else off */
    marvin_session_unlock(s);
    return MARVIN_OK;
}

/* The picture field a decoder control keeps its value in; NULL for the audio gain. */
static int *picture_field(marvin_hw_picture_t *p, marvin_control_t c)
{
    switch (c) {
    case MARVIN_CTL_BRIGHTNESS:    return &p->brightness;
    case MARVIN_CTL_CONTRAST:      return &p->contrast;
    case MARVIN_CTL_SATURATION:    return &p->saturation;
    case MARVIN_CTL_HUE:           return &p->hue;
    case MARVIN_CTL_SHARPNESS:     return &p->sharpness;
    case MARVIN_CTL_VIDEO_AGC:     return &p->video_agc;
    case MARVIN_CTL_VIDEO_GAIN:    return &p->video_gain;
    case MARVIN_CTL_WHITE_PEAK:    return &p->white_peak;
    case MARVIN_CTL_COLOUR_AGC:    return &p->chroma_agc;
    case MARVIN_CTL_COLOUR_GAIN:   return &p->chroma_gain;
    case MARVIN_CTL_FORCE_COLOUR:  return &p->force_colour;
    case MARVIN_CTL_COLOUR_BANDWIDTH: return &p->chroma_bw;
    case MARVIN_CTL_COLOUR_LOCK:    return &p->colour_lock;
    case MARVIN_CTL_COMB_FILTER:    return &p->comb_filter;
    case MARVIN_CTL_PREFILTER:      return &p->prefilter;
    case MARVIN_CTL_PEAKING_CENTRE: return &p->peaking_centre;
    default:                        return NULL;
    }
}

/* Where control c keeps its value: the picture fields, or the software decoder's options. */
static int *ctl_field(marvin_session_t *s, marvin_control_t c)
{
    if (c >= MARVIN_CTL_DECODER && c < MARVIN_CTL_COUNT)
        return &s->sw_opts[c - MARVIN_CTL_DECODER];
    return picture_field(&s->want_picture, c);
}

/* A change of control c restarts the analog source (the other image, field order, frame size), so
 * not while a capture runs. */
static int ctl_restarts(marvin_control_t c)
{
    return c == MARVIN_CTL_DECODER || c == MARVIN_CTL_FIELD_ORDER || c == MARVIN_CTL_SW_FULL_FRAME;
}

/* Whether control c does anything now (session locked): hue and the comb filter exist for
 * NTSC only (the chosen standard, or with Auto the detected one), the colour options not for
 * SECAM, a fixed gain only while its AGC is off, the white peak limiter only with the AGC, the
 * sharpening centre only with the chroma trap (composite). */
static int control_enabled(const marvin_session_t *s, marvin_control_t c)
{
    marvin_std_t std = s->requested_std;
    if (std == MARVIN_STD_AUTO)
        std = s->detected_std;
    int ntsc = std == MARVIN_STD_NTSC || std == MARVIN_STD_NTSC_443 || std == MARVIN_STD_NTSC_J;
    const marvin_hw_picture_t *p = &s->want_picture;
    if (c == MARVIN_CTL_FIELD_ORDER || c == MARVIN_CTL_SW_FULL_FRAME)
        return s->state != MARVIN_STATE_STOPPING && !capture_active(s);
    if (c == MARVIN_CTL_DECODER && !marvin_hw_mode_image(NULL, MARVIN_HW_MODE_ARAW, NULL, 0))
        return 0;   /* araw not on this platform (phones): the hardware decoder only */
    if (SW_OPT(s, MARVIN_CTL_DECODER)) {
        /* the software decoder: no hue (none in its config yet), no sharpness; its own gain control; the choice itself not while a
         * capture runs (the picture restarts) */
        switch (c) {
        case MARVIN_CTL_HUE:
        case MARVIN_CTL_SHARPNESS:  return 0;
        case MARVIN_CTL_CHROMA_DELAY: return s->input == MARVIN_INPUT_SVIDEO;  /* composite has no separate C */
        case MARVIN_CTL_VIDEO_GAIN: return !SW_OPT(s, MARVIN_CTL_SW_AUTO_GAIN);
        case MARVIN_CTL_DECODER:    return s->state != MARVIN_STATE_STOPPING && !capture_active(s);
        default:                    return 1;
        }
    }
    switch (c) {
    case MARVIN_CTL_DECODER:       return s->state != MARVIN_STATE_STOPPING && !capture_active(s);
    case MARVIN_CTL_HUE:
    case MARVIN_CTL_COMB_FILTER:   return ntsc;
    case MARVIN_CTL_VIDEO_GAIN:    return !p->video_agc;
    case MARVIN_CTL_WHITE_PEAK:    return p->video_agc;
    case MARVIN_CTL_COLOUR_AGC:
    case MARVIN_CTL_COLOUR_BANDWIDTH:
    case MARVIN_CTL_COLOUR_LOCK:    return std != MARVIN_STD_SECAM;
    case MARVIN_CTL_COLOUR_GAIN:    return std != MARVIN_STD_SECAM && !p->chroma_agc;
    case MARVIN_CTL_PEAKING_CENTRE: return s->input != MARVIN_INPUT_SVIDEO;
    default:                        return 1;
    }
}

marvin_status_t marvin_session_get_control(marvin_session_t *s, marvin_control_t c, marvin_control_info_t *out)
{
    if (!s || !out) return MARVIN_ERR_ARG;
    const marvin_control_desc_t *d = marvin_controls_desc(c);
    if (!d) return MARVIN_ERR_ARG;
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    out->min = d->min; out->max = d->max; out->step = d->step; out->def = d->def;
    marvin_session_lock(s);
    strncpy(out->label, marvin_controls_label(c, SW_OPT(s, MARVIN_CTL_DECODER) != 0), sizeof(out->label) - 1);
    int *f = ctl_field(s, c);
    out->value = f ? *f : c == MARVIN_CTL_AUDIO_GAIN ? s->want_gain_db10 : d->def;
    out->enabled = control_enabled(s, c);
    /* the software decoder's automatic gain: the slider shows the gain it has set now (the user's
     * fixed value stays in want_picture; the control is disabled, so a GUI never writes this back) */
    if (c == MARVIN_CTL_VIDEO_GAIN && SW_OPT(s, MARVIN_CTL_DECODER) && SW_OPT(s, MARVIN_CTL_SW_AUTO_GAIN) &&
        s->analog_gain_valid)
        out->value = s->analog_gain_live;
    if (c == MARVIN_CTL_CHROMA_DELAY && !SW_OPT(s, MARVIN_CTL_DECODER)) {
        /* the decoder chip does whole pixels; the exact value stays for the software decoder */
        out->min = MARVIN_CHROMA_DELAY_HW_MIN * 10;
        out->max = MARVIN_CHROMA_DELAY_HW_MAX * 10;
        out->step = 10;
        out->value = marvin_controls_chroma_delay_px(out->value) * 10;
    }
    marvin_session_unlock(s);
    return MARVIN_OK;
}

void marvin_session_control_live_text(marvin_session_t *s, marvin_control_t c, char *out, size_t cap)
{
    if (!out || !cap) return;
    out[0] = 0;
    if (!s || (c != MARVIN_CTL_VIDEO_GAIN && c != MARVIN_CTL_SW_AUTO_GAIN)) return;
    marvin_session_lock(s);
    if (SW_OPT(s, MARVIN_CTL_DECODER))
        marvin_controls_peak_text(s->analog_peak_now, s->analog_peak_recent, out, cap);
    marvin_session_unlock(s);
}

marvin_status_t marvin_session_set_control(marvin_session_t *s, marvin_control_t c, int32_t value)
{
    if (!s || !marvin_controls_desc(c)) return MARVIN_ERR_ARG;
    if (c == MARVIN_CTL_RESERVED_2) return MARVIN_OK;  /* keeps no value */
    value = marvin_controls_clamp(c, value);
    marvin_session_lock(s);
    if (ctl_restarts(c) && value != *ctl_field(s, c) &&
        (s->state == MARVIN_STATE_STOPPING || capture_active(s))) {
        marvin_session_unlock(s);
        return MARVIN_ERR_STATE;  /* the picture would restart in the middle of the file */
    }
    if (c == MARVIN_CTL_AUDIO_GAIN) {
        s->want_gain_db10 = value;
        s->ctl_dirty_gain = 1;
    } else if (c == MARVIN_CTL_UNLOCKED) {
        *ctl_field(s, c) = value;
        s->conceal.unlocked = unlocked_conceal(value);
        s->ctl_dirty_policy = 1;
    } else {
        *ctl_field(s, c) = value;
        if (c == MARVIN_CTL_CHROMA_DELAY)  /* the chip delays the luma instead: chroma right = luma early */
            s->want_picture.luma_delay = -marvin_controls_chroma_delay_px(value);
        s->ctl_dirty_picture = 1; /* the worker applies it (analog_tick) */
    }
    if (ctl_restarts(c) && s->state == MARVIN_STATE_READY &&
        s->input != MARVIN_INPUT_DV) {
        /* The other image (acap / araw) is due: a new bring-up. Said at once (PREPARING), so a
         * capture start right after this waits for it (marvin_session_capture_start() needs READY;
         * the script runner and the GUIs wait for READY) instead of starting on the image that
         * runs now; the worker starts it at its next tick (analog_tick()). The standard it runs
         * at: the chosen one, with Auto the detected one. */
        if (!analog_image_current_locked(s, analog_target_std(s), NULL, 0)) {
            s->decoder_restart = 1;
            snprintf(s->step_text, sizeof(s->step_text),
                     c == MARVIN_CTL_DECODER    ? "Switching the decoder"
                     : c == MARVIN_CTL_FIELD_ORDER ? "Switching the field order"
                                                : "Switching the frame size");
            s->progress_pct = -1;
            set_state(s, MARVIN_STATE_PREPARING);
        }
    }
    marvin_session_unlock(s);
    return MARVIN_OK;
}

marvin_status_t marvin_session_get_analog_conceal(marvin_session_t *s, marvin_analog_conceal_t *out)
{
    if (!s || !out || out->size < offsetof(marvin_analog_conceal_t, unlocked)) return MARVIN_ERR_ARG;
    marvin_session_lock(s);
    marvin_anacap_policy_t p = session_policy_locked(s);
    marvin_session_unlock(s);
    out->heavy_percent = (int)(p.heavy_frac * 100.0 + 0.5);
    out->light = (marvin_conceal_t)p.light;
    out->heavy = (marvin_conceal_t)p.heavy;
    out->missing = (marvin_conceal_t)p.missing;
    out->novideo = (marvin_conceal_t)p.novideo;
    if (out->size >= sizeof(*out))
        out->unlocked = (marvin_conceal_t)p.unlocked;
    return MARVIN_OK;
}

marvin_status_t marvin_session_set_analog_conceal(marvin_session_t *s, const marvin_analog_conceal_t *in)
{
    int has_unl = in && in->size >= sizeof(*in);
    if (!s || !in || in->size < offsetof(marvin_analog_conceal_t, unlocked) || in->heavy_percent < 0 ||
        in->heavy_percent > 100 || (has_unl && (unsigned)in->unlocked >= MARVIN_CONCEAL_COUNT) ||
        (unsigned)in->light >= MARVIN_CONCEAL_COUNT || (unsigned)in->heavy >= MARVIN_CONCEAL_COUNT ||
        (unsigned)in->missing >= MARVIN_CONCEAL_COUNT || (unsigned)in->novideo >= MARVIN_CONCEAL_COUNT)
        return MARVIN_ERR_ARG;
    marvin_session_lock(s);
    s->conceal.heavy_frac = in->heavy_percent / 100.0;
    s->conceal.light = (marvin_anacap_conceal_t)in->light;
    s->conceal.heavy = (marvin_anacap_conceal_t)in->heavy;
    s->conceal.missing = (marvin_anacap_conceal_t)in->missing;
    s->conceal.novideo = (marvin_anacap_conceal_t)in->novideo;
    if (has_unl) {
        /* pass or repeat; black is no longer a choice for it: hidden as repeat */
        s->conceal.unlocked = in->unlocked == MARVIN_CONCEAL_PASS ? MARVIN_ANACAP_C_PASS : MARVIN_ANACAP_C_REPEAT;
        s->sw_opts[MARVIN_CTL_UNLOCKED - MARVIN_CTL_DECODER] = unlocked_ctl(s->conceal.unlocked);
    }
    /* READY on an analog input: the stream restarts with it (as for a standard change) */
    if (s->state == MARVIN_STATE_READY && s->input != MARVIN_INPUT_DV && s->asrc_ctx && !s->analog_restart) {
        s->analog_restart = 1;
        s->analog_target_std = s->analog_cfg.standard;
    }
    marvin_session_unlock(s);
    return MARVIN_OK;
}

marvin_status_t marvin_session_get_analog_stats(marvin_session_t *s, marvin_analog_stats_t *out)
{
    if (!s || !out || out->size < offsetof(marvin_analog_stats_t, slots_unlocked)) return MARVIN_ERR_ARG;
    uint32_t size = out->size;
    memset(out, 0, size < sizeof(*out) ? size : sizeof(*out));   /* an older caller's struct is shorter */
    out->size = size;
    marvin_session_lock(s);
    marvin_anacap_stats_t a = s->analog_stats;
    out->valid = s->analog_stats_valid;
    out->image = s->analog_raw ? MARVIN_CAPTURE_IMAGE_ARAW : MARVIN_CAPTURE_IMAGE_ACAP;
    marvin_asrc_hostbuf_t hb = s->analog_hb;
    marvin_session_unlock(s);
    if (!out->valid)
        return MARVIN_OK;
    out->slots = a.slots; out->slots_good = a.slots_good; out->slots_damaged = a.slots_damaged;
    out->slots_repeated = a.slots_repeated; out->slots_black = a.slots_black; out->slots_novideo = a.slots_novideo;
    out->slots_patched = a.slots_patched; out->slots_passed = a.slots_passed;
    out->frames_heavy = a.frames_heavy; out->frames_missing = a.frames_missing; out->frames_extra = a.frames_extra;
    out->lines = a.lines; out->lines_long = a.lines_long; out->lines_short = a.lines_short;
    out->lines_other_flags = a.lines_other_flags; out->lines_missing = a.lines_missing; out->lines_vdrop = a.lines_vdrop;
    out->rows_missing = a.rows_missing; out->rows_bad = a.rows_bad; out->rows_patched = a.rows_patched;
    out->sync_losses = a.sync_losses; out->resyncs = a.resyncs; out->clk_restarts = a.clk_restarts;
    out->raw_records = a.raw_records; out->raw_lost = a.raw_lost; out->yc_slips = a.yc_slips;
    out->raw_badcode = a.raw_badcode; out->dec_frames = a.dec_frames; out->dec_nolock = a.dec_nolock;
    out->audio_samples = a.audio_samples; out->audio_fill = a.audio_fill; out->audio_gaps = a.audio_gaps;
    out->audio_jumps = a.audio_jumps; out->packets = a.packets; out->packets_lost = a.packets_lost;
    out->crc_errors = a.crc_errors; out->fpga_dropped_records = a.fpga_dropped_records; out->speed = a.speed;
    if (size >= offsetof(marvin_analog_stats_t, fields_dead) + sizeof(out->fields_dead)) {
        out->slots_unlocked = a.slots_unlocked; out->unlocks = a.unlocks;
        out->fields_vcut = a.fields_vcut; out->fields_dead = a.fields_dead;
    }
    if (size >= offsetof(marvin_analog_stats_t, host_behind) + sizeof(out->host_behind) && hb.valid) {
        out->host_buffer_used = hb.used; out->host_buffer_size = hb.cap; out->host_buffer_max = hb.max_used;
        out->host_lag_ms = hb.lag_ms; out->host_lag_max_ms = hb.max_lag_ms;
        out->host_lost = hb.lost; out->host_behind = hb.state;
    }
    return MARVIN_OK;
}

static void devbuf_out(marvin_device_buffer_t *d, const marvin_devbuf_obs_t *o, int since)
{
    d->known = o->lo >= 0;
    d->peak_lo = o->lo;
    d->peak_hi = o->hi;
    d->full = o->full;
    d->since_start = since;
    d->peak = o->est;
    d->average = marvin_devbuf_avg(o);
    if (!d->known && (d->peak >= 0 || d->average >= 0))
        d->known = 1;
}

marvin_status_t marvin_session_get_device_buffers(marvin_session_t *s, marvin_device_buffers_t *out)
{
    if (!s || !out || out->size < sizeof(*out)) return MARVIN_ERR_ARG;
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    marvin_devbuf_obs_t w[MARVIN_DEVBUF_COUNT];
    int since[MARVIN_DEVBUF_COUNT];
    marvin_session_lock(s);
    int kind = s->devbuf_kind;
    marvin_devbuf_window(&s->devbuf, w, &out->frames_in_window);
    out->window_frames = s->devbuf.window;
    memcpy(since, s->devbuf.since_start, sizeof(since));
    marvin_session_unlock(s);
    if (!kind)
        return MARVIN_OK;
    out->valid = 1;
    out->dv = kind == 2;
    devbuf_out(&out->fx2, &w[MARVIN_DEVBUF_FX2], since[MARVIN_DEVBUF_FX2]);
    devbuf_out(&out->fpga_record, &w[MARVIN_DEVBUF_REC], since[MARVIN_DEVBUF_REC]);
    devbuf_out(&out->fpga_cdc, &w[MARVIN_DEVBUF_CDC], since[MARVIN_DEVBUF_CDC]);
    devbuf_out(&out->fw3226_ir, &w[MARVIN_DEVBUF_IR], since[MARVIN_DEVBUF_IR]);
    devbuf_out(&out->total, &w[MARVIN_DEVBUF_TOTAL], -1);
    return MARVIN_OK;
}

/* The sync mode travels with the picture controls (marvin_hw_picture_t.fast_lock): the worker
 * writes it at bring-up and, when it changes, with them (analog_tick). */
marvin_status_t marvin_session_set_sync_mode(marvin_session_t *s, marvin_sync_mode_t mode)
{
    if (!s || (unsigned)mode >= MARVIN_SYNC_COUNT) return MARVIN_ERR_ARG;
    marvin_session_lock(s);
    if (s->want_picture.fast_lock != (mode == MARVIN_SYNC_TV)) {
        s->want_picture.fast_lock = mode == MARVIN_SYNC_TV;
        s->ctl_dirty_picture = 1;
    }
    marvin_session_unlock(s);
    return MARVIN_OK;
}

marvin_status_t marvin_session_deck(marvin_session_t *s, marvin_deck_cmd_t cmd)
{
    if (!s) return MARVIN_ERR_ARG;
    if ((unsigned)cmd > MARVIN_DECK_CMD_EJECT) return MARVIN_ERR_ARG;
    marvin_session_lock(s);
    marvin_status_t st = cmd_slot_wait(s, MARVIN_CMD_DECK);
    marvin_state_t vs = visible_state(s);
    /* no input running to send it with */
    if (vs == MARVIN_STATE_CLOSED || vs == MARVIN_STATE_PREPARING || vs == MARVIN_STATE_ERROR)
        st = MARVIN_ERR_STATE;
    /* While a capture runs, or the deck rewinds for one, only Stop, which ends that capture:
     * anything else would take the tape away from it (and a rewind would be taken as done
     * when another command stopped the deck). */
    if ((vs == MARVIN_STATE_CAPTURING || vs == MARVIN_STATE_REWINDING) && cmd != MARVIN_DECK_CMD_STOP)
        st = MARVIN_ERR_STATE;
    if (st != MARVIN_OK) {
        marvin_session_unlock(s);
        return st;
    }
    if (s->is_replay) {
        switch (cmd) {
        case MARVIN_DECK_CMD_PLAY: s->deck = MARVIN_DECK_PLAYING; break;
        case MARVIN_DECK_CMD_PAUSE: s->deck = MARVIN_DECK_PAUSED; break;
        case MARVIN_DECK_CMD_STOP: s->deck = MARVIN_DECK_STOPPED; break;
        case MARVIN_DECK_CMD_FF: s->deck = MARVIN_DECK_FAST_FORWARD; break;
        case MARVIN_DECK_CMD_REW: s->deck = MARVIN_DECK_REWINDING; break;
        case MARVIN_DECK_CMD_EJECT: s->deck = MARVIN_DECK_NO_TAPE; break;
        }
        if (cmd == MARVIN_DECK_CMD_STOP && capture_active(s)) {
            marvin_cmd_t c = { .kind = MARVIN_CMD_CAPTURE_STOP, .stop_deck = MARVIN_STOP_DECK_NO };
            put_cmd(s, &c);
        }
        marvin_session_push_event(s, MARVIN_EVT_DECK, (int32_t)s->deck, NULL);
        marvin_session_unlock(s);
        return MARVIN_OK;
    }
    marvin_cmd_t c = { .kind = MARVIN_CMD_DECK, .deck_cmd = cmd };
    put_cmd(s, &c);
    marvin_session_unlock(s);
    return MARVIN_OK;
}

marvin_status_t marvin_session_deck_bytes(marvin_session_t *s, const uint8_t *cmd, unsigned len, int retries,
                                          unsigned *ticket)
{
    if (!s || !cmd || len < 4 || len > 8 || cmd[1] != 0x20) return MARVIN_ERR_ARG;
    marvin_session_lock(s);
    marvin_status_t st = cmd_slot_wait(s, MARVIN_CMD_DECK);
    marvin_state_t vs = visible_state(s);
    if (vs == MARVIN_STATE_CLOSED || vs == MARVIN_STATE_PREPARING || vs == MARVIN_STATE_ERROR)
        st = MARVIN_ERR_STATE;
    /* as marvin_session_deck(): the tape belongs to a running capture (an inquiry would not move it,
     * but the capture's own commands come first) */
    if (vs == MARVIN_STATE_CAPTURING || vs == MARVIN_STATE_REWINDING)
        st = MARVIN_ERR_STATE;
    if (st != MARVIN_OK) {
        marvin_session_unlock(s);
        return st;
    }
    unsigned seq = ++s->raw_seq;
    if (ticket)
        *ticket = seq;
    if (s->is_replay) {
        /* no deck: everything is taken (an inquiry is answered IMPLEMENTED) */
        s->raw_resp[0] = cmd[0] == 0x02 ? 0x0c : 0x09;
        memcpy(s->raw_resp + 1, cmd + 1, len - 1);
        s->raw_resp_len = (int)len;
        s->raw_waiting = 0;
        s->raw_done_seq = seq;
        if (cmd[0] == 0x00) {
            s->deck = marvin_deck_state_from_avc(cmd[2], cmd[3]);
            marvin_session_push_event(s, MARVIN_EVT_DECK, (int32_t)s->deck, NULL);
        }
        marvin_session_unlock(s);
        return MARVIN_OK;
    }
    marvin_cmd_t c = { .kind = MARVIN_CMD_DECK, .deck_raw_len = len, .deck_raw_retries = retries };
    memcpy(c.deck_raw, cmd, len);
    put_cmd(s, &c);
    marvin_session_unlock(s);
    return MARVIN_OK;
}

int marvin_session_deck_bytes_result(marvin_session_t *s, unsigned ticket, uint8_t *resp, int resp_max,
                                     int *resp_len)
{
    if (!s) return -1;
    marvin_session_lock(s);
    int r;
    if (ticket != s->raw_seq) {
        r = -1;
    } else if (s->raw_done_seq != ticket) {
        r = 0;
    } else {
        int n = s->raw_resp_len;
        if (resp && n > 0) {
            if (n > resp_max)
                n = resp_max;
            memcpy(resp, s->raw_resp, (size_t)n);
        }
        if (resp_len)
            *resp_len = s->raw_resp_len;
        r = 1;
    }
    marvin_session_unlock(s);
    return r;
}

static int fat32_and_free(const char *path, uint64_t *free_bytes, int *fat32)
{
#if defined(_WIN32)
    /* The volume the path is on (a drive, a share, or a folder a volume is mounted on), from
     * the same long-path-safe wide path the sinks open. */
    *free_bytes = 0;
    *fat32 = 0;
    wchar_t *wpath = marvin_fs_wpath(path);
    if (!wpath)
        return -1;
    /* GetVolumePathNameW answers for a path that does not exist too; like statvfs, a folder not
     * made yet has no free space to judge */
    if (GetFileAttributesW(wpath) == INVALID_FILE_ATTRIBUTES) {
        free(wpath);
        return -1;
    }
    size_t cap = wcslen(wpath) + 2;
    wchar_t *root = malloc(cap * sizeof(wchar_t));
    int got_root = root && GetVolumePathNameW(wpath, root, (DWORD)cap);
    free(wpath);
    if (!got_root) {
        free(root);
        return -1;
    }
    ULARGE_INTEGER avail;
    int ok = GetDiskFreeSpaceExW(root, &avail, NULL, NULL) != 0;
    *free_bytes = ok ? avail.QuadPart : 0;
    wchar_t fsname[64] = { 0 };
    GetVolumeInformationW(root, NULL, 0, NULL, NULL, NULL, fsname, 64);
    free(root);
    *fat32 = wcsstr(fsname, L"FAT32") != NULL || wcscmp(fsname, L"FAT") == 0;
    return ok ? 0 : -1;
#else
    struct statvfs sv;
    if (statvfs(path, &sv) != 0) { *free_bytes = 0; *fat32 = 0; return -1; }
    *free_bytes = (uint64_t)sv.f_bavail * sv.f_frsize;
#if defined(__linux__)
    struct statfs sf;
    *fat32 = (statfs(path, &sf) == 0 && sf.f_type == MSDOS_SUPER_MAGIC);
#elif defined(__APPLE__)
    struct statfs sf; /* "msdos" is FAT12/16/32; exFAT is "exfat" (no 4 GiB limit) */
    *fat32 = (statfs(path, &sf) == 0 && strcmp(sf.f_fstypename, "msdos") == 0);
#else
    *fat32 = 0;
#endif
    return 0;
#endif
}

/* Nominal data rate for a kind/format, per the coordinator's brief: DV
 * 3.6 MB/s, HDV ~3.3 MB/s, analog uncompressed AVI 720x576x2 @ 25 fps +
 * audio ~ 20.9 MB/s (scales similarly for NTSC at 720x480@29.97), FFV1
 * estimated at ~40% of that. Used both by marvin_session_check_output() (a
 * one-off estimate for a hypothetical capture) and by the live
 * disk_free_bytes/est_seconds_left in marvin_session_get_status(). */
static double nominal_bytes_per_second(marvin_session_t *s, marvin_kind_t kind, marvin_format_t fmt,
                                       const marvin_capture_opts_t *o, double measured_bps, int *source)
{
    if (marvin_fmt_is_hwenc(fmt)) {
        /* the bit rate the quality setting maps to (marvin_estimate.h), until measured */
        if (measured_bps > 0) {
            if (source) *source = MARVIN_EST_SRC_MEASURED;
            return measured_bps;
        }
        if (source) *source = MARVIN_EST_SRC_DEFAULT;
        return marvin_est_hwenc_rate(marvin_fmt_is_hevc(fmt), s->width, s->height, s->is_60hz,
                                     o && marvin_fmt_clamp_deinterlace(o->deinterlace) == MARVIN_DEINTERLACE_DOUBLE_RATE,
                                     o ? marvin_fmt_clamp_quality(o->video_quality) : MARVIN_QUALITY_DEFAULT);
    }
    marvin_est_kind_t k = kind == MARVIN_KIND_HDV ? MARVIN_EST_HDV
                       : kind == MARVIN_KIND_ANALOG
                             ? (fmt == MARVIN_FMT_ANALOG_FFV1_MKV ? MARVIN_EST_ANALOG_FFV1 : MARVIN_EST_ANALOG_AVI)
                             : MARVIN_EST_DV;
    double rate = marvin_est_rate(k, s->width, s->height, s->is_60hz, learned_ffv1_bph(s), measured_bps, source);
    /* the default and the learned FFV1 rate are the "fast" level's */
    if (k == MARVIN_EST_ANALOG_FFV1 && measured_bps <= 0)
        rate *= marvin_est_ffv1_factor(MARVIN_FFV1_SMALLEST);
    return rate;
}

/* The kind whose data rate the free-space estimate uses: what is arriving, and before the first
 * frame the input's (a DV / HDV input with the camera off is not analog, its rate is a fifth). */
static marvin_kind_t estimate_kind(const marvin_session_t *s)
{
    if (s->input == MARVIN_INPUT_DV && s->stream_kind != MARVIN_KIND_HDV)
        return MARVIN_KIND_DV;
    return s->stream_kind;
}

marvin_format_t marvin_session_format_for(const marvin_session_t *s, const marvin_capture_opts_t *o)
{
    if (s->input != MARVIN_INPUT_DV)
        return o->format_analog;
    return s->stream_kind == MARVIN_KIND_HDV ? o->format_hdv : o->format_dv;
}

marvin_status_t marvin_session_check_output(marvin_session_t *s, const marvin_capture_opts_t *o,
                                       marvin_output_check_t *out)
{
    if (!s || !o || !out) return MARVIN_ERR_ARG;
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);

    if (marvin_path_is_stdout(o->path)) {
        /* standard output: no name, collision or disk to check */
        snprintf(out->first_path, sizeof(out->first_path), "-");
        return MARVIN_OK;
    }
    if (!marvin_naming_validate(o->path, out->message, sizeof(out->message)))
        return MARVIN_ERR_ARG;
    /* a typo or an unplugged drive: say so now, not after the deck has started to play */
    if (!marvin_naming_folder_exists(o->path, out->message, sizeof(out->message)))
        return MARVIN_ERR_ARG;

    marvin_kind_t kind = estimate_kind(s);
    marvin_format_t fmt = kind == MARVIN_KIND_HDV ? o->format_hdv
                       : kind == MARVIN_KIND_DV ? o->format_dv : o->format_analog;
    char ext[16];
    format_ext(o, fmt, ext, sizeof(ext));

    char base[MARVIN_PATH_MAX];
    marvin_naming_strip_extension(o->path, ext, base, sizeof(base));
    marvin_naming_opts_t nopts = { .scene_split = 0, .always_number = o->first_number != 0,
                                .scene_index = o->first_number ? o->first_number : 1 };
    marvin_naming_build(base, &nopts, ext, out->first_path, sizeof(out->first_path));

    char first_match[MARVIN_PATH_MAX];
    /* numbered naming: the caller already picked an unused number */
    int coll = o->first_number ? 0 : marvin_naming_collides(base, ext, first_match, sizeof(first_match));
    int coll_unknown = coll < 0;
    if (coll <= 0 && !o->first_number && s->input == MARVIN_INPUT_DV) {
        /* a tape can change between DV and HDV: the capture then goes on in the other kind's
         * format and extension, under the same base name (format_cut_begin()) */
        marvin_format_t other = kind == MARVIN_KIND_HDV ? o->format_dv : o->format_hdv;
        char other_ext[16];
        format_ext(o, other, other_ext, sizeof(other_ext));
        if (strcmp(other_ext, ext) != 0) {
            coll = marvin_naming_collides(base, other_ext, first_match, sizeof(first_match));
            coll_unknown |= coll < 0;
        }
    }
    out->collision = coll > 0;

    /* directory to check free space in: dirname(first_path) */
    char dir[MARVIN_PATH_MAX];
    strncpy(dir, out->first_path, sizeof(dir) - 1);
    dir[sizeof(dir) - 1] = 0;
    char *slash = strrchr(dir, '/');
    char *slash2 = strrchr(dir, '\\');
    if (slash2 && (!slash || slash2 > slash)) slash = slash2;
    if (slash) *slash = 0; else strcpy(dir, ".");

    uint64_t free_bytes = 0;
    int free_known = fat32_and_free(dir, &free_bytes, &out->fat32) == 0;
    uint64_t file_limit = test_seam("MARVIN_TEST_FAT32_LIMIT");
    if (file_limit)
        out->fat32 = 1;
    else if (out->fat32)
        file_limit = MARVIN_FAT32_FILE_MAX;
    out->free_bytes = free_bytes;
    out->low_space = free_known && marvin_output_space_low(free_bytes);

    double bytes_per_s = nominal_bytes_per_second(s, kind, fmt, o, 0, NULL);
    out->minutes_left = bytes_per_s > 0 ? (uint64_t)(free_bytes / bytes_per_s / 60.0) : 0;

    out->message[0] = 0;
    marvin_format_t want = marvin_session_format_for(s, o);
    if (!marvin_session_format_available(want)) {
        marvin_fmt_unavailable_text(want, out->message, sizeof(out->message));
        return MARVIN_ERR_CODEC;
    }
    if (out->collision)
        snprintf(out->message, sizeof(out->message), "%.200s already exists", first_match);
    else if (coll_unknown)   /* the GUIs ask "Capture anyway?" for any message */
        snprintf(out->message, sizeof(out->message),
                 "Could not check whether files with this name already exist in the folder. "
                 "An earlier capture may be overwritten");
    else if (out->fat32)   /* DV / HDV go on in a new file at the limit, analog stops there */
        marvin_stop_file_limit_note(file_limit, kind == MARVIN_KIND_ANALOG,
                                    bytes_per_s > 0 ? file_cap_for(file_limit, want) / bytes_per_s / 60.0 : 0,
                                    out->message, sizeof(out->message));
    return MARVIN_OK;
}

marvin_status_t marvin_session_set_output_hint(marvin_session_t *s, const marvin_capture_opts_t *o)
{
    if (!s || !o) return MARVIN_ERR_ARG;
    marvin_session_lock(s);
    s->output_hint = *o;
    s->have_output_hint = 1;
    marvin_session_unlock(s);
    return MARVIN_OK;
}

/* A capture can be started: READY with no capture running, waiting to start or rewinding for
 * one. Caller holds the lock. */
static int capture_can_start(const marvin_session_t *s)
{
    return visible_state(s) == MARVIN_STATE_READY && !capture_active(s);
}

marvin_status_t marvin_session_reset_counters(marvin_session_t *s)
{
    if (!s) return MARVIN_ERR_ARG;
    marvin_session_lock(s);
    int ok = !capture_active(s) && marvin_ui_counters_reset_allowed(visible_state(s), s->signal);
    if (ok) {
        reset_frame_counters(s);
        s->counters_reset = 1;
    }
    marvin_session_unlock(s);
    return ok ? MARVIN_OK : MARVIN_ERR_STATE;
}

/* The status fields about it. Caller holds the lock. */
static void cam_status(const marvin_session_t *s, marvin_status_snapshot_t *out)
{
    if (s->input != MARVIN_INPUT_DV || !s->dev.camera_node)
        return;
    for (int i = 0; i < MARVIN_DM_SLOW; i++) {
        const double v = slow_measured(s, i);
        out->deck_slow_speeds[i] = v == 0 && s->cam_seen && retry_wanted(s) ? s->retry_learned.deck.other.slow_speed[i] : v;
    }
    if (!s->cam_seen || !retry_wanted(s))
        return;
    marvin_retry_learned_t live;
    const marvin_retry_learned_t *l = &s->retry_learned;
    if (s->retry) {
        marvin_retry_get_learned(s->retry, &live);
        l = &live;
    }
    marvin_camstore_text(&l->deck, out->deck_learned, sizeof(out->deck_learned));
    if (!out->deck_learned[0])
        return;
    if (!s->retry && s->cam_source == MARVIN_CAMSTORE_MODEL) {
        const size_t at = strlen(out->deck_learned);
        snprintf(out->deck_learned + at, sizeof(out->deck_learned) - at, "\n(from another one of this model)");
    }
    out->deck_learned_reset = visible_state(s) == MARVIN_STATE_READY && !capture_active(s) && !s->capture_want_start && !s->retry;
}

marvin_status_t marvin_session_reset_deck_learned(marvin_session_t *s)
{
    if (!s) return MARVIN_ERR_ARG;
    cam_file_t *c = calloc(1, sizeof(*c));
    if (!c) return MARVIN_ERR_NOMEM;
    marvin_session_lock(s);
    marvin_status_snapshot_t st;
    memset(&st, 0, sizeof(st));
    cam_status(s, &st);
    const int ok = st.deck_learned_reset;
    char section[MARVIN_SETTINGS_SECTION_MAX];
    if (ok) {
        s->rew_learned = 0;
        memset(&s->retry_learned, 0, sizeof(s->retry_learned));
        s->cam_source = MARVIN_CAMSTORE_OWN;
        memset(&s->slow_try, 0, sizeof(s->slow_try));
        memset(&s->slow_start, 0, sizeof(s->slow_start));
        memset(s->slow_fixed_speed, 0, sizeof(s->slow_fixed_speed));
        c->id = s->cam_id;
        c->save = -1;
    }
    marvin_session_unlock(s);
    const int saved = ok && marvin_camid_section(&c->id, section, sizeof(section));
    if (saved)
        cam_file_fn(c);
    const int failed = c->failed;
    free(c);
    return !ok ? MARVIN_ERR_STATE : failed ? MARVIN_ERR_IO : MARVIN_OK;
}

marvin_status_t marvin_session_capture_start(marvin_session_t *s, const marvin_capture_opts_t *o, int overwrite)
{
    if (!s || !o) return MARVIN_ERR_ARG;
    marvin_session_lock(s);
    int ok = cmd_slot_wait(s, MARVIN_CMD_CAPTURE_START) == MARVIN_OK && capture_can_start(s);
    marvin_session_unlock(s);
    if (!ok)
        return MARVIN_ERR_STATE;

    marvin_output_check_t chk;
    marvin_status_t cs = marvin_session_check_output(s, o, &chk);
    if (cs == MARVIN_ERR_ARG)
        return cs; /* unusable file name */
    if (!marvin_path_is_stdout(o->path) && !marvin_session_format_available(marvin_session_format_for(s, o)))
        return MARVIN_ERR_CODEC; /* no encoder for it here (chk.message says so) */
    if (marvin_path_is_stdout(o->path) && marvin_stdout_check(NULL, 0) != 0)
        return MARVIN_ERR_ARG; /* a terminal, or no standard output */
    if (!overwrite && cs == MARVIN_OK && chk.collision)
        return MARVIN_ERR_EXISTS;
    marvin_cmd_t c = { .kind = MARVIN_CMD_CAPTURE_START, .capture = *o, .overwrite = overwrite };
    marvin_capture_opts_normalize(&c.capture);
    /* A retry winds the deck: a replay has none to wind (retry_start() also needs a camera). */
    if (s->is_replay && !test_seam("MARVIN_TEST_RETRY_REPLAY"))
        c.capture.retry = 0;
    /* checked again: another caller may have started one while the output was checked */
    marvin_session_lock(s);
    if (cmd_slot_wait(s, MARVIN_CMD_CAPTURE_START) != MARVIN_OK || !capture_can_start(s)) {
        marvin_session_unlock(s);
        return MARVIN_ERR_STATE;
    }
    put_cmd(s, &c);
    marvin_session_unlock(s);
    return MARVIN_OK;
}

marvin_status_t marvin_session_capture_stop(marvin_session_t *s, marvin_stop_deck_t stop_deck)
{
    if (!s) return MARVIN_ERR_ARG;
    marvin_session_lock(s);
    marvin_status_t st = cmd_slot_wait(s, MARVIN_CMD_CAPTURE_STOP);
    if (st == MARVIN_OK) {
        marvin_cmd_t c = { .kind = MARVIN_CMD_CAPTURE_STOP, .stop_deck = stop_deck };
        put_cmd(s, &c);
    }
    marvin_session_unlock(s);
    return st;
}

/* The whole snapshot, into a zeroed *out. Caller holds the lock. */
/* The rolling window of the last 5 minutes of frames (counted in frames, so a pause or a rewind
 * does not shorten it): the newest buckets back until they hold that many. valid 0 when the file
 * counts its frames with error itself (HDV MOV / MKV, DV to H.264 / HEVC): those are not in the
 * buckets. */
static void frame_window(const marvin_session_t *s, marvin_status_snapshot_t *out, int valid)
{
    uint32_t want = s->is_60hz ? 8991u : 7500u;   /* 300 s at 29.97 / 25 frames per second */
    uint64_t f = 0, e = 0, ev = 0, ea = 0;
    unsigned h = s->errwin_head;
    for (unsigned i = 0; i < MARVIN_ERRWIN_BUCKETS && f < want; i++) {
        unsigned b = (h + MARVIN_ERRWIN_BUCKETS - i) % MARVIN_ERRWIN_BUCKETS;
        f += s->errwin_f[b];
        e += s->errwin_e[b];
        ev += s->errwin_ev[b];
        ea += s->errwin_ea[b];
    }
    out->window_size = want;
    out->window_frames = f;
    out->window_frames_error = e;
    out->window_frames_error_video = ev;
    out->window_frames_error_audio = ea;
    out->window_valid = valid;
}

/* the USB bandwidth of the status: an average over the last 5 minutes, once 2 s are known */
#define USB_RATE_WINDOW_S 300.0
#define USB_RATE_MIN_SPAN_S 2.0

static void status_fill_locked(marvin_session_t *s, marvin_status_snapshot_t *out)
{
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    out->state = visible_state(s);
    out->last_error = s->last_error;
    marvin_utf8_copy(out->error_text, sizeof(out->error_text), s->error_text);
    out->input = s->input;
    out->stream_kind = s->stream_kind;
    out->stream_kind_known = s->stream_kind_known;
    out->frames_unlocked = s->frames_unlocked;
    out->clip_frames_unlocked = s->clip_frames_unlocked;
    out->video_unlocked = s->input != MARVIN_INPUT_DV && s->video_unlocked;
    out->frames_unlocked_repeated = s->frames_unlocked_rep;
    out->frames_lost_transfer = s->frames_lost_transfer;
    out->audio_fill_samples = s->audio_fill_total;
    out->audio_long_gaps = s->audio_jumps_total;
    out->source_speed = s->input != MARVIN_INPUT_DV && s->analog_stats_valid ? s->analog_stats.speed : 0;
    out->counters_frozen = s->counters_frozen;
    out->counters_reset = s->counters_reset;
    cam_status(s, out);
    slow_status(s, out);
    out->counters_age_s = s->counters_t0 > 0 ? marvin_session_now() - s->counters_t0 : 0;
    out->capture_end_time = s->capture_end_time;
    out->device_buffer_peak = out->device_buffer_avg = -1;
    if (s->devbuf_kind) {
        marvin_devbuf_obs_t w[MARVIN_DEVBUF_COUNT];
        marvin_devbuf_window(&s->devbuf, w, NULL);
        out->device_buffer_peak = w[MARVIN_DEVBUF_TOTAL].est;
        out->device_buffer_avg = marvin_devbuf_avg(&w[MARVIN_DEVBUF_TOTAL]);
    }
    out->usb_bytes_per_s = marvin_rate_bytes_per_s_over(&s->usb_rate, USB_RATE_WINDOW_S, USB_RATE_MIN_SPAN_S);
    marvin_utf8_copy(out->device_name, sizeof(out->device_name),
                     s->dev.model && s->dev.model->name ? s->dev.model->name : "");
    out->signal = s->signal;
    out->is_60hz = s->is_60hz;
    out->width = s->width; out->height = s->height;
    out->dar_num = s->dar_num ? s->dar_num : 4;
    out->dar_den = s->dar_den ? s->dar_den : 3;
    out->detected_std = s->detected_std;
    out->deck = s->deck;
    out->deck_busy = s->deck_busy;
    marvin_str_copy(out->timecode, sizeof(out->timecode), s->timecode);
    marvin_str_copy(out->rec_datetime, sizeof(out->rec_datetime), s->rec_datetime);
    out->tape_percent = s->tape_percent;
    out->scene = (int)s->scene_index;
    marvin_str_copy(out->current_file, sizeof(out->current_file), s->current_file);
    out->elapsed_s = s->elapsed_s;
    out->frames = s->frames; out->frames_dropped = s->frames_dropped;
    out->frames_damaged = s->frames_damaged; out->lost_blocks = s->lost_blocks;
    out->ts_errors = s->ts_errors;
    out->bytes_written = s->bytes_written;
    out->writer_backlog = s->writer_backlog; out->writer_backlog_max = s->writer_backlog_max;
    out->idle_s = s->idle_s;
    out->write_dropped = s->write_dropped;
    out->clip_bytes_written = s->bytes_written;
    out->total_bytes_written = s->bytes_closed + (s->sink ? s->bytes_written : 0);
    out->frames_error = s->frames_error;
    out->clip_frames = s->clip_frames;
    out->clip_frames_error = s->clip_frames_error;
    out->frames_error_video = s->frames_error_v;
    out->frames_error_audio = s->frames_error_a;
    out->clip_frames_error_video = s->clip_frames_error_v;
    out->clip_frames_error_audio = s->clip_frames_error_a;
    memcpy(out->head_blocks, s->head_blocks, sizeof(out->head_blocks));
    memcpy(out->head_bad, s->head_bad, sizeof(out->head_bad));
    memcpy(out->clip_head_blocks, s->clip_head_blocks, sizeof(out->clip_head_blocks));
    memcpy(out->clip_head_bad, s->clip_head_bad, sizeof(out->clip_head_bad));
    out->clip_frames_dropped = s->clip_frames_dropped + s->clip_write_dropped;
    {
        /* HDV MOV / MKV count their frames with error themselves, and DV to H.264 / HEVC the
         * frames that did not decode (as repeats): the closed files', the open one's */
        marvin_sink_status_t fst;
        memset(&fst, 0, sizeof(fst));
        if (s->sink && s->sink->get_status &&
            ((s->file_kind == MARVIN_KIND_HDV &&
              marvin_fmt_hdv_repairs(s->active_format)) ||
             (s->file_kind == MARVIN_KIND_DV &&
              (s->active_format == MARVIN_FMT_DV_H264_MKV || s->active_format == MARVIN_FMT_DV_HEVC_MKV))))
            s->sink->get_status(s->sink, &fst);
        int file_counts = (s->sink && s->sink->get_status &&
                           ((s->file_kind == MARVIN_KIND_HDV &&
                             marvin_fmt_hdv_repairs(s->active_format)) ||
                            (s->file_kind == MARVIN_KIND_DV &&
                             (s->active_format == MARVIN_FMT_DV_H264_MKV || s->active_format == MARVIN_FMT_DV_HEVC_MKV)))) ||
                          s->sinkf_error || s->sinkf_repeated;
        frame_window(s, out, !file_counts);
        out->frames_error += s->sinkf_error + fst.frames_error;
        out->frames_dropped += s->sinkf_repeated + fst.frames_repeated;
        out->clip_frames_error += fst.frames_error;
        out->frames_error_video += s->sinkf_error_v + fst.frames_error_video;
        out->frames_error_audio += s->sinkf_error_a + fst.frames_error_audio;
        out->clip_frames_error_video += fst.frames_error_video;
        out->clip_frames_error_audio += fst.frames_error_audio;
        out->clip_frames_dropped += fst.frames_repeated;
        out->frames_repeated_lost = s->sinkf_repeated + fst.frames_repeated;
    }
    out->err_video_blocks = s->err_video_blocks;
    out->err_audio_blocks = s->err_audio_blocks;
    out->err_missing_blocks = s->err_missing_blocks;
    /* the open file counts once it has something in it (a file is created by its first unit) */
    out->capture_files = (uint32_t)(s->files_closed + (s->sink && s->bytes_written > 0 ? 1 : 0));
    if (capture_active(s) || s->state == MARVIN_STATE_STOPPING) {
        out->capture_with_deck = s->capture_opts.start_deck != 0;
        if (s->capture_opts.idle_stop_minutes > 0)
            out->capture_idle_stop_s = idle_limit_s(s);
        if (s->capture_opts.max_duration_minutes > 0)
            out->capture_duration_s = s->capture_opts.max_duration_minutes * 60.0;
    }
    {
        /* the running capture's retry, or the last one's */
        marvin_retry_stats_t rs = s->retry_stats;
        if (s->retry)
            marvin_retry_get_stats(s->retry, &rs);
        out->retry_on = s->retry != NULL;
        out->retry_phase = s->retry ? (int)rs.phase : MARVIN_RETRY_PHASE_IDLE;
        out->retry_attempt = s->retry ? rs.attempt : 0;
        out->retry_attempts = s->retry ? rs.attempts : 0;
        out->retry_held_s = s->retry ? rs.held_s : 0;
        out->retry_section_s = s->retry ? rs.section_s : 0;
        out->retry_bad = s->retry ? rs.bad_slots : 0;
        out->retry_sections = rs.sections;
        out->retry_fixed = rs.sections_fixed;
        out->retry_partly = rs.sections_partly;
        out->retry_failed = rs.sections_failed;
        out->retry_mended = rs.frames_mended;
        if (s->input == MARVIN_INPUT_DV) {
            /* lost on the way, and what a re-read brought after all */
            const uint64_t mended = s->drops.mended + rs.lost_mended, n = s->drops.n[MARVIN_DROP_TRANSIT] + s->hdv_lost;
            out->frames_lost_mended = mended < n ? mended : n;
            out->frames_lost_transfer = n - out->frames_lost_mended;
            out->frames_lost_retry = n && rs.sections > 0;
        }
        out->retry_rewinds = rs.rewinds;
        out->retry_wind_speed = rs.rew_rate > 0 ? rs.rew_rate : s->retry_learned.rew_rate;
        out->retry_whole_tape = s->retry ? rs.whole : 0;
        out->retry_spool_bytes = s->retry ? rs.spool_bytes : 0;
        out->retry_missing = rs.missing;
        out->retry_unread = rs.unread;
        out->retry_paused = rs.waiting ? 2 : rs.paused;
        out->retry_searches = rs.searches;
        out->retry_search_op = rs.search_op;
        out->retry_search_speed = rs.search_rate;
        out->deck_can_eject = s->is_replay ? 1   /* the replay's deck takes every command */
                            : s->dev.camera_node && s->eject_asked &&
                              s->eject_node == s->dev.camera_node ? s->deck_can_eject : -1;
        out->deck_slow_play = s->is_replay ? 1
                             : s->dev.camera_node && s->eject_asked &&
                               s->eject_node == s->dev.camera_node ? s->deck_slow_play : -1;
        out->deck_speed_missing = !s->is_replay && s->dev.camera_node && s->eject_asked &&
                                  s->eject_node == s->dev.camera_node ? s->deck_speed_missing : 0;
        /* the ROM's vendor name, else the brand of its company id (a ROM without text leaves) */
        const char *vendor = s->dev.camera_vendor[0] ? s->dev.camera_vendor
                                                     : marvin_ui_camera_vendor_name(s->dev.camera_vendor_id);
        if (!vendor)
            vendor = "";
        if (s->input == MARVIN_INPUT_DV && s->dev.camera_node && (vendor[0] || s->dev.camera_model[0])) {
            char cam[sizeof(s->dev.camera_vendor) + 1 + sizeof(s->dev.camera_model)];
            snprintf(cam, sizeof(cam), "%s%s%s", vendor, vendor[0] && s->dev.camera_model[0] ? " " : "",
                     s->dev.camera_model);
            marvin_str_copy(out->camera_name, sizeof(out->camera_name), cam);  /* cut if too long */
        }
    }
    out->idle_stop_remaining_s = -1;
    out->duration_remaining_s = -1;
    if (waiting_first_frame(s) && s->capture_opts.idle_stop_minutes > 0) {
        double rem = idle_limit_s(s) - (marvin_session_now() - idle_since(s));
        out->idle_stop_remaining_s = rem > 0 ? rem : 0;
    }
    if (s->state == MARVIN_STATE_CAPTURING) {
        double now = marvin_session_now();
        if (s->capture_opts.idle_stop_minutes > 0) {
            double rem = idle_limit_s(s) - (now - s->last_data_s);
            out->idle_stop_remaining_s = rem > 0 ? rem : 0;
        }
        if (s->capture_opts.max_duration_minutes > 0 && s->capture_start_s > 0) {
            double rem = s->capture_opts.max_duration_minutes * 60.0 -
                         (now - s->capture_start_s);
            out->duration_remaining_s = rem > 0 ? rem : 0;
        }
    }
    out->camera_present = s->camera_present;
    out->deck_left_play = s->tapeend.ended;
    if (s->analog_hb.valid) {
        out->analog_buffer_percent = s->analog_hb.cap ? (int)((uint64_t)s->analog_hb.used * 100u / s->analog_hb.cap) : 0;
        out->analog_buffer_lag_ms = s->analog_hb.lag_ms;
        out->analog_behind = s->analog_hb.state;
    }
    out->stop_reason = s->stop_reason;
    out->stop_no_video = s->stop_no_video;
    out->stop_captured_s = s->stop_captured_s;
    if (s->counters_frozen)     /* a capture has ended and nothing new was started */
        marvin_str_copy(out->saved_file, sizeof(out->saved_file), s->saved_file);
    if (s->capture_opts.title[0])
        marvin_utf8_copy(out->capture_title, sizeof(out->capture_title), s->capture_opts.title);
    else if (!marvin_path_is_stdout(s->capture_opts.path))
        marvin_utf8_copy(out->capture_title, sizeof(out->capture_title), file_name_of(s->naming_base));
    marvin_utf8_copy(out->stop_text, sizeof(out->stop_text), s->stop_text_short);
    if (s->stream_kind == MARVIN_KIND_HDV) {
        out->video_fps_num = s->hdv_fps_num;
        out->video_fps_den = s->hdv_fps_den;
        out->video_interlaced = hdv_interlaced(s);
    } else if (s->height > 0) {
        out->video_fps_num = s->is_60hz ? 30000 : 25;
        out->video_fps_den = s->is_60hz ? 1001 : 1;
        out->video_interlaced = 1;
    }
    if (s->signal && s->stream_kind == MARVIN_KIND_DV && s->input == MARVIN_INPUT_DV)
        out->dv_tape_speed = s->tapespeed.kind;
    if (s->signal)
        marvin_vidfmt_label(s->height, out->video_fps_num, out->video_fps_den,
                            out->video_interlaced, out->video_label, sizeof(out->video_label));
    out->progress_percent = -1;
    /* A capture's own PLAY and no frame yet. The deck may still be shown stopped: the next
     * status poll has not answered, or the deck is still starting. */
    const int no_frame_yet = waiting_first_frame(s) ||
                             (s->state == MARVIN_STATE_CAPTURING && s->frames == 0);
    const int play_starting = no_frame_yet && s->start_play_sent && s->deck == MARVIN_DECK_STOPPED &&
                              marvin_session_now() - s->start_play_s < PLAY_SHOWN_STOPPED_S;
    if (s->state == MARVIN_STATE_PREPARING) {
        snprintf(out->detail, sizeof(out->detail), "%s", s->step_text[0] ? s->step_text : "Preparing the device");
        double expect = g_prepare_expected_s[s->input == MARVIN_INPUT_DV ? 0 : 1];
        double frac = s->prepare_start_s > 0 ? (marvin_session_now() - s->prepare_start_s) / expect : 0;
        out->progress_percent = frac < 0 ? 0 : frac > 0.99 ? 99 : (int)(frac * 100);
    } else if (s->reconnecting) {
        snprintf(out->detail, sizeof(out->detail), "%s", s->step_text);
    } else if (s->state == MARVIN_STATE_READY && !s->signal && out->stop_text[0] &&
               marvin_ui_stop_unasked(s->stop_reason, s->stop_no_video)) {
        /* after a capture that stopped on its own the preview says why (and, when it got no video,
         * what to do next), like the status bar (marvin_format_status_short()), until the next one */
        marvin_ui_stop_status_text(out->stop_text, s->stop_reason, s->stop_no_video, s->input, s->signal,
                                   s->camera_present, s->deck, out->detail, sizeof(out->detail));
    } else if (!s->signal && s->input == MARVIN_INPUT_DV && s->camera_present != 0 &&
               (s->state == MARVIN_STATE_CAPTURING || waiting_first_frame(s)) &&
               (s->deck == MARVIN_DECK_PLAYING || play_starting)) {
        /* playing, nothing arrives: the gap after the rewind-first, else a blank part or the
         * end of the recording. Before the READY text below: right after the rewind the capture
         * is usually still READY, waiting for its first frame; the frame count is then still the
         * last capture's */
        snprintf(out->detail, sizeof(out->detail), "%s",
                 marvin_ui_dv_playing_no_signal_text(
                     s->capture_opts.start_deck && s->capture_opts.rewind_first && s->rewind_done,
                     !no_frame_yet && s->frames > 0, s->capture_opts.idle_stop_minutes > 0));
    } else if (!s->signal && s->input == MARVIN_INPUT_DV &&
               (s->state == MARVIN_STATE_READY || s->state == MARVIN_STATE_REWINDING ||
                (s->state == MARVIN_STATE_CAPTURING &&
                 (s->deck == MARVIN_DECK_REWINDING || s->deck == MARVIN_DECK_FAST_FORWARD)))) {
        /* the tape winding (rewind first, retry, the deck buttons) says so instead of
         * the generic "no signal" */
        snprintf(out->detail, sizeof(out->detail), "%s",
                 marvin_ui_dv_no_signal_text(s->state, s->camera_present, s->deck));
    } else if (s->state == MARVIN_STATE_READY && !s->signal && s->input != MARVIN_INPUT_DV) {
        snprintf(out->detail, sizeof(out->detail),
                 "No video signal on the %s input. Check the cable and that the source is running.",
                 s->input == MARVIN_INPUT_SVIDEO ? "S-Video" : "composite");
    }
    if (s->audio_meter_t > 0 && meter_clock() - s->audio_meter_t < 0.5) {
        if (s->audio_peak_acc_n) {
            /* loudest sample since the previous read, not just the latest
             * frame's: a fast poller never misses a transient */
            for (int ch = 0; ch < 2; ch++) {
                float pk = s->audio_peak_acc[ch];
                out->audio_peak_db[ch] = pk > 0 ? (float)(20.0 * log10(pk)) : -144.0f;
            }
            s->audio_peak_acc_n = 0;
        } else {
            memcpy(out->audio_peak_db, s->audio_peak_db, sizeof(out->audio_peak_db));
        }
        memcpy(out->audio_rms_db, s->audio_rms_db, sizeof(out->audio_rms_db));
    } else {
        /* no audio yet, or none for half a second (signal lost, stopped):
         * silence, never a stale or zero-initialised (0 dBFS) level */
        for (int ch = 0; ch < 2; ch++)
            out->audio_peak_db[ch] = out->audio_rms_db[ch] = -144.0f;
    }

    /* disk_free_bytes / est_seconds_left / disk_low: from the live capture
     * path while CAPTURING, else from marvin_set_output_hint()'s path/format
     * while READY, else left zeroed. */
    const char *hint_path = NULL;
    marvin_kind_t hint_kind = estimate_kind(s);
    marvin_format_t hint_fmt = MARVIN_FMT_DV_RAW;
    out->est_seconds_left = -1;   /* unknown until there is a volume and a rate */
    if (s->state == MARVIN_STATE_CAPTURING && marvin_path_is_stdout(s->capture_opts.path)) {
        /* a pipe: no disk to report on */
    } else if (s->state == MARVIN_STATE_CAPTURING && s->current_file[0]) {
        hint_path = s->current_file;
        hint_fmt = s->active_format;
    } else if (s->have_output_hint && s->output_hint.path[0] && !marvin_path_is_stdout(s->output_hint.path)) {
        hint_path = s->output_hint.path;
        hint_fmt = hint_kind == MARVIN_KIND_HDV ? s->output_hint.format_hdv
                  : hint_kind == MARVIN_KIND_ANALOG ? s->output_hint.format_analog
                  : s->output_hint.format_dv;
    }
    if (hint_path) {
        char dir[MARVIN_PATH_MAX];
        dir_of(hint_path, dir, sizeof(dir));
        uint64_t free_bytes = 0;
        int free_known;
        /* Status is polled 40 times a second by the GUIs and statvfs/statfs are real syscalls (visible in
         * the macOS GUI's profile): ask again after a second, or when the directory changed. The lookup
         * runs off the session lock; marvin_session_get_status() waits for a first answer outside it. */
        int fat32_unused = 0;
        free_known = 0;
        if (!s->free_status ||
            !marvin_freeprobe_get(s->free_status, dir, 1.0, &free_bytes, &free_known, &fat32_unused)) {
            free_bytes = 0;
            free_known = 0;
            s->free_status_first = 1;
        }
        out->disk_free_bytes = free_bytes;
        int src = 0;
        double measured = s->state == MARVIN_STATE_CAPTURING ? marvin_rate_bytes_per_s(&s->rate_win, MARVIN_RATE_MIN_SPAN_S) : -1;
        const marvin_capture_opts_t *rate_opts = s->state == MARVIN_STATE_CAPTURING ? &s->capture_opts
                                              : s->have_output_hint ? &s->output_hint : NULL;
        double rate = nominal_bytes_per_second(s, hint_kind, hint_fmt, rate_opts, measured, &src);
        out->est_bytes_per_hour = rate * 3600.0;
        out->est_rate_source = src;
        /* a volume that cannot be asked (a folder not made yet, a network drive gone) has no
         * free space to judge: no estimate and no low-space warning */
        if (free_known) {
            double left = marvin_est_seconds_left(free_bytes, rate);
            out->disk_low = (left >= 0 && left < 3600.0) || free_bytes < (50ull << 30);
            /* held steady, so the text does not flip between two hours / minutes */
            out->est_seconds_left = marvin_est_steady_left(s->est_left_shown, left);
        }
    }
    s->est_left_shown = out->est_seconds_left;
}

/* Hands a snapshot to a caller that built against an older, shorter struct: only the fields it
 * knows are copied, the rest of its memory is not touched. A size of 0 is a caller that never
 * set one. */
static marvin_status_t status_copy_out(marvin_status_snapshot_t *out, const marvin_status_snapshot_t *full)
{
    uint32_t n = out->size;
    if (n == 0 || n > sizeof(*full))
        n = sizeof(*full);
    if (n < sizeof(uint32_t))
        return MARVIN_ERR_ABI;
    memcpy(out, full, n);
    out->size = n;
    return MARVIN_OK;
}

marvin_status_t marvin_session_get_status(marvin_session_t *s, marvin_status_snapshot_t *out)
{
    if (!s || !out) return MARVIN_ERR_ARG;
    marvin_status_snapshot_t full;
    marvin_session_lock(s);
    s->free_status_first = 0;
    status_fill_locked(s, &full);
    int first = s->free_status_first;
    marvin_session_unlock(s);
    if (first && s->free_status && marvin_freeprobe_wait_idle(s->free_status, 300)) {
        /* the first free-space answer of this folder arrived: fill again with it */
        marvin_session_lock(s);
        status_fill_locked(s, &full);
        marvin_session_unlock(s);
    }
    return status_copy_out(out, &full);
}

marvin_status_t marvin_session_get_capture_end_status(marvin_session_t *s, marvin_status_snapshot_t *out)
{
    if (!s || !out) return MARVIN_ERR_ARG;
    marvin_session_lock(s);
    int have = s->have_end_status;
    marvin_status_snapshot_t full;
    if (have)
        full = s->end_status;
    marvin_session_unlock(s);
    return have ? status_copy_out(out, &full) : MARVIN_ERR_STATE;
}

marvin_status_t marvin_session_set_raw_samples(marvin_session_t *s, const char *base)
{
    if (!s)
        return MARVIN_ERR_ARG;
    if (base && strlen(base) + 16 >= sizeof(s->raw_samples_base))
        return MARVIN_ERR_ARG;
    marvin_session_lock(s);
    int busy = s->raw_samples != NULL;
    if (!busy)
        snprintf(s->raw_samples_base, sizeof(s->raw_samples_base), "%s", base ? base : "");
    marvin_session_unlock(s);
    return busy ? MARVIN_ERR_STATE : MARVIN_OK;
}

/* After the analog source is closed: the summary in the log. */
static void raw_samples_close(marvin_session_t *s)
{
    if (!s->raw_samples)
        return;
    const marvin_rawsamples_stats_t *st = marvin_rawsamples_stats(s->raw_samples);
    int started = st->started, svideo = st->svideo, ntsc = st->ntsc;
    unsigned runs = st->runs;
    unsigned long long n = (unsigned long long)st->samples;
    int rc = marvin_rawsamples_close(s->raw_samples);
    s->raw_samples = NULL;
    if (!started) {
        marvin_logf(MARVIN_LOG_WARN, "session: raw samples: nothing written to %s\n", s->raw_samples_base);
        return;
    }
    char y[MARVIN_PATH_MAX + 32], c[MARVIN_PATH_MAX + 32];
    marvin_rawsamples_paths(s->raw_samples_base, svideo, ntsc, y, c, sizeof(y));
    marvin_logf(rc == 0 ? MARVIN_LOG_INFO : MARVIN_LOG_WARN, "session: raw samples: %s%s%s, %llu samples (%.1f s), %u run(s)%s\n",
                y, svideo ? " + " : "", c, n, (double)n / 13.5e6, runs,
                rc == 0 ? "" : ": A WRITE FAILED, the files are incomplete");
}

void marvin_session_set_aspect(marvin_session_t *s, marvin_aspect_t aspect)
{
    if (!s) return;
    marvin_session_lock(s);
    s->aspect_override = aspect;
    marvin_session_unlock(s);
    marvin_previewer_set_aspect_override(s->preview, aspect);
}

void marvin_session_set_slow_play(marvin_session_t *s, int on)
{
    if (!s) return;
    marvin_session_lock(s);
    s->slow_play_button = on != 0;
    marvin_session_unlock(s);
}

void marvin_session_monitor_enable(marvin_session_t *s, int enabled)
{
    if (!s) return;
    marvin_session_lock(s);
    if (enabled && !s->mon_enabled) {
        pthread_mutex_lock(&s->mon_mtx);
        marvin_monbuf_reset(&s->mon);
        pthread_mutex_unlock(&s->mon_mtx);
    }
    s->mon_enabled = enabled != 0;
    marvin_session_unlock(s);
    /* the picture waits for the sound's reserve while there is sound */
    marvin_previewer_set_sound_lag(s->preview, enabled ? MARVIN_MONBUF_LAG : 0);
}

/* The preview shows each picture marvin_previewer_delay() later than it arrived (its jitter buffer): the
 * sound is held back by the same, on top of the reserve marvin_monbuf keeps. */
static unsigned monitor_hold(marvin_session_t *s)
{
    return (unsigned)(MARVIN_MONBUF_RATE * marvin_previewer_delay(s->preview));
}

int marvin_session_monitor_read(marvin_session_t *s, int16_t *out, int max_frames)
{
    if (!s || !out || max_frames <= 0) return 0;
    unsigned hold = monitor_hold(s);
    pthread_mutex_lock(&s->mon_mtx);
    int n = marvin_monbuf_read(&s->mon, out, max_frames, hold);
    pthread_mutex_unlock(&s->mon_mtx);
    return n;
}

int marvin_session_monitor_available(marvin_session_t *s)
{
    if (!s) return 0;
    unsigned hold = monitor_hold(s);
    pthread_mutex_lock(&s->mon_mtx);
    int n = marvin_monbuf_available(&s->mon, hold);
    pthread_mutex_unlock(&s->mon_mtx);
    return n;
}
