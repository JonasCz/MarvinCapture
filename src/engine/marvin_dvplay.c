/* Pinnacle Studio 500-USB open driver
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
/* DV playout for the app (marvin_dvplay.h). */

#include "marvin_dvplay.h"
#include "marvin_devsel.h"
#include "marvin_session.h"
#include "marvin_script.h"  /* marvin_dur_parse */

#include "../core/marvin_fs.h"
#include "../core/marvin_log.h"
#include "../core/marvin_hw_bringup.h"
#include "../core/marvin_hw_lock.h"
#include "../core/marvin_hw_mode.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct marvin_dvplay {
    marvin_dvplay_opts_t o;
    marvin_dvout_opts_t run;
    char device_id[MARVIN_PATH_MAX];
    pthread_t th;
    volatile int stop;
    pthread_mutex_t mu;
    marvin_dvplay_status_t st;
    /* thread state */
    marvin_hw_lock_t *lock;
    marvin_hw_device_t dev;
    int dev_open;
    marvin_hw_bringup_t bu;
    marvin_status_t load_err;    /* the image load's failure (load_image) */
    int unplugged;               /* the run's progress said the unit is gone */
    char load_msg[MARVIN_TEXT_MAX];
};

static int (*g_run)(const marvin_dvout_host_t *h, const marvin_dvout_opts_t *o, char *why, size_t why_cap);

void marvin_dvplay_set_run_hook(int (*run)(const marvin_dvout_host_t *h, const marvin_dvout_opts_t *o, char *why,
                                           size_t why_cap))
{
    g_run = run;
}

marvin_status_t marvin_dvplay_opts_to_run(const marvin_dvplay_opts_t *o, marvin_dvout_opts_t *run)
{
    if (!o || !run || o->size < sizeof(*o) || !o->path[0] || o->seconds < 0 || o->seconds > 86400 ||
        o->channel < 0 || o->channel > 63)
        return MARVIN_ERR_ARG;
    marvin_dvout_opts_default(run);
    run->files[0] = o->path;
    run->nfiles = 1;
    run->secs = o->seconds;
    run->play = o->play != 0;
    run->channel = o->channel ? o->channel : -1;
    return MARVIN_OK;
}

void marvin_dvplay_end_of(int exit_code, int unplugged, int stopped, marvin_dvplay_state_t *state, marvin_status_t *error)
{
    if (exit_code == MARVIN_DVOUT_EXIT_DEVICE && stopped && !unplugged)
        exit_code = MARVIN_DVOUT_EXIT_OK;  /* stopped while preparing (the load or bring-up left early) */
    switch (exit_code) {
    case MARVIN_DVOUT_EXIT_OK:
    case MARVIN_DVOUT_EXIT_NODATA: /* no recorder connected before the end: nothing to play to, no fault */
    case MARVIN_DVOUT_EXIT_CHECK:  /* played; the stream had a fault (error_text says which) */
        *state = MARVIN_DVPLAY_ENDED;
        *error = MARVIN_OK;
        break;
    case MARVIN_DVOUT_EXIT_USAGE:
        *state = MARVIN_DVPLAY_FAILED;
        *error = MARVIN_ERR_CODEC;
        break;
    default:
        *state = MARVIN_DVPLAY_FAILED;
        *error = unplugged ? MARVIN_ERR_UNPLUGGED : MARVIN_ERR_USB;
        break;
    }
}

void marvin_dvplay_progress_to_status(const marvin_dvout_progress_t *pr, marvin_dvplay_status_t *st)
{
    switch (pr->state) {
    case MARVIN_DVOUT_ST_PREPARING: st->state = MARVIN_DVPLAY_PREPARING; break;
    case MARVIN_DVOUT_ST_SERVING: st->state = MARVIN_DVPLAY_WAITING; break;
    case MARVIN_DVOUT_ST_TRANSMITTING: st->state = MARVIN_DVPLAY_PLAYING; break;
    case MARVIN_DVOUT_ST_ENDED: break;  /* the run's exit code decides (marvin_dvplay_end_of) */
    }
    snprintf(st->deck, sizeof(st->deck), "%s", pr->deck);
    st->frames_sent = pr->frames_sent;
    st->controller = pr->controller;
    st->channel = pr->channel;
    st->bus_resets = pr->bus_resets;
    st->frames_skipped_resets = pr->frames_skipped_resets;
    st->fcp_commands = pr->fcp_commands;
    st->fcp_over_budget = pr->fcp_over_budget;
    st->fcp_max_ms = pr->fcp_max_ms;
    st->fcp_avg_ms = pr->fcp_avg_ms;
    st->underruns = pr->underruns;
    st->underruns_frames = pr->underruns_frames;
}

