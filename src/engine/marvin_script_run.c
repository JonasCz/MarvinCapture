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
 * The step sequencer behind marvin_script_run() (docs/cli.md): a helper thread
 * that performs a parsed script's settings and actions against a session, and
 * evaluates the wait conditions (marvin_script_eval.c) on status snapshots.
 *
 * Why it is shaped the way it is:
 *  - The session's command mailbox has a single slot (a command posted while
 *    another waits is refused after a moment), so after every command the
 *    sequencer waits until the worker has taken it (cmd.pending clear) and,
 *    for a deck command, until the AV/C transaction is done (deck_busy clear).
 *  - A capture is open from marvin_capture_start() until the next transport
 *    action, the next --capture or the end. Whether *its* end was abnormal is
 *    read from the session's stop reason, matched to this capture by
 *    capture_end_seq (the stop_reason in a snapshot may still be the previous
 *    capture's until the worker has processed the start command).
 *  - Every wait loop goes through poll(), which checks for cancellation, a
 *    capture that ended abnormally and a session in ERROR.
 */

#include "../core/marvin_thread_boost.h"
#include "marvin_script.h"
#include "marvin_format_opts.h"
#include "marvin_devsel.h"
#include "marvin_deck.h"
#include "marvin_deck_modes.h"
#include "marvin_locate.h"
#include "marvin_rawsamples.h"
#include "marvin_retry.h"
#include "marvin_script_eval.h"
#include "marvin_session.h"
#include "marvin_session_priv.h"
#include "marvin_stop.h"
#include "../core/marvin_log.h"
#include "../sinks/marvin_stdout.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <time.h>
#endif

#define EXIT_USAGE 1
#define EXIT_DEVICE 2
#define EXIT_DECK 3
#define EXIT_CAPTURE 4
#define EXIT_NO_VIDEO 5
#define EXIT_CANCELLED 130

#define POLL_MS 100

typedef struct {
    marvin_session_t *s;
    marvin_script_t *sc;
    marvin_script_track_t track;
    marvin_script_obs_t obs;        /* of the last poll() */
    char reason[MARVIN_PATH_MAX + 64]; /* why the script stops, when it does */

    int capture_open;
    unsigned end_seq0;              /* capture_end_seq before the capture was started */
    double cap_t0;                  /* when the capture command was issued */
    const marvin_script_capture_t *cap;
    int ext_checked;

    int no_video;                   /* a capture of this script ended without any video: exit 5 at the end,
                                       unless something more severe happens */
    char no_video_text[MARVIN_PATH_MAX];

    int moved_tape;                 /* a transport command was sent */
    marvin_deck_cmd_t last_cmd;

    /* --seek: what earlier seeks of this script learned about the deck (marvin_locate_t) */
    int seek_learned;
    double seek_rate[2], seek_lead[2], seek_pause_lead;
} run_t;

static void nap(int ms)
{
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

static int failf(run_t *r, int code, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->reason, sizeof(r->reason), fmt, ap);
    va_end(ap);
    return code;
}

static int cancelled(run_t *r)
{
    marvin_session_lock(r->s);
    int c = r->s->script_cancel;
    marvin_session_unlock(r->s);
    return c;
}

static const char *kind_name(int kind)
{
    return kind == MARVIN_KIND_HDV ? "HDV" : kind == MARVIN_KIND_DV ? "DV" : "analog";
}

static const char *kind_default_ext(int kind)
{
    return kind == MARVIN_KIND_HDV ? "m2t" : kind == MARVIN_KIND_DV ? "dv" : "avi";
}

/* The capture of this script ended (by itself or on our stop): consumes it and
 * returns the exit code if it was abnormal, else 0. A capture that got no video
 * is remembered (the script goes on; its exit code becomes 5 at the end). */
static int collect_capture_end(run_t *r)
{
    marvin_session_lock(r->s);
    unsigned seq = r->s->capture_end_seq;
    marvin_stop_reason_t why = r->s->stop_reason;
    int no_video = r->s->stop_no_video;
    char text[MARVIN_PATH_MAX];
    snprintf(text, sizeof(text), "%s", r->s->stop_text);
    marvin_session_unlock(r->s);
    if (seq == r->end_seq0)
        return -1; /* still going */
    r->capture_open = 0;
    if (marvin_stop_abnormal(why))
        return failf(r, EXIT_CAPTURE, "%s", text[0] ? text : "the capture ended abnormally");
    if (no_video) {
        r->no_video = 1;
        snprintf(r->no_video_text, sizeof(r->no_video_text), "%s", text);
    }
    return 0;
}

/* One look at the session: snapshot, observation for the evaluator, and the
 * things that stop a script whatever it is doing. Returns 0 or an exit code. */
static int poll(run_t *r, marvin_status_snapshot_t *st)
{
    marvin_status_snapshot_t local;
    if (!st)
        st = &local;
    if (cancelled(r))
        return failf(r, EXIT_CANCELLED, "cancelled");
    memset(st, 0, sizeof(*st));
    st->size = sizeof(*st);
    marvin_session_get_status(r->s, st);

    if (r->capture_open) {
        int c = collect_capture_end(r);
        if (c > 0)
            return c;
        /* once the stream's kind is known: a capture that waits for its first frame is already
         * CAPTURING to the caller, with stream_kind still the default (analog) */
        if (r->capture_open && !r->ext_checked && st->state == MARVIN_STATE_CAPTURING && st->stream_kind_known) {
            r->ext_checked = 1;
            int k = (int)st->stream_kind;
            if (r->cap && k >= 0 && k < 3 && (r->cap->warn_mask & (1u << k)))
                marvin_logf(MARVIN_LOG_WARN, "script: %s: the file name's extension does not suit %s video; "
                            "writing the default format (.%s) instead\n", r->cap->path, kind_name(k),
                            kind_default_ext(k));
        }
    }
    if (st->state == MARVIN_STATE_ERROR) {
        int deck = st->last_error == MARVIN_ERR_NO_CAMERA || st->last_error == MARVIN_ERR_DECK;
        return failf(r, deck ? EXIT_DECK : EXIT_DEVICE, "%s",
                     st->error_text[0] ? st->error_text : marvin_strerror(st->last_error));
    }

    r->obs.now = marvin_session_now();
    r->obs.deck = st->deck;
    r->obs.camera_present = st->camera_present;
    r->obs.signal = st->signal;
    snprintf(r->obs.timecode, sizeof(r->obs.timecode), "%s", st->timecode);
    r->obs.fps = st->video_fps_num > 0 && st->video_fps_den > 0
                     ? (double)st->video_fps_num / st->video_fps_den : 25.0;
    /* "captured=": frames written since the open capture began (st->frames, the total that restarts
     * at capture start). capture_start_s is set when the file is opened on the first frame; an older
     * value belongs to an earlier capture. */
    marvin_session_lock(r->s);
    double cstart = r->s->capture_start_s;
    marvin_session_unlock(r->s);
    r->obs.capture_active = r->capture_open && cstart > r->cap_t0;
    r->obs.capture_frames = r->obs.capture_active ? st->frames : 0;
    r->obs.tape_end = st->deck_left_play;
    marvin_script_track_observe(&r->track, &r->obs);
    return 0;
}

/* "no camera or deck on the FireWire bus", and when other units are attached, which ones and
 * how to pick one: with two units the first one (the default) is often the one without a camera. */
static int no_camera(run_t *r)
{
    char msg[sizeof(r->reason)];
    size_t n = (size_t)snprintf(msg, sizeof(msg), "no camera or deck on the FireWire bus");
    marvin_device_info_t devs[16];
    for (int i = 0; i < 16; i++) {
        memset(&devs[i], 0, sizeof(devs[i]));
        devs[i].size = sizeof(devs[i]);
    }
    /* a unit picked by id: the others are listed without opening any (no serial probe), as
     * nothing else in such a session touches them */
    int total = r->s->opened_by_id ? marvin_devsel_list_quiet(devs, 16) : marvin_session_devices_enumerate(devs, 16);
    const marvin_device_info_t *here = NULL;
    for (int i = 0; i < total && i < 16; i++)
        if (devs[i].state == MARVIN_DEV_OPEN_HERE)
            here = &devs[i];
    int others = 0;
    const char *first_other = NULL;
    for (int i = 0; i < total && i < 16 && n < sizeof(msg); i++) {
        const marvin_device_info_t *d = &devs[i];
        if (d == here || !d->id[0] || strncmp(d->id, "replay:", 7) == 0 ||
            (d->state != MARVIN_DEV_READY && d->state != MARVIN_DEV_IN_USE && d->state != MARVIN_DEV_PREPARING))
            continue;
        if (!others)
            n += (size_t)snprintf(msg + n, sizeof(msg) - n, " of %s%s%s. Other units attached: ",
                                  here ? here->name : "this unit", here ? " " : "", here ? here->id : "");
        n += (size_t)snprintf(msg + n, n < sizeof(msg) ? sizeof(msg) - n : 0, "%s%s (%s%s)", others ? ", " : "",
                              d->id, d->name, d->state == MARVIN_DEV_READY ? "" : ", in use");
        if (!first_other)
            first_other = d->id;
        others++;
    }
    if (others && n < sizeof(msg))
        snprintf(msg + n, sizeof(msg) - n, ": choose the one the camera is on with -d, for example -d %s",
                 first_other);
    return failf(r, EXIT_DECK, "%s", msg);
}

/* Waits until the session is READY (bring-up, a capture being finalised...). */
static int wait_ready(run_t *r, double timeout_s)
{
    double t0 = marvin_session_now();
    for (;;) {
        marvin_status_snapshot_t st;
        int rc = poll(r, &st);
        if (rc)
            return rc;
        if (st.state == MARVIN_STATE_READY)
            return 0;
        if (marvin_session_now() - t0 > timeout_s)
            return failf(r, EXIT_DEVICE, "the device did not become ready in %.0f s", timeout_s);
        nap(POLL_MS);
    }
}

static int ensure_input(run_t *r, marvin_input_t want)
{
    marvin_status_snapshot_t st = { .size = sizeof(st) };
    marvin_session_get_status(r->s, &st);
    if (st.state == MARVIN_STATE_ERROR)
        return failf(r, EXIT_DEVICE, "%s", st.error_text[0] ? st.error_text : marvin_strerror(st.last_error));
    if (st.state == MARVIN_STATE_CLOSED || st.input != want) {
        marvin_status_t rc = marvin_session_set_input(r->s, want);
        if (rc == MARVIN_ERR_UNSUPPORTED)
            return failf(r, EXIT_DEVICE, "cannot switch the input: %s", marvin_session_analog_unavailable_text());
        if (rc != MARVIN_OK)
            return failf(r, EXIT_DEVICE, "cannot switch the input: %s", marvin_strerror(rc));
    }
    return wait_ready(r, 300.0);
}

/* Stops the open capture (the tape keeps running unless sd says so) and waits
 * until its files are closed. Not interruptible: finalising is the point. It
 * ends when nothing is left to finish: the session in ERROR has ended its
 * capture (fail_locked() in marvin_session.c), and marvin_session_capture_busy()
 * says so. */
static int close_capture(run_t *r, marvin_stop_deck_t sd)
{
    if (!r->capture_open)
        return 0;
    double t0 = marvin_session_now();
    /* the start may still wait for the worker: the stop is refused until it was taken */
    while (marvin_session_capture_stop(r->s, sd) == MARVIN_ERR_STATE) {
        if (marvin_session_now() - t0 > 60.0)
            return failf(r, EXIT_CAPTURE, "the capture could not be stopped");
        nap(50);
    }
    while (marvin_session_capture_busy(r->s)) {
        if (marvin_session_now() - t0 > 1800.0)
            return failf(r, EXIT_CAPTURE, "the capture did not finish closing");
        nap(50);
    }
    int c = collect_capture_end(r);
    if (c > 0)
        return c;
    r->capture_open = 0;
    return 0;
}

/* After a deck command: waits until the worker took it and the AV/C
 * transaction is over (the mailbox has one slot; a second command would
 * overwrite the first). */
static int wait_command_sent(run_t *r)
{
    double t0 = marvin_session_now();
    for (;;) {
        marvin_session_lock(r->s);
        int busy = r->s->cmd.pending || r->s->deck_busy || r->s->deck_q_valid;
        marvin_session_unlock(r->s);
        if (!busy)
            return 0;
        int rc = poll(r, NULL);
        if (rc)
            return rc;
        if (marvin_session_now() - t0 > 15.0)
            return failf(r, EXIT_DECK, "the deck did not answer the command");
        nap(50);
    }
}

static int do_transport(run_t *r, marvin_deck_cmd_t cmd)
{
    int rc = close_capture(r, MARVIN_STOP_DECK_NO);
    if (rc)
        return rc;
    /* is a camera there (the answer takes a moment after bring-up)? */
    double t0 = marvin_session_now();
    marvin_status_snapshot_t st;
    for (;;) {
        rc = poll(r, &st);
        if (rc)
            return rc;
        if (st.camera_present != -1 || marvin_session_now() - t0 > 10.0)
            break;
        nap(POLL_MS);
    }
    if (st.camera_present == 0)
        return no_camera(r);
    if (cmd == MARVIN_DECK_CMD_EJECT) {
        /* the session asks the deck once whether it can (a moment after it was found) */
        while (st.deck_can_eject == -1 && marvin_session_now() - t0 < 10.0) {
            nap(POLL_MS);
            rc = poll(r, &st);
            if (rc)
                return rc;
        }
        if (st.deck_can_eject != 1)
            return failf(r, EXIT_DECK, st.deck_can_eject == 0
                                           ? "this deck cannot eject on command (eject it by hand)"
                                           : "the deck did not say whether it can eject");
    }
    rc = wait_command_sent(r); /* a command from before may still be in flight */
    if (rc)
        return rc;
    marvin_status_t ps = marvin_session_deck(r->s, cmd);
    if (ps != MARVIN_OK)
        return failf(r, EXIT_DECK, "the deck command was refused: %s", marvin_strerror(ps));
    marvin_script_track_transport(&r->track, cmd, marvin_session_now());
    r->moved_tape = 1;
    r->last_cmd = cmd;
    return wait_command_sent(r);
}

/* --play-mode, --list-play-modes: a camera is there (its answer takes a moment after bring-up). */
static int need_camera(run_t *r)
{
    double t0 = marvin_session_now();
    marvin_status_snapshot_t st;
    for (;;) {
        int rc = poll(r, &st);
        if (rc)
            return rc;
        if (st.camera_present != -1 || marvin_session_now() - t0 > 10.0)
            break;
        nap(POLL_MS);
    }
    if (st.camera_present == 0)
        return no_camera(r);
    return 0;
}

/* Sends cmd (AV/C bytes, marvin_session_deck_bytes()) and waits for the deck's answer: 0 with
 * resp / *resp_len filled (*resp_len < 1: no answer), or an exit code. */
static int deck_ask(run_t *r, const uint8_t *cmd, unsigned len, int retries, uint8_t *resp,
                    int resp_max, int *resp_len)
{
    *resp_len = 0;
    int rc = wait_command_sent(r); /* a command from before may still be in flight */
    if (rc)
        return rc;
    unsigned ticket = 0;
    marvin_status_t ps = marvin_session_deck_bytes(r->s, cmd, len, retries, &ticket);
    if (ps != MARVIN_OK)
        return failf(r, EXIT_DECK, "the deck command was refused: %s", marvin_strerror(ps));
    /* room for the NOT IMPLEMENTED retries (marvin_deck_async_poll(): 0.7 s apart) and 3 s per answer */
    double t0 = marvin_session_now();
    for (;;) {
        int got = marvin_session_deck_bytes_result(r->s, ticket, resp, resp_max, resp_len);
        if (got == 1)
            return 0;
        if (got < 0)
            return failf(r, EXIT_DECK, "the deck command was replaced by another one");
        rc = poll(r, NULL);
        if (rc)
            return rc;
        if (marvin_session_now() - t0 > 30.0)
            return failf(r, EXIT_DECK, "the deck did not answer the command");
        nap(20);
    }
}

static int do_mode(run_t *r, uint8_t opcode, uint8_t operand)
{
    if (!opcode) {
        /* --play-mode slow: PLAY as with a GUI's "Play tape in slow motion" (marvin_slowtry.h) */
        marvin_session_set_slow_play(r->s, 1);
        int src = do_transport(r, MARVIN_DECK_CMD_PLAY);
        marvin_session_set_slow_play(r->s, 0);
        return src;
    }
    int rc = close_capture(r, MARVIN_STOP_DECK_NO);
    if (rc)
        return rc;
    rc = need_camera(r);
    if (rc)
        return rc;
    const marvin_deck_mode_t *m = marvin_deck_modes_by_code(opcode, operand);
    char what[64];
    if (m)
        snprintf(what, sizeof(what), "%s (%02x %02x)", m->label, opcode, operand);
    else
        snprintf(what, sizeof(what), "%s %02x", opcode == 0xc4 ? "WIND" : "PLAY", operand);
    const uint8_t cmd[4] = { 0x00, 0x20, opcode, operand };
    uint8_t resp[16];
    int rl = 0;
    rc = deck_ask(r, cmd, sizeof(cmd), 0, resp, sizeof(resp), &rl);
    if (rc)
        return rc;
    marvin_deck_cmd_t as = opcode == 0xc4 && operand == 0x60 ? MARVIN_DECK_CMD_STOP
                        : opcode == 0xc4 && operand == 0x75 ? MARVIN_DECK_CMD_FF
                        : opcode == 0xc4 ? MARVIN_DECK_CMD_REW
                        : (m && m->direction < 0) ? MARVIN_DECK_CMD_REW
                        : (m && m->direction == 0) ? MARVIN_DECK_CMD_PAUSE : MARVIN_DECK_CMD_PLAY;
    if (rl < 1 || resp[0] != 0x09) {
        /* the tape may have moved even if the answer got lost: the failure stops it (script_main) */
        if (rl < 1 && rl != MARVIN_DECK_NOT_TAKEN) {
            r->moved_tape = 1;
            r->last_cmd = as;
        }
        if (rl >= 1 && resp[0] == 0x08)
            return failf(r, EXIT_DECK, "the deck does not have %s (NOT IMPLEMENTED)", what);
        if (rl < 1)
            return failf(r, EXIT_DECK, "the deck %s %s", marvin_deck_fail_text(rl), what);
        return failf(r, EXIT_DECK, "the deck refused %s (%s)", what, marvin_deck_answer_name(resp, rl));
    }
    r->moved_tape = 1;
    r->last_cmd = as;
    /* idle / timecode waits after it: which way the tape runs */
    marvin_script_track_transport(&r->track, as, marvin_session_now());
    return 0;
}

static int do_list_modes(run_t *r)
{
    int rc = close_capture(r, MARVIN_STOP_DECK_NO);
    if (rc)
        return rc;
    rc = need_camera(r);
    if (rc)
        return rc;
    int yes = 0, n = marvin_deck_modes_count();
    for (int i = 0; i < n; i++) {
        const marvin_deck_mode_t *m = marvin_deck_modes_at(i);
        /* SPECIFIC INQUIRY: answered IMPLEMENTED / NOT IMPLEMENTED, never acted on (AV/C General
         * 4.1, 8.3.2). One more ask after NOT IMPLEMENTED, which on a transport opcode can also
         * mean "busy" (marvin_deck.c). */
        const uint8_t cmd[4] = { 0x02, 0x20, m->opcode, m->operand };
        uint8_t resp[16];
        int rl = 0;
        rc = deck_ask(r, cmd, sizeof(cmd), 1, resp, sizeof(resp), &rl);
        if (rc)
            return rc;
        const char *ans = marvin_deck_answer_name(resp, rl);
        if (rl >= 1 && resp[0] == 0x0c)
            yes++;
        char line[160];
        snprintf(line, sizeof(line), "  %-14s %02x %02x  %-26s %s", m->name, m->opcode, m->operand,
                 m->label, ans);
        marvin_session_push_event(r->s, MARVIN_EVT_MESSAGE, i, line);
    }
    char line[96];
    snprintf(line, sizeof(line), "The deck has %d of the %d PLAY / WIND modes (SPECIFIC INQUIRY).", yes, n);
    marvin_session_push_event(r->s, MARVIN_EVT_MESSAGE, n, line);
    return 0;
}

static const char *deck_word(marvin_deck_state_t d)
{
    switch (d) {
    case MARVIN_DECK_STOPPED: return "stopped";
    case MARVIN_DECK_PLAYING: return "playing";
    case MARVIN_DECK_PAUSED: return "paused";
    case MARVIN_DECK_FAST_FORWARD: return "fast forward";
    case MARVIN_DECK_REWINDING: return "rewinding";
    case MARVIN_DECK_RECORDING: return "recording";
    case MARVIN_DECK_NO_TAPE: return "no tape";
    default: return "state unknown";
    }
}

/* --where: the deck's state and timecode, asked now (TRANSPORT STATE, TIME CODE), and the
 * camera's name. During a capture the deck belongs to it: the capture's view then. */
static int do_where(run_t *r)
{
    int rc = need_camera(r);
    if (rc)
        return rc;
    marvin_status_snapshot_t st;
    rc = poll(r, &st);
    if (rc)
        return rc;
    marvin_deck_state_t deck = st.deck;
    char tc[24] = "";
    if (st.state == MARVIN_STATE_CAPTURING || st.state == MARVIN_STATE_REWINDING) {
        snprintf(tc, sizeof(tc), "%s", st.timecode);
    } else {
        static const uint8_t q_state[4] = { 0x01, 0x20, 0xd0, 0x7f };
        static const uint8_t q_tc[8] = { 0x01, 0x20, 0x51, 0x71, 0xff, 0xff, 0xff, 0xff };
        uint8_t resp[16];
        int rl = 0;
        rc = deck_ask(r, q_state, sizeof(q_state), 1, resp, sizeof(resp), &rl);
        if (rc)
            return rc;
        if (rl >= 4 && (resp[0] == 0x0c || resp[0] == 0x09))
            deck = marvin_deck_state_from_avc(resp[2], resp[3]);
        rc = deck_ask(r, q_tc, sizeof(q_tc), 1, resp, sizeof(resp), &rl);
        if (rc)
            return rc;
        marvin_deck_timecode_t t;
        if (marvin_deck_parse_timecode(resp, rl, &t) == 0)
            marvin_deck_format_timecode(tc, sizeof(tc), t.hour, t.minute, t.second, t.frame, t.drop_frame,
                                        st.is_60hz);
        else if (st.signal && st.timecode[0])
            snprintf(tc, sizeof(tc), "%s", st.timecode);   /* from the pictures it sends */
    }
    char line[256];
    snprintf(line, sizeof(line), "Deck: %s, timecode %s%s%s", deck_word(deck),
             tc[0] ? tc : "unknown (the deck does not say)", st.camera_name[0] ? ", camera " : "",
             st.camera_name);
    marvin_session_push_event(r->s, MARVIN_EVT_MESSAGE, 0, line);
    return 0;
}

/* Where the tape is for --seek: the picture's timecode while pictures arrive, else the deck's
 * last TIME CODE answer. */
static void seek_observe(run_t *r, const marvin_status_snapshot_t *st, marvin_locate_obs_t *o)
{
    double fps = st->is_60hz ? 29.97 : 25.0;
    memset(o, 0, sizeof(*o));
    o->now = marvin_session_now();
    o->fps = fps;
    o->deck = st->deck;
    marvin_tc_t t;
    marvin_session_lock(r->s);
    int signal = r->s->signal;
    double data_t = r->s->last_data_s;
    int dtv = r->s->deck_tc_valid;
    marvin_deck_timecode_t dtc = r->s->deck_tc;
    double dts = r->s->deck_tc_s;
    marvin_session_unlock(r->s);
    if (signal && st->timecode[0] && marvin_tc_parse(st->timecode, &t, NULL, 0)) {
        o->tc_valid = 1;
        o->tc = marvin_locate_ticks(t.h, t.m, t.s, t.f, fps);
        o->tc_t = data_t;
        o->tc_stream = 1;
    } else if (dtv) {
        o->tc_valid = 1;
        o->tc = marvin_locate_ticks(dtc.hour, dtc.minute, dtc.second, dtc.frame, fps);
        o->tc_t = dts;
    }
}

static int do_seek(run_t *r, const marvin_tc_t *target)
{
    int rc = close_capture(r, MARVIN_STOP_DECK_NO);
    if (rc)
        return rc;
    rc = need_camera(r);
    if (rc)
        return rc;
    rc = wait_command_sent(r);
    if (rc)
        return rc;
    marvin_status_snapshot_t st;
    rc = poll(r, &st);
    if (rc)
        return rc;
    marvin_locate_t l;
    marvin_locate_init(&l, target->h, target->m, target->s, target->f);
    if (r->seek_learned) {
        memcpy(l.rate, r->seek_rate, sizeof(l.rate));
        memcpy(l.lead_s, r->seek_lead, sizeof(l.lead_s));
        l.pause_lead_s = r->seek_pause_lead;
    }
    /* the session asks the deck's TIME CODE every 0.2 s while there are no pictures */
    marvin_session_lock(r->s);
    r->s->seek_active = 1;
    marvin_session_unlock(r->s);

    unsigned ticket = 0;
    int busy = 0, failed = 0, answer = 0;
    while (l.status == MARVIN_LOCATE_RUNNING) {
        rc = poll(r, &st);
        if (rc)
            break;
        if (busy) {
            uint8_t resp[16];
            int rl = 0;
            int got = marvin_session_deck_bytes_result(r->s, ticket, resp, sizeof(resp), &rl);
            if (got != 0) {
                busy = 0;
                failed = got < 0 || rl < 1 || resp[0] != 0x09;
                answer = got < 0 ? MARVIN_DECK_NO_ANSWER : rl;
            }
        }
        marvin_locate_obs_t o;
        seek_observe(r, &st, &o);
        o.cmd_busy = busy;
        o.cmd_failed = failed;
        o.cmd_fail = marvin_deck_fail_text(answer);
        marvin_locate_action_t a = marvin_locate_tick(&l, &o);
        if (a != MARVIN_LOCATE_ACT_NONE) {
            marvin_deck_cmd_t cmd = a == MARVIN_LOCATE_ACT_REW ? MARVIN_DECK_CMD_REW : a == MARVIN_LOCATE_ACT_FF ? MARVIN_DECK_CMD_FF
                               : a == MARVIN_LOCATE_ACT_PLAY ? MARVIN_DECK_CMD_PLAY : a == MARVIN_LOCATE_ACT_PAUSE ? MARVIN_DECK_CMD_PAUSE
                               : MARVIN_DECK_CMD_STOP;
            uint8_t b[8];
            unsigned len = marvin_deck_build_cmd(cmd, b);
            /* the poll's own query may be in flight: wait for the slot */
            double t0 = marvin_session_now();
            marvin_status_t ps;
            while ((ps = marvin_session_deck_bytes(r->s, b, len, 0, &ticket)) == MARVIN_ERR_STATE &&
                   marvin_session_now() - t0 < 5.0)
                nap(20);
            if (ps != MARVIN_OK) {
                rc = failf(r, EXIT_DECK, "the deck command was refused: %s", marvin_strerror(ps));
                break;
            }
            busy = 1;
            failed = 0;
            r->moved_tape = 1;
            r->last_cmd = cmd;
            marvin_script_track_transport(&r->track, cmd, marvin_session_now());
        }
        nap(50);
    }
    marvin_session_lock(r->s);
    r->s->seek_active = 0;
    marvin_session_unlock(r->s);
    if (rc)
        return rc;
    r->seek_learned = 1;
    memcpy(r->seek_rate, l.rate, sizeof(l.rate));
    memcpy(r->seek_lead, l.lead_s, sizeof(l.lead_s));
    r->seek_pause_lead = l.pause_lead_s;
    char want[16];
    marvin_tc_format(target, want, sizeof(want));
    if (l.status != MARVIN_LOCATE_DONE) {
        wait_command_sent(r);   /* a last STOP it asked for */
        return failf(r, EXIT_DECK, "--seek %s: %s", want, l.why);
    }
    char at[24], line[160];
    marvin_locate_text(l.landed, l.fps, at, sizeof(at));
    snprintf(line, sizeof(line), "Paused at %s (asked for %s)", at, want);
    marvin_session_push_event(r->s, MARVIN_EVT_MESSAGE, 0, line);
    return 0;
}

static int do_capture(run_t *r, const marvin_script_capture_t *c)
{
    int rc = close_capture(r, MARVIN_STOP_DECK_NO);
    if (rc)
        return rc;
    rc = wait_ready(r, 120.0);
    if (rc)
        return rc;

    marvin_capture_opts_t o;
    marvin_capture_opts_defaults(&o);
    snprintf(o.path, sizeof(o.path), "%s", c->to_stdout ? "-" : c->base);
    o.format_analog = c->format[MARVIN_KIND_ANALOG];
    o.format_dv = c->format[MARVIN_KIND_DV];
    o.format_hdv = c->format[MARVIN_KIND_HDV];
    snprintf(o.ts_extension, sizeof(o.ts_extension), "%s", c->ts_ext);
    snprintf(o.title, sizeof(o.title), "%s", c->title);
    o.aspect = c->aspect;          /* --aspect: DV, analog and HDV files alike */
    o.aspect_hdv = c->aspect;
    o.scene_split = c->split;
    o.slow_play = c->slow_play;
    o.slow_play_speed = c->slow_play_speed;
    o.keep_raw = c->keep_raw;
    o.deinterlace = c->deinterlace;
    o.video_quality = c->video_quality;
    o.pcm_audio = c->pcm_audio;
    o.timecode_track = c->timecode_track;
    o.start_deck = 0;
    o.rewind_first = 0;
    if (c->retry && !c->to_stdout) {
        /* the script starts the tape (--play); the retry winds it back and plays it again */
        o.retry = 1;
        if (c->retry_attempts) o.retry_attempts = c->retry_attempts;
        if (c->retry_window_s) o.retry_window_s = c->retry_window_s;
        if (c->retry_preroll_s) o.retry_preroll_s = c->retry_preroll_s;
        o.retry_trigger = c->retry_trigger;
        o.retry_mode = c->retry_mode;
        o.retry_storage = c->retry_storage;
        o.retry_ignore_s = c->retry_ignore_s;
        o.retry_wind = c->retry_wind;
        o.retry_slow = c->retry_slow;
    }
    o.idle_stop_minutes = 0;
    o.max_duration_minutes = 0;

    marvin_output_check_t chk;
    marvin_status_t cs = marvin_session_check_output(r->s, &o, &chk);
    if (cs == MARVIN_ERR_ARG)
        return failf(r, EXIT_USAGE, "--capture %s: %s", c->path, chk.message[0] ? chk.message : "unusable file name");
    if (cs == MARVIN_ERR_CODEC)  /* an H.264 / HEVC format without its encoder here */
        return failf(r, EXIT_USAGE, "--capture %s: %s", c->path, chk.message);
    if (!c->overwrite && !c->to_stdout) {
        /* marvin_check_output() looks at the kind that is arriving, which a stopped deck has
         * not told us yet: check the file name of every kind that could arrive. */
        marvin_status_snapshot_t st;
        rc = poll(r, &st);
        if (rc)
            return rc;
        marvin_format_t cand[2];
        int ncand = 0;
        if (st.input != MARVIN_INPUT_DV) {
            cand[ncand++] = o.format_analog;
        } else {
            /* and a tape can change between DV and HDV during the capture */
            cand[ncand++] = o.format_dv;
            cand[ncand++] = o.format_hdv;
        }
        for (int i = 0; i < ncand; i++) {
            marvin_format_info_t fi = { .size = sizeof(fi) };
            char match[MARVIN_PATH_MAX];
            if (marvin_session_format_info(cand[i], &fi) != MARVIN_OK)
                continue;
            int coll = marvin_naming_collides(c->base, marvin_fmt_is_hdv_ts(cand[i]) && c->ts_ext[0] ? c->ts_ext : fi.extension,
                                              match, sizeof(match));
            if (coll > 0)
                return failf(r, EXIT_USAGE, "%s already exists (use --overwrite to replace it)", match);
            if (coll < 0)   /* nobody is there to confirm: do not risk an earlier capture */
                return failf(r, EXIT_USAGE, "cannot check whether %s already has files named like this "
                             "(use --overwrite to capture anyway)", c->path);
        }
    }

    marvin_session_lock(r->s);
    r->end_seq0 = r->s->capture_end_seq;
    marvin_session_unlock(r->s);
    r->cap_t0 = marvin_session_now();
    marvin_status_t ps = marvin_session_capture_start(r->s, &o, c->overwrite);
    if (ps == MARVIN_ERR_EXISTS)
        return failf(r, EXIT_USAGE, "%s already exists (use --overwrite to replace it)", c->path);
    if (ps != MARVIN_OK)
        return failf(r, EXIT_DEVICE, "cannot start the capture: %s", marvin_strerror(ps));
    r->capture_open = 1;
    r->cap = c;
    r->ext_checked = c->warn_mask == 0;
    /* the worker takes the command; the capture itself may wait for its first frame. A
     * capture start posted with a change the analog source does not run yet (the decoder
     * choice, the standard) waits for the new bring-up: that time does not count. */
    double t0 = marvin_session_now(), first = t0;
    for (;;) {
        marvin_session_lock(r->s);
        int pending = r->s->cmd.pending;
        marvin_session_unlock(r->s);
        if (!pending)
            return 0;
        marvin_status_snapshot_t pst;
        rc = poll(r, &pst);
        if (rc)
            return rc;
        double now = marvin_session_now();
        if (pst.state == MARVIN_STATE_PREPARING && now - first < 300.0)
            t0 = now;
        if (now - t0 > 15.0)
            return failf(r, EXIT_DEVICE, "the capture did not start");
        nap(20);
    }
}

static int do_wait(run_t *r, const marvin_script_item_t *it)
{
    int rc = poll(r, NULL);
    if (rc)
        return rc;
    marvin_script_track_wait_begin(&r->track, &r->obs);
    for (;;) {
        rc = poll(r, NULL);
        if (rc)
            return rc;
        char why[160];
        unsigned mask = 0;
        marvin_eval_result_t res = marvin_script_eval(it->conds, it->nconds, it->wait_all, &r->obs, &r->track, &mask,
                                                      why, sizeof(why));
        if (res == MARVIN_EVAL_MET)
            return 0;
        if (res == MARVIN_EVAL_ERROR)
            return r->obs.camera_present == 0 ? no_camera(r) : failf(r, EXIT_DECK, "%s", why);
        nap(POLL_MS);
    }
}

/* A --capture whose file exists (and no --overwrite) fails when its step is reached,
 * by which time earlier steps may have started the tape. Check them all up front,
 * before the first command, for the kinds that can arrive with the input that is
 * selected at that point of the script. Returns an exit code, 0 if fine. */
static int precheck_targets(run_t *r, marvin_input_t start_input)
{
    marvin_script_t *sc = r->sc;
    marvin_input_t input = start_input;
    for (int i = 0; i < sc->nitems; i++) {
        const marvin_script_item_t *it = &sc->items[i];
        if (it->kind == MARVIN_SITEM_INPUT) {
            input = it->input;
            continue;
        }
        if (it->kind != MARVIN_SITEM_STEP || it->step_kind != MARVIN_SSTEP_CAPTURE || it->cap.overwrite ||
            it->cap.to_stdout)
            continue;
        marvin_format_t cand[2];
        int ncand = 0;
        if (input != MARVIN_INPUT_DV) {
            cand[ncand++] = it->cap.format[MARVIN_KIND_ANALOG];
        } else {
            cand[ncand++] = it->cap.format[MARVIN_KIND_DV];
            cand[ncand++] = it->cap.format[MARVIN_KIND_HDV];
        }
        for (int k = 0; k < ncand; k++) {
            marvin_format_info_t fi = { .size = sizeof(fi) };
            char match[MARVIN_PATH_MAX];
            if (marvin_session_format_info(cand[k], &fi) != MARVIN_OK)
                continue;
            int coll = marvin_naming_collides(it->cap.base, marvin_fmt_is_hdv_ts(cand[k]) && it->cap.ts_ext[0] ? it->cap.ts_ext : fi.extension,
                                              match, sizeof(match));
            if (coll > 0)
                return failf(r, EXIT_USAGE, "%s already exists (use --overwrite to replace it)", match);
            if (coll < 0)   /* nobody is there to confirm: do not risk an earlier capture */
                return failf(r, EXIT_USAGE, "cannot check whether %s already has files named like this "
                             "(use --overwrite to capture anyway)", it->cap.path);
        }
    }
    return 0;
}

/* An analog setting item (--std, a control, --sync-mode) on the session, for input in. */
static void apply_setting(run_t *r, const marvin_script_item_t *it, marvin_input_t in)
{
    marvin_session_t *s = r->s;
    switch (it->kind) {
    case MARVIN_SITEM_STD:
        if (in == MARVIN_INPUT_DV)
            marvin_logf(MARVIN_LOG_WARN, "script: --std ignored: the DV input has no video standard setting\n");
        else if (marvin_session_set_standard(s, it->std) != MARVIN_OK)
            marvin_logf(MARVIN_LOG_WARN, "script: the standard could not be set\n");
        break;
    case MARVIN_SITEM_CONTROL:
        if (in == MARVIN_INPUT_DV)
            marvin_logf(MARVIN_LOG_WARN, "script: analog control ignored: the DV input has none\n");
        else if (marvin_session_set_control(s, it->ctl, it->value) != MARVIN_OK)
            marvin_logf(MARVIN_LOG_WARN, "script: analog control %d could not be set to %d\n", (int)it->ctl,
                        (int)it->value);
        break;
    case MARVIN_SITEM_SYNC:
        if (in == MARVIN_INPUT_DV)
            marvin_logf(MARVIN_LOG_WARN, "script: --sync-mode ignored: the DV input has no decoder\n");
        else if (marvin_session_set_sync_mode(s, (marvin_sync_mode_t)it->value) != MARVIN_OK)
            marvin_logf(MARVIN_LOG_WARN, "script: the sync mode could not be set\n");
        break;
    default:
        break;
    }
}

static int is_setting(const marvin_script_item_t *it)
{
    return it->kind == MARVIN_SITEM_STD || it->kind == MARVIN_SITEM_CONTROL || it->kind == MARVIN_SITEM_SYNC;
}

static int run_items(run_t *r)
{
    marvin_script_t *sc = r->sc;
    marvin_session_t *s = r->s;

    for (int i = 0; i < sc->nitems; i++) {
        const marvin_script_item_t *it = &sc->items[i];
        if (it->kind == MARVIN_SITEM_STEP && it->step_kind == MARVIN_SSTEP_CAPTURE && it->cap.to_stdout) {
            char why[160];
            if (marvin_stdout_check(why, sizeof(why)) != 0)
                return failf(r, EXIT_USAGE, "--capture -: %s", why);
        }
    }

    /* the input the first step needs: the script's, else DV if the session was never brought up */
    int have_pre = 0;
    marvin_input_t pre = MARVIN_INPUT_DV;
    for (int i = 0; i < sc->nitems && sc->items[i].kind != MARVIN_SITEM_STEP; i++)
        if (sc->items[i].kind == MARVIN_SITEM_INPUT) {
            have_pre = 1;
            pre = sc->items[i].input;
        }
    marvin_status_snapshot_t st = { .size = sizeof(st) };
    marvin_session_get_status(s, &st);
    marvin_input_t first_in = have_pre || st.state == MARVIN_STATE_CLOSED ? pre : st.input;
    int rc = precheck_targets(r, first_in);
    if (rc)
        return rc;
    if (sc->raw_samples[0]) {
        char there[MARVIN_PATH_MAX];
        if (marvin_rawsamples_exists(sc->raw_samples, there, sizeof(there)))
            return failf(r, EXIT_USAGE, "--write-raw-samples: %s already exists (raw samples are never written "
                         "over: remove it or pick another name)", there);
        if (marvin_session_set_raw_samples(s, sc->raw_samples) != MARVIN_OK)
            return failf(r, EXIT_USAGE, "--write-raw-samples %s: the session has raw-sample files open already",
                         sc->raw_samples);
    }
    /* The settings before the first step go on before the input is brought up: the session
     * opens the analog input with them (the decoder choice picks the image, acap or araw; the
     * standard the frame size), rather than on the defaults and then again. They are not
     * applied a second time below. */
    int pre_end = 0;
    while (pre_end < sc->nitems && sc->items[pre_end].kind != MARVIN_SITEM_STEP)
        pre_end++;
    int pre_done = first_in != MARVIN_INPUT_DV;
    if (pre_done)
        for (int i = 0; i < pre_end; i++)
            if (is_setting(&sc->items[i]))
                apply_setting(r, &sc->items[i], first_in);
    if (have_pre || st.state == MARVIN_STATE_CLOSED)
        rc = ensure_input(r, pre);
    else
        rc = wait_ready(r, 300.0);
    if (rc)
        return rc;

    for (int i = 0; i < sc->nitems; i++) {
        const marvin_script_item_t *it = &sc->items[i];
        rc = poll(r, &st);
        if (rc)
            return rc;
        switch (it->kind) {
        case MARVIN_SITEM_INPUT:
            rc = ensure_input(r, it->input);
            break;
        case MARVIN_SITEM_STD:
        case MARVIN_SITEM_CONTROL:
        case MARVIN_SITEM_SYNC:
            if (!(pre_done && i < pre_end))
                apply_setting(r, it, st.input);
            break;
        case MARVIN_SITEM_STEP: {
            char desc[MARVIN_PATH_MAX + 32];
            marvin_script_step_description(sc, it->step, desc, sizeof(desc));
            marvin_session_push_event(s, MARVIN_EVT_STEP, it->step, desc);
            switch (it->step_kind) {
            case MARVIN_SSTEP_REW: rc = do_transport(r, MARVIN_DECK_CMD_REW); break;
            case MARVIN_SSTEP_FF: rc = do_transport(r, MARVIN_DECK_CMD_FF); break;
            case MARVIN_SSTEP_PLAY: rc = do_transport(r, MARVIN_DECK_CMD_PLAY); break;
            case MARVIN_SSTEP_PAUSE: rc = do_transport(r, MARVIN_DECK_CMD_PAUSE); break;
            case MARVIN_SSTEP_STOP: rc = do_transport(r, MARVIN_DECK_CMD_STOP); break;
            case MARVIN_SSTEP_EJECT: rc = do_transport(r, MARVIN_DECK_CMD_EJECT); break;
            case MARVIN_SSTEP_CAPTURE: rc = do_capture(r, &it->cap); break;
            case MARVIN_SSTEP_WAIT: rc = do_wait(r, it); break;
            case MARVIN_SSTEP_MODE: rc = do_mode(r, it->mode_opcode, it->mode_operand); break;
            case MARVIN_SSTEP_LIST_MODES: rc = do_list_modes(r); break;
            case MARVIN_SSTEP_WHERE: rc = do_where(r); break;
            case MARVIN_SSTEP_SEEK: rc = do_seek(r, &it->seek_tc); break;
            }
            break;
        }
        }
        if (rc)
            return rc;
    }
    return 0;
}

static void *script_main(void *arg)
{
    run_t *r = arg;
    marvin_session_t *s = r->s;
    r->reason[0] = 0;
    int code = run_items(r);
    char reason[sizeof(r->reason)];
    snprintf(reason, sizeof(reason), "%s", r->reason);

    /* Whatever happened, an open capture is finalised (the tape keeps running). A capture
     * that failed there (a file not written completely) is the failure the exit code reports,
     * also after Ctrl-C or a deck error: losing data matters more to a caller than why the
     * script stopped. */
    int rc2 = close_capture(r, MARVIN_STOP_DECK_NO);
    if (rc2 && (code == 0 || code == EXIT_CANCELLED || code == EXIT_DECK)) {
        code = rc2;
        snprintf(reason, sizeof(reason), "%s", r->reason);
    }
    /* every step ran, but a capture got no video: the least severe failure */
    if (code == 0 && r->no_video) {
        code = EXIT_NO_VIDEO;
        snprintf(reason, sizeof(reason), "%s", r->no_video_text);
    }
    /* Ctrl-C, a deck error or a capture that ended abnormally: stop the tape too if this
     * script moved it, so nothing is left playing. */
    if ((code == EXIT_CANCELLED || code == EXIT_DECK || code == EXIT_CAPTURE) && r->moved_tape && r->last_cmd != MARVIN_DECK_CMD_STOP &&
        r->last_cmd != MARVIN_DECK_CMD_EJECT) {
        marvin_status_snapshot_t st = { .size = sizeof(st) };
        marvin_session_get_status(s, &st);
        if (st.camera_present != 0 && st.state != MARVIN_STATE_ERROR) {
            marvin_session_deck(s, MARVIN_DECK_CMD_STOP);
            double t0 = marvin_session_now();
            for (;;) {
                marvin_session_lock(s);
                int busy = s->cmd.pending || s->deck_busy || s->deck_q_valid;
                marvin_session_unlock(s);
                if (!busy || marvin_session_now() - t0 > 15.0)
                    break;
                nap(50);
            }
        }
    }

    marvin_session_lock(s);
    s->script_running = 0;
    marvin_session_unlock(s);
    marvin_session_push_event(s, MARVIN_EVT_DONE, code, code ? reason : NULL);
    marvin_script_destroy(r->sc);
    free(r);
    return NULL;
}

marvin_status_t marvin_session_script_run(marvin_session_t *s, const struct marvin_script *sc)
{
    if (!s || !sc)
        return MARVIN_ERR_ARG;
    marvin_session_lock(s);
    if (s->script_running) {
        marvin_session_unlock(s);
        return MARVIN_ERR_STATE;
    }
    int join_old = s->script_thread_valid;
    pthread_t old = s->script_thread;
    s->script_thread_valid = 0;
    s->script_running = 1; /* reserved */
    s->script_cancel = 0;
    marvin_session_unlock(s);
    if (join_old)
        pthread_join(old, NULL);

    run_t *r = calloc(1, sizeof(*r));
    marvin_script_t *copy = marvin_script_clone(sc);
    if (!r || !copy) {
        free(r);
        marvin_script_destroy(copy);
        marvin_session_lock(s);
        s->script_running = 0;
        marvin_session_unlock(s);
        return MARVIN_ERR_NOMEM;
    }
    r->s = s;
    r->sc = copy;
    r->last_cmd = MARVIN_DECK_CMD_STOP;
    marvin_script_track_init(&r->track);

    pthread_t t;
    if (marvin_thread_create_masked(&t, script_main, r) != 0) {
        marvin_script_destroy(copy);
        free(r);
        marvin_session_lock(s);
        s->script_running = 0;
        marvin_session_unlock(s);
        return MARVIN_ERR_INTERNAL;
    }
    marvin_session_lock(s);
    s->script_thread = t;
    s->script_thread_valid = 1;
    marvin_session_unlock(s);
    return MARVIN_OK;
}

marvin_status_t marvin_session_script_cancel(marvin_session_t *s)
{
    if (!s)
        return MARVIN_ERR_ARG;
    marvin_session_lock(s);
    int running = s->script_running;
    if (running)
        s->script_cancel = 1;
    marvin_session_unlock(s);
    return running ? MARVIN_OK : MARVIN_ERR_STATE;
}

void marvin_session_script_shutdown(marvin_session_t *s)
{
    marvin_session_lock(s);
    int valid = s->script_thread_valid;
    pthread_t t = s->script_thread;
    s->script_thread_valid = 0;
    if (s->script_running)
        s->script_cancel = 1;
    marvin_session_unlock(s);
    if (valid)
        pthread_join(t, NULL);
}