void marvin_dvplay_format_status(const marvin_dvplay_status_t *st, char *out, size_t cap)
{
    if (!out || !cap)
        return;
    out[0] = 0;
    if (!st)
        return;
    int n = 0;
    switch (st->state) {
    case MARVIN_DVPLAY_PREPARING:
        n = snprintf(out, cap, "Preparing the unit (firmware, the DV playout image, FireWire)");
        break;
    case MARVIN_DVPLAY_WAITING:
        n = snprintf(out, cap, "%s", st->bus_resets && st->frames_sent
                     ? "Waiting for the recorder to connect again after a FireWire bus reset (the deck keeps running)"
                     : "On FireWire as a deck: waiting for the recorder to connect (set it to DV in / record)");
        break;
    case MARVIN_DVPLAY_PLAYING:
        n = snprintf(out, cap, "Playing on channel %u: %s", st->channel, st->deck[0] ? st->deck : "deck stopped");
        break;
    case MARVIN_DVPLAY_ENDED:
        n = snprintf(out, cap, "Ended: %llu frame%s sent", (unsigned long long)st->frames_sent,
                     st->frames_sent == 1 ? "" : "s");
        if (n > 0 && (size_t)n < cap && st->error_text[0])
            n += snprintf(out + n, cap - (size_t)n, "; the stream had a fault: %s", st->error_text);
        break;
    case MARVIN_DVPLAY_FAILED:
        n = snprintf(out, cap, "Failed: %s", st->error_text[0] ? st->error_text : marvin_strerror(st->error));
        break;
    }
    if (st->state == MARVIN_DVPLAY_FAILED || st->state == MARVIN_DVPLAY_PREPARING)
        return;
    if (n > 0 && (size_t)n < cap && st->fcp_commands)
        n += snprintf(out + n, cap - (size_t)n, "; AV/C answers max %u ms%s", st->fcp_max_ms,
                      st->fcp_over_budget ? " (some over 100 ms)" : "");
    if (n > 0 && (size_t)n < cap && st->underruns_frames)
        n += snprintf(out + n, cap - (size_t)n, "; %llu cycle%s late while frames were queued",
                      (unsigned long long)st->underruns_frames, st->underruns_frames == 1 ? "" : "s");
    if (n > 0 && (size_t)n < cap && st->bus_resets)
        snprintf(out + n, cap - (size_t)n, "; bus resets %u (%llu frame%s not sent meanwhile)", st->bus_resets,
                 (unsigned long long)st->frames_skipped_resets, st->frames_skipped_resets == 1 ? "" : "s");
}

const char *marvin_dvplay_help_text(void)
{
    return
        "Usage: MarvinPlayoutDV [options] FILE\n"
        "\n"
        "Plays FILE (a raw DV file, .dv, as the DV capture writes it, or an HDV .m2t / .ts) out of the unit's FireWire port, on every model. The unit appears on FireWire as a tape deck with FILE as its tape: set the camcorder or deck to record from DV in (or start the capture program on the other computer); it connects and sends PLAY, STOP, wind and search like to any deck. Ends when the file has played to its end after a PLAY, or with Ctrl+C. A FireWire bus reset (a device plugged in or out) stops the stream until the recorder connects again; the deck keeps running meanwhile, like a real one, so what it played in between is not sent (said so at the end). AVI / MOV files are not read.\n"
        "\n"
        "General:\n"
        "  -d, --device ID          the unit (an id or serial as MarvinCaptureCLI --list-devices shows it); default: the first one\n"
        "  --log FILE               also write everything printed into FILE\n"
        "  --debug                  status as one plain line per second, plus the debug log\n"
        "  --version                the version\n"
        "\n"
        "Deck and stream:\n"
        "  --play                   the deck plays at once when the stream runs, for a recorder that sends no PLAY\n"
        "  --channel N              send at once on channel N (1 to 63) instead of waiting for the recorder to connect, for a recorder that only listens; 63 needs no isochronous resource manager on the bus\n"
        "  --for DUR                stop DUR after the first PLAY (HH:MM:SS, 80s, 1m30s, 2h or a number of seconds)\n"
        "\n"
        "Exit codes: 0 played, 1 usage error or the file cannot be played, 2 device error, 4 the stream had a fault (frames late on FireWire, see the log), 5 nothing was sent (no recorder connected), 130 stopped with Ctrl+C.\n"
        "\n"
        "Examples:\n"
        "  MarvinPlayoutDV tape.dv                            wait for the recorder, play on its PLAY\n"
        "  MarvinPlayoutDV --play --channel 63 tape.dv        a recorder that only listens\n";
}

static marvin_status_t cl_fail(char *err, size_t cap, const char *fmt, ...)
{
    if (err && cap) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, cap, fmt, ap);
        va_end(ap);
    }
    return MARVIN_ERR_ARG;
}

marvin_status_t marvin_dvplay_cmdline_parse(int argc, const char *const *argv, marvin_dvplay_cmdline_t *out, char *err,
                                            size_t err_cap)
{
    if (err && err_cap)
        err[0] = 0;
    if (!out || out->size < sizeof(*out))
        return MARVIN_ERR_ARG;
    memset(out, 0, sizeof(*out));
    out->size = sizeof(*out);
    out->opts.size = sizeof(out->opts);
    if (argc <= 0) {
        out->help = 1;
        return MARVIN_OK;
    }
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            out->help = 1;
            return MARVIN_OK;
        }
        if (!strcmp(argv[i], "--version")) {
            out->version = 1;
            return MARVIN_OK;
        }
    }
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) {
            if (out->opts.path[0])
                return cl_fail(err, err_cap, "one file only (\"%s\" and \"%s\")", out->opts.path, a);
            if (strlen(a) >= sizeof(out->opts.path))
                return cl_fail(err, err_cap, "the file name is too long");
            snprintf(out->opts.path, sizeof(out->opts.path), "%s", a);
            continue;
        }
        const char *eq = !strncmp(a, "--", 2) ? strchr(a, '=') : NULL;
        char nm[32];
        size_t n = eq ? (size_t)(eq - a) : strlen(a);
        if (n >= sizeof(nm))
            return cl_fail(err, err_cap, "unknown option \"%s\"", a);
        memcpy(nm, a, n);
        nm[n] = 0;
        if (!strcmp(nm, "-d"))
            snprintf(nm, sizeof(nm), "--device");
        if (!eq && !strcmp(nm, "--debug")) {
            out->debug = 1;
            continue;
        }
        if (!eq && !strcmp(nm, "--play")) {
            out->opts.play = 1;
            continue;
        }
        if (strcmp(nm, "--device") && strcmp(nm, "--log") && strcmp(nm, "--channel") && strcmp(nm, "--for"))
            return cl_fail(err, err_cap, "unknown option \"%s\" (MarvinPlayoutDV --help)", a);
        const char *v = eq ? eq + 1 : (i + 1 < argc ? argv[++i] : NULL);
        if (!v || !*v)
            return cl_fail(err, err_cap, "%s needs a value", nm);
        if (!strcmp(nm, "--device") || !strcmp(nm, "--log")) {
            char *dst = !strcmp(nm, "--log") ? out->log_path : out->device;
            if (strlen(v) >= MARVIN_PATH_MAX)
                return cl_fail(err, err_cap, "%s: the value is too long", nm);
            snprintf(dst, MARVIN_PATH_MAX, "%s", v);
        } else if (!strcmp(nm, "--channel")) {
            char *end = NULL;
            long ch = strtol(v, &end, 10);
            if (*end || ch < 1 || ch > 63)
                return cl_fail(err, err_cap, "--channel %s: a channel from 1 to 63", v);
            out->opts.channel = (int)ch;
        } else {
            marvin_tc_t d;
            char why[128];
            if (!marvin_dur_parse(v, &d, why, sizeof(why)))
                return cl_fail(err, err_cap, "--for %s: %s", v, why);
            out->opts.seconds = marvin_tc_seconds(&d, 25.0);
            if (out->opts.seconds <= 0)
                return cl_fail(err, err_cap, "--for %s: give a duration above zero", v);
        }
    }
    if (!out->opts.path[0])
        return cl_fail(err, err_cap, "no file to play (MarvinPlayoutDV --help)");
    return MARVIN_OK;
}

int marvin_dvplay_exit_code_of(const marvin_dvplay_status_t *st, int cancelled)
{
    if (!st)
        return 2;
    if (st->state == MARVIN_DVPLAY_FAILED)
        return st->error == MARVIN_ERR_CODEC || st->error == MARVIN_ERR_IO ? 1 : 2;
    if (cancelled)
        return 130;
    if (st->error_text[0])
        return 4;
    if (!st->frames_sent)
        return 5;
    return 0;
}

static void fail(marvin_dvplay_t *p, marvin_status_t e, const char *text)
{
    pthread_mutex_lock(&p->mu);
    p->st.state = MARVIN_DVPLAY_FAILED;
    p->st.error = e;
    snprintf(p->st.error_text, sizeof(p->st.error_text), "%.*s", (int)sizeof(p->st.error_text) - 1, text);
    pthread_mutex_unlock(&p->mu);
    marvin_logf(MARVIN_LOG_ERROR, "dv playout: %s\n", text);
}

/* the run's report into the log: the per-second status at debug level, the rest as info (the RESULT
 * line of a run with a fault as a warning) */
static void on_print(void *user, int status, const char *line)
{
    (void)user;
    const char *pfx = "fw-dv-out: ";
    if (!strncmp(line, pfx, strlen(pfx)))
        line += strlen(pfx);
    int lvl = status ? MARVIN_LOG_DEBUG : MARVIN_LOG_INFO;
    if (!strncmp(line, "RESULT: FAIL", 12) || !strncmp(line, "FATAL", 5))
        lvl = MARVIN_LOG_WARN;
    marvin_logf(lvl, "dv playout: %s", line);
}

static void on_progress(void *user, const marvin_dvout_progress_t *pr)
{
    marvin_dvplay_t *p = user;
    pthread_mutex_lock(&p->mu);
    marvin_dvplay_progress_to_status(pr, &p->st);
    if (pr->unplugged)
        p->unplugged = 1;
    pthread_mutex_unlock(&p->mu);
}

static int load_image(void *user)
{
    marvin_dvplay_t *p = user;
    marvin_hw_status_t st = marvin_session_load_image(&p->bu, MARVIN_HW_MODE_DVOUT);
    if (st == MARVIN_HW_OK)
        return MARVIN_DVOUT_EXIT_OK;
    p->load_err = st == MARVIN_HW_ERR_BITSTREAM_READ ? MARVIN_ERR_FIRMWARE
                : st == MARVIN_HW_ERR_NOT_READY ? MARVIN_ERR_NOT_READY
                : st == MARVIN_HW_ERR_CANCELLED ? MARVIN_OK : MARVIN_ERR_USB;
    snprintf(p->load_msg, sizeof(p->load_msg), "%.*s", (int)sizeof(p->load_msg) - 1,
             p->bu.msg[0] ? p->bu.msg : marvin_hw_strerror(st));
    return MARVIN_DVOUT_EXIT_DEVICE;
}

static void *thread_main(void *arg)
{
    marvin_dvplay_t *p = arg;
    marvin_dvout_host_t h;
    memset(&h, 0, sizeof(h));
    h.stop = &p->stop;
    h.print = on_print;
    h.progress = on_progress;
    h.user = p;
    if (!g_run) {
        marvin_hw_status_t st = marvin_hw_lock_acquire(p->device_id, &p->lock);
        if (st != MARVIN_HW_OK) {
            char m[MARVIN_TEXT_MAX];
            snprintf(m, sizeof(m), "the unit %.200s is in use", p->device_id);
            fail(p, st == MARVIN_HW_ERR_BUSY ? MARVIN_ERR_BUSY : MARVIN_ERR_USB, m);
            return NULL;
        }
        if ((st = marvin_hw_open_by_id(&p->dev, p->device_id)) != MARVIN_HW_OK) {
            char m[MARVIN_TEXT_MAX];
            snprintf(m, sizeof(m), "cannot open the unit: %s", marvin_hw_strerror(st));
            fail(p, MARVIN_ERR_USB, m);
            return NULL;
        }
        p->dev_open = 1;
        p->dev.cancel = &p->stop;
        marvin_session_bringup_init(&p->bu, &p->dev, p->lock);
        st = marvin_hw_bringup_open(&p->bu);
        if (st != MARVIN_HW_OK) {
            if (st != MARVIN_HW_ERR_CANCELLED)
                fail(p, st == MARVIN_HW_ERR_NOT_READY ? MARVIN_ERR_NOT_READY : MARVIN_ERR_FIRMWARE,
                     p->bu.msg[0] ? p->bu.msg : marvin_hw_strerror(st));
            else {
                pthread_mutex_lock(&p->mu);
                p->st.state = MARVIN_DVPLAY_ENDED;
                pthread_mutex_unlock(&p->mu);
            }
            return NULL;
        }
        h.dev = &p->dev;
        h.c = &p->bu.fw;
        h.load_image = load_image;
        h.load_user = p;
    }
    marvin_logf(MARVIN_LOG_INFO, "dv playout: %s on %s%s\n", p->o.path, g_run ? "a test unit" : p->device_id,
                p->o.channel ? " (local connection)" : "");
    char why[MARVIN_TEXT_MAX] = "";
    int code = (g_run ? g_run : marvin_dvout_run)(&h, &p->run, why, sizeof(why));
    if (p->load_err != MARVIN_OK) {
        fail(p, p->load_err, p->load_msg);
        return NULL;
    }
    pthread_mutex_lock(&p->mu);
    int unplugged = p->unplugged;
    pthread_mutex_unlock(&p->mu);
    marvin_dvplay_state_t state;
    marvin_status_t err;
    marvin_dvplay_end_of(code, unplugged, p->stop, &state, &err);
    if (state == MARVIN_DVPLAY_FAILED) {
        fail(p, err, why[0] ? why : code == MARVIN_DVOUT_EXIT_USAGE ? "the file is no DV or HDV recording the playout "
             "can read (see the log)" : "the playout failed (see the log)");
        return NULL;
    }
    pthread_mutex_lock(&p->mu);
    p->st.state = state;
    p->st.error = err;
    if (code == MARVIN_DVOUT_EXIT_CHECK)
        snprintf(p->st.error_text, sizeof(p->st.error_text), "%s", why);
    pthread_mutex_unlock(&p->mu);
    return NULL;
}

int marvin_dvplay_engine_available(const char *device_id, char *why, size_t cap)
{
    if (why && cap)
        why[0] = 0;
    char id[MARVIN_HW_ENUM_ID_MAX], err[512];
    marvin_device_info_t info;
    if (marvin_devsel_choose(MARVIN_HW_OUT_DV, device_id, id, sizeof(id), &info, err, sizeof(err)) != 0) {
        if (why && cap)
            snprintf(why, cap, "%s", err);
        return 0;
    }
    return 1;
}

marvin_status_t marvin_dvplay_engine_start(const char *device_id, const marvin_dvplay_opts_t *o, marvin_dvplay_t **out)
{
    if (!out)
        return MARVIN_ERR_ARG;
    *out = NULL;
    marvin_dvout_opts_t probe;
    if (marvin_dvplay_opts_to_run(o, &probe) != MARVIN_OK)
        return MARVIN_ERR_ARG;
    FILE *f = marvin_fs_fopen(o->path, "rb");
    if (!f) {
        marvin_logf(MARVIN_LOG_WARN, "dv playout: cannot read %s\n", o->path);
        return MARVIN_ERR_IO;
    }
    fclose(f);
    marvin_dvplay_t *p = calloc(1, sizeof(*p));
    if (!p)
        return MARVIN_ERR_NOMEM;
    p->o = *o;
    p->o.size = sizeof(p->o);
    marvin_dvplay_opts_to_run(&p->o, &p->run);  /* files[0] points into p->o */
    marvin_hw_usbq_t uq;
    marvin_session_usbq(MARVIN_HW_MODE_DVOUT, &uq);  /* the settings' [USB] dvout_queued_ms */
    p->run.queue_ms = uq.target_ms;
    pthread_mutex_init(&p->mu, NULL);
    p->st.size = sizeof(p->st);
    p->st.state = MARVIN_DVPLAY_PREPARING;
    p->st.controller = -1;
    if (!g_run) {
        char err[512];
        marvin_device_info_t info;
        if (marvin_devsel_choose(MARVIN_HW_OUT_DV, device_id, p->device_id, sizeof(p->device_id), &info, err,
                                 sizeof(err)) != 0) {
            marvin_logf(MARVIN_LOG_WARN, "dv playout: %s\n", err);
            pthread_mutex_destroy(&p->mu);
            free(p);
            return MARVIN_ERR_NOT_FOUND;
        }
    }
    if (pthread_create(&p->th, NULL, thread_main, p) != 0) {
        pthread_mutex_destroy(&p->mu);
        free(p);
        return MARVIN_ERR_NOMEM;
    }
    *out = p;
    return MARVIN_OK;
}

marvin_status_t marvin_dvplay_engine_status(marvin_dvplay_t *p, marvin_dvplay_status_t *out)
{
    if (!p || !out || out->size < sizeof(*out))
        return MARVIN_ERR_ARG;
    pthread_mutex_lock(&p->mu);
    *out = p->st;
    pthread_mutex_unlock(&p->mu);
    out->size = sizeof(*out);
    return MARVIN_OK;
}

void marvin_dvplay_engine_request_stop(marvin_dvplay_t *p)
{
    if (p)
        p->stop = 1;
}

void marvin_dvplay_engine_stop(marvin_dvplay_t *p)
{
    if (!p)
        return;
    p->stop = 1;
    pthread_join(p->th, NULL);
    if (p->bu.open)
        marvin_hw_bringup_quiesce(&p->bu);
    if (p->dev_open)
        marvin_hw_close(&p->dev);
    if (p->lock)
        marvin_hw_lock_release(p->lock);
    pthread_mutex_destroy(&p->mu);
    free(p);
}
