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

#include "marvin_deck.h"

#include <stdio.h>

#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <time.h>
#endif

/* The AV/C tape subunit commands (opcodes and operands: docs/reference/deck-control.md). */
unsigned marvin_deck_build_cmd(marvin_deck_cmd_t cmd, uint8_t *out)
{
    static const struct { uint8_t len, b[4]; } table[] = {
        [MARVIN_DECK_CMD_PLAY]  = { 4, { 0x00, 0x20, 0xc3, 0x75 } }, /* PLAY forward */
        [MARVIN_DECK_CMD_PAUSE] = { 4, { 0x00, 0x20, 0xc3, 0x7d } }, /* PLAY forward-pause */
        [MARVIN_DECK_CMD_STOP] = { 4, { 0x00, 0x20, 0xc4, 0x60 } }, /* WIND stop */
        [MARVIN_DECK_CMD_FF]   = { 4, { 0x00, 0x20, 0xc4, 0x75 } }, /* WIND fast-forward */
        [MARVIN_DECK_CMD_REW]  = { 4, { 0x00, 0x20, 0xc4, 0x65 } }, /* WIND rewind */
        /* LOAD MEDIUM eject (AV/C Tape Recorder/Player 2.4, 4.13; optional) */
        [MARVIN_DECK_CMD_EJECT] = { 4, { 0x00, 0x20, 0xc1, 0x60 } },
    };
    if ((unsigned)cmd >= sizeof(table) / sizeof(table[0]))
        return 0;
    memcpy(out, table[cmd].b, table[cmd].len);
    return table[cmd].len;
}

/* ---- what the deck supports ----------------------------------------------------------------- */

#define INQ(op, a) { 0x02, 0x20, (op), (a) }, 4
static const marvin_deck_probe_t PROBES[] = {
    { "LOAD MEDIUM eject (c1 60)", INQ(0xc1, 0x60) },
    { "PLAY slow forward 1 (c3 37)", INQ(0xc3, 0x37) },
    { "PLAY forward (c3 75)", INQ(0xc3, 0x75) },
    { "PLAY forward pause (c3 7d)", INQ(0xc3, 0x7d) },
    { "PLAY reverse, x1 (c3 65)", INQ(0xc3, 0x65) },
    { "PLAY reverse pause (c3 6d)", INQ(0xc3, 0x6d) },
    { "PLAY x1 reverse (c3 48)", INQ(0xc3, 0x48) },
    { "PLAY x1 forward (c3 38)", INQ(0xc3, 0x38) },
    { "PLAY next frame (c3 30)", INQ(0xc3, 0x30) },
    { "PLAY previous frame (c3 40)", INQ(0xc3, 0x40) },
    { "PLAY slowest forward (c3 31)", INQ(0xc3, 0x31) },
    { "PLAY slowest reverse (c3 41)", INQ(0xc3, 0x41) },
    { "PLAY slow reverse 1 (c3 47)", INQ(0xc3, 0x47) },
    { "PLAY fastest forward (c3 3f)", INQ(0xc3, 0x3f) },
    { "PLAY fast forward 1 (c3 39)", INQ(0xc3, 0x39) },
    { "PLAY fast forward 2 (c3 3a)", INQ(0xc3, 0x3a) },
    { "PLAY fast forward 3 (c3 3b)", INQ(0xc3, 0x3b) },
    { "PLAY fast forward 4 (c3 3c)", INQ(0xc3, 0x3c) },
    { "PLAY fast forward 5 (c3 3d)", INQ(0xc3, 0x3d) },
    { "PLAY fast forward 6 (c3 3e)", INQ(0xc3, 0x3e) },
    { "PLAY slow forward 2 (c3 36)", INQ(0xc3, 0x36) },
    { "PLAY slow forward 3 (c3 35)", INQ(0xc3, 0x35) },
    { "PLAY slow forward 4 (c3 34)", INQ(0xc3, 0x34) },
    { "PLAY slow forward 5 (c3 33)", INQ(0xc3, 0x33) },
    { "PLAY slow forward 6 (c3 32)", INQ(0xc3, 0x32) },
    { "PLAY fastest reverse (c3 4f)", INQ(0xc3, 0x4f) },
    { "PLAY fast reverse 6 (c3 4e)", INQ(0xc3, 0x4e) },
    { "PLAY fast reverse 3 (c3 4b)", INQ(0xc3, 0x4b) },
    { "PLAY fast reverse 1 (c3 49)", INQ(0xc3, 0x49) },
    { "PLAY fast reverse 2 (c3 4a)", INQ(0xc3, 0x4a) },
    { "PLAY fast reverse 4 (c3 4c)", INQ(0xc3, 0x4c) },
    { "PLAY fast reverse 5 (c3 4d)", INQ(0xc3, 0x4d) },
    { "PLAY slow reverse 2 (c3 46)", INQ(0xc3, 0x46) },
    { "PLAY slow reverse 3 (c3 45)", INQ(0xc3, 0x45) },
    { "PLAY slow reverse 4 (c3 44)", INQ(0xc3, 0x44) },
    { "PLAY slow reverse 5 (c3 43)", INQ(0xc3, 0x43) },
    { "PLAY slow reverse 6 (c3 42)", INQ(0xc3, 0x42) },
    { "WIND rewind (c4 65)", INQ(0xc4, 0x65) },
    { "WIND high speed rewind (c4 45)", INQ(0xc4, 0x45) },
    { "WIND fast forward (c4 75)", INQ(0xc4, 0x75) },
    { "WIND stop (c4 60)", INQ(0xc4, 0x60) },
    { "RECORD (c2 75)", INQ(0xc2, 0x75) },
    { "TIME CODE search (51)", { 0x02, 0x20, 0x51, 0x20, 0x00, 0x00, 0x00, 0x00 }, 8 },
    { "ABSOLUTE TRACK NUMBER search (52)", { 0x02, 0x20, 0x52, 0x20, 0x00, 0x00, 0x00, 0xff }, 8 },
    { "ABSOLUTE TRACK NUMBER (52) status", { 0x01, 0x20, 0x52, 0x71, 0xff, 0xff, 0xff, 0xff }, 8 },
    { "RELATIVE TIME COUNTER (57) status", { 0x01, 0x20, 0x57, 0x71, 0xff, 0xff, 0xff, 0xff }, 8 },
    { "MEDIUM INFO (da) status", { 0x01, 0x20, 0xda, 0x7f, 0x7f }, 5 },
    { "OUTPUT SIGNAL MODE (78) status", { 0x01, 0x20, 0x78, 0xff }, 4 },
    { "INPUT SIGNAL MODE (79) status", { 0x01, 0x20, 0x79, 0xff }, 4 },
    { "unit POWER (b2) status", { 0x01, 0xff, 0xb2, 0x7f }, 4 },
};
#undef INQ

static uint8_t bcd(int v)
{
    return (uint8_t)((v / 10 % 10) << 4 | v % 10);
}

void marvin_deck_build_cue_tc(int64_t tc, int nominal, uint8_t cmd[8])
{
    const int64_t s = tc / nominal;
    const uint8_t c[8] = { 0x00, 0x20, 0x51, 0x20, bcd((int)(tc % nominal)), bcd((int)(s % 60)), bcd((int)(s / 60 % 60)), bcd((int)(s / 3600 % 24)) };
    memcpy(cmd, c, 8);
}

void marvin_deck_build_cue_track(int32_t atn, int bf, uint8_t cmd[8])
{
    const uint32_t v = ((uint32_t)atn & 0x7fffff) << 1 | (bf ? 1u : 0u);
    const uint8_t c[8] = { 0x00, 0x20, 0x52, 0x20, (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), 0xff };
    memcpy(cmd, c, 8);
}

int marvin_deck_probe_count(void)
{
    return (int)(sizeof(PROBES) / sizeof(PROBES[0]));
}

const marvin_deck_probe_t *marvin_deck_probe(int i)
{
    return i >= 0 && i < marvin_deck_probe_count() ? &PROBES[i] : NULL;
}

static const char *signal_mode_name(uint8_t m)
{
    switch (m) {
    case 0x00: return "SD 525-60 (DV NTSC)";
    case 0x80: return "SD 625-50 (DV PAL)";
    case 0x04: return "SDL 525-60";
    case 0x84: return "SDL 625-50";
    case 0x10: return "HD1 750-60 (HDV 720p)";
    case 0x90: return "HD1 750-50 (HDV 720p)";
    case 0x1a: return "HD2 1125-60 (HDV 1080i)";
    case 0x9a: return "HD2 1125-50 (HDV 1080i)";
    default: return NULL;
    }
}

void marvin_deck_probe_answer(int i, int ok, const uint8_t *r, int n, char *out, size_t cap)
{
    const marvin_deck_probe_t *p = marvin_deck_probe(i);
    if (!out || !cap)
        return;
    /* an answer counts even when the query "failed" (NOT IMPLEMENTED to a transport opcode is
     * retried, then a failure) */
    (void)ok;
    if (!p || !r || n < 3) {
        snprintf(out, cap, "%s", marvin_deck_answer_name(r, n < 1 ? n : 0));
        return;
    }
    if (p->cmd[0] == 0x02) {
        snprintf(out, cap, "%s", r[0] == 0x0c ? "yes" : r[0] == 0x08 ? "no" : r[0] == 0x0a ? "rejected"
                                                                      : "unclear answer");
        return;
    }
    /* a status query */
    if (r[0] == 0x08) { snprintf(out, cap, "not implemented"); return; }
    if (r[0] == 0x0a) { snprintf(out, cap, "rejected (now)"); return; }
    char hex[64] = "";
    size_t h = 0;
    for (int k = 0; k < n && k < 12 && h + 4 < sizeof(hex); k++)
        h += (size_t)snprintf(hex + h, sizeof(hex) - h, "%s%02x", k ? " " : "", r[k]);
    if (p->cmd[2] == 0xda && n >= 5) {
        const char *ct = r[3] == 0x31 ? "VHS" : r[3] == 0x32 ? "DVC cassette" : r[3] == 0x33 ? "D-VHS"
                       : r[3] == 0x60 ? "no cassette" : "cassette type ?";
        const char *wp = r[4] == 0x30 || r[4] == 0x40 ? "write protected"
                       : r[4] == 0x31 || r[4] == 0x41 ? "not protected" : "protection ?";
        snprintf(out, cap, "%s, %s (%s)", ct, wp, hex);
    } else if ((p->cmd[2] == 0x78 || p->cmd[2] == 0x79) && n >= 4) {
        const char *m = signal_mode_name(r[3]);
        snprintf(out, cap, "%s (%s)", m ? m : "mode ?", hex);
    } else if (p->cmd[2] == 0xb2 && n >= 4) {
        snprintf(out, cap, "%s (%s)", r[3] == 0x70 ? "on" : r[3] == 0x60 ? "off" : "?", hex);
    } else {
        snprintf(out, cap, "%s", hex);
    }
}

const char *marvin_deck_fail_text(int resp_len)
{
    return resp_len > 0 ? "refused"
           : resp_len == MARVIN_DECK_NOT_TAKEN ? "stayed busy and did not take"
           : resp_len == MARVIN_DECK_NOT_SENT ? "could not be reached with" : "did not answer";
}

static int fail_len(const marvin_hw_1394_t *link)
{
    return link->avc_fail == P1394_AVC_FAIL_BUSY ? MARVIN_DECK_NOT_TAKEN
           : link->avc_fail == P1394_AVC_FAIL_NOT_SENT ? MARVIN_DECK_NOT_SENT : MARVIN_DECK_NO_ANSWER;
}

const char *marvin_deck_answer_name(const uint8_t *resp, int resp_len)
{
    if (resp_len == MARVIN_DECK_NOT_TAKEN)
        return "not delivered: the deck stayed busy";
    if (resp_len == MARVIN_DECK_NOT_SENT)
        return "not delivered";
    if (!resp || resp_len < 1)
        return "no answer";
    switch (resp[0]) {
    case 0x08: return "NOT IMPLEMENTED";
    case 0x09: return "ACCEPTED";
    case 0x0a: return "REJECTED";
    case 0x0b: return "IN TRANSITION";
    case 0x0c: return "IMPLEMENTED";
    case 0x0d: return "CHANGED";
    case 0x0f: return "INTERIM";
    default: return "unknown answer";
    }
}

static const uint8_t CMD_STATE[4]    = { 0x01, 0x20, 0xd0, 0x7f };
static const uint8_t CMD_TIMECODE[8] = { 0x01, 0x20, 0x51, 0x71, 0xff, 0xff, 0xff, 0xff };
static const uint8_t CMD_TRACK[8]    = { 0x01, 0x20, 0x52, 0x71, 0xff, 0xff, 0xff, 0xff };

marvin_deck_state_t marvin_deck_state_from_avc(uint8_t op, uint8_t mode)
{
    if (op == 0xc3) {
        switch (mode) {
        /* AV/C Tape Recorder/Player 2.4, 4.15 / 4.29: 75 FORWARD, 65 REVERSE, 7D FORWARD
         * PAUSE, 6D REVERSE PAUSE; 39-3E FAST FORWARD 1-6, 3F FASTEST (or unspecified fast)
         * FORWARD, 49-4E FAST REVERSE 1-6, 4F FASTEST (or unspecified fast) REVERSE: a search,
         * shown as winding (the retry winds back with it) */
        case 0x75: case 0x65: return MARVIN_DECK_PLAYING;
        case 0x7d: case 0x6d: return MARVIN_DECK_PAUSED;
        default:
            if (mode >= 0x49 && mode <= 0x4f) return MARVIN_DECK_REWINDING;
            if (mode >= 0x39 && mode <= 0x3f) return MARVIN_DECK_FAST_FORWARD;
            return MARVIN_DECK_PLAYING;
        }
    }
    if (op == 0xc4) {
        switch (mode) {
        case 0x60: return MARVIN_DECK_STOPPED;
        case 0x65: case 0x45: return MARVIN_DECK_REWINDING;
        case 0x75: return MARVIN_DECK_FAST_FORWARD;
        default: return MARVIN_DECK_UNKNOWN;
        }
    }
    if (op == 0xc2)
        return MARVIN_DECK_RECORDING;
    /* LOAD MEDIUM: TRANSPORT STATE answers with it when the cassette is out (60 eject, 31 open
     * tray; AV/C Tape Recorder/Player 2.4, 4.29) */
    if (op == 0xc1 && (mode == 0x60 || mode == 0x31))
        return MARVIN_DECK_NO_TAPE;
    return MARVIN_DECK_UNKNOWN;
}

/* NOT_IMPLEMENTED (0x08) on a transport opcode means "busy, mechanism
 * changing mode" (seen on cameras whose tape mechanism is still moving);
 * retried 5x at 0.7 s. */
static int is_transport_cmd(const uint8_t *cmd, unsigned len)
{
    return len >= 3 && cmd[1] == 0x20 && (cmd[2] == 0xc3 || cmd[2] == 0xc4 || cmd[2] == 0xd0);
}

marvin_status_t marvin_deck_cmd_sync(marvin_hw_1394_t *link, uint16_t node, marvin_deck_cmd_t cmd,
                                uint8_t *resp, unsigned resp_max, int *resp_len)
{
    if (!node)
        return MARVIN_ERR_NO_CAMERA;
    uint8_t cmdbuf[8];
    unsigned clen = marvin_deck_build_cmd(cmd, cmdbuf);
    if (!clen)
        return MARVIN_ERR_ARG;

    uint8_t local_resp[512];
    uint8_t *r = resp ? resp : local_resp;
    unsigned rmax = resp ? resp_max : sizeof(local_resp);

    int rl = -1;
    for (int attempt = 0; attempt < 5; attempt++) {
        rl = p1394_avc(link, node, cmdbuf, clen, r, rmax, 3000);
        if (rl < 0)
            return MARVIN_ERR_DECK;
        if (!(is_transport_cmd(cmdbuf, clen) && r[0] == 0x08))
            break;
        /* busy: sleep handled by caller loop cadence in the sync CLI path;
         * here we just retry immediately, p1394_avc's own INTERIM handling
         * already waits out the slow case. A short sleep (700 ms) so we
         * don't hammer a camera that is mid-transition. */
#if defined(_WIN32)
        Sleep(700);
#else
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 700000000L };
        nanosleep(&ts, NULL);
#endif
    }
    if (resp_len)
        *resp_len = rl;
    if (rl < 4 || r[0] == 0x0a)   /* REJECTED */
        return MARVIN_ERR_DECK;
    return MARVIN_OK;
}

int marvin_deck_parse_timecode(const uint8_t *resp, int rl, marvin_deck_timecode_t *out)
{
    memset(out, 0, sizeof(*out));
    /* STABLE (0c) or IN_TRANSITION (0b: the tape is moving) answers carry data */
    if (rl < 8 || resp[1] != 0x20 || resp[2] != 0x51 || (resp[0] != 0x0c && resp[0] != 0x0b))
        return -1;
    /* frame/second/minute/hour, each one BCD byte, LSB-first in the reply
     * (printed as resp[7]:resp[6]:resp[5]:resp[4]) */
    uint8_t f = resp[4], s = resp[5], m = resp[6], h = resp[7];
    /* 0xff / non-BCD = "no time code" (blank tape, or not readable while winding). The frame
     * byte is laid out as in SMPTE 12M and the DV TC pack (IEC 61834): bits 5-4 tens, bit 6
     * the drop-frame flag, bit 7 the colour-frame flag, so neither flag makes it invalid. */
    if (((f & 0xf) > 9) || ((s & 0xf) > 9) || ((m & 0xf) > 9) || ((h & 0xf) > 9) ||
        ((f >> 4) & 0x3) > 2 || ((s >> 4) & 0x7) > 5 || ((m >> 4) & 0x7) > 5 || ((h >> 4) & 0xf) > 2)
        return -1;
    out->drop_frame = (f & 0x40) != 0;
    out->frame  = ((f >> 4) & 0x3) * 10 + (f & 0xf);
    out->second = ((s >> 4) & 0x7) * 10 + (s & 0xf);
    out->minute = ((m >> 4) & 0x7) * 10 + (m & 0xf);
    out->hour   = ((h >> 4) & 0x3) * 10 + (h & 0xf);
    out->valid = 1;
    return 0;
}

int marvin_deck_parse_track(const uint8_t *resp, int rl, uint32_t *atn, int *bf)
{
    if (rl < 7 || resp[1] != 0x20 || resp[2] != 0x52 || (resp[0] != 0x0c && resp[0] != 0x0b))
        return -1;
    const uint32_t v = resp[4] | (uint32_t)resp[5] << 8 | (uint32_t)resp[6] << 16;
    if (v == 0xffffff)
        return -1;
    *atn = v >> 1;
    *bf = (int)(v & 1);
    return 0;
}

void marvin_deck_format_timecode(char *out, size_t cap, int hour, int minute, int second, int frame,
                                 int drop_frame, int ntsc_rate)
{
    if (!out || !cap)
        return;
    snprintf(out, cap, "%02d:%02d:%02d%c%02d", hour, minute, second,
             drop_frame && ntsc_rate ? ';' : ':', frame);
}

/* --- async ---------------------------------------------------------------- */

int marvin_deck_rewind_finished(marvin_deck_state_t deck, int cmd_in_flight, double cmd_done_s,
                                double rewind_start_s, double now_s)
{
    return deck == MARVIN_DECK_STOPPED && !cmd_in_flight && cmd_done_s >= rewind_start_s &&
           now_s - cmd_done_s > 3.0;
}

int marvin_deck_rewind_rested(marvin_deck_state_t deck, int finished, double *rest_start_s, double now_s)
{
    if (deck != MARVIN_DECK_STOPPED) {
        *rest_start_s = 0;
        return 0;
    }
    if (!finished) /* a status poll in flight: the rest goes on */
        return 0;
    if (*rest_start_s <= 0)
        *rest_start_s = now_s;
    return now_s - *rest_start_s >= MARVIN_DECK_REWIND_REST_S;
}

marvin_deck_answer_t marvin_deck_judge_answer(const uint8_t *cmd, unsigned cmd_len, const uint8_t *resp,
                                              int resp_len, int attempt)
{
    return marvin_deck_judge_answer_n(cmd, cmd_len, resp, resp_len, attempt, 0);
}

marvin_deck_answer_t marvin_deck_judge_answer_n(const uint8_t *cmd, unsigned cmd_len, const uint8_t *resp,
                                                int resp_len, int attempt, int limit)
{
    if (resp_len < 4)
        return MARVIN_DECK_ANSWER_FAILED;
    if (resp[0] == 0x0a) {
        /* REJECTED: not in its present state. A transport command: the mechanism may just be changing
         * mode, ask again */
        if (limit <= 0)
            limit = MARVIN_DECK_REJECT_RETRIES;
        return cmd[0] == 0x00 && is_transport_cmd(cmd, cmd_len) && attempt < limit ? MARVIN_DECK_ANSWER_RETRY
                                                                                  : MARVIN_DECK_ANSWER_FAILED;
    }
    if (limit <= 0)
        limit = MARVIN_DECK_RETRIES;
    if (is_transport_cmd(cmd, cmd_len) && resp[0] == 0x08) {
        /* NOT_IMPLEMENTED to a transport command: the mechanism is still changing mode, ask
         * again. A deck that keeps saying so never moved the tape: taking that as done would
         * read the old "stopped" as the end of a rewind that never happened. */
        return attempt < limit ? MARVIN_DECK_ANSWER_RETRY : MARVIN_DECK_ANSWER_FAILED;
    }
    return MARVIN_DECK_ANSWER_DONE;
}

void marvin_deck_async_start_bytes(marvin_deck_async_t *a, marvin_hw_1394_t *link, uint16_t node,
                                   const uint8_t *cmd, unsigned len, int retry_limit, double now_s)
{
    memset(a, 0, sizeof(*a));
    a->link = link;
    a->node = node;
    if (len > sizeof(a->cmd))
        len = 0;
    if (len)
        memcpy(a->cmd, cmd, len);
    a->cmd_len = len;
    a->retry_limit = retry_limit;
    a->next_send_at = now_s;
    a->status = node && len ? MARVIN_DECK_ASYNC_RUNNING : MARVIN_DECK_ASYNC_FAILED;
}

int marvin_deck_is_state_query(const uint8_t *cmd, unsigned cmd_len)
{
    return cmd && cmd_len == sizeof(CMD_STATE) && memcmp(cmd, CMD_STATE, sizeof(CMD_STATE)) == 0;
}

int marvin_deck_pollfail_note(marvin_deck_pollfail_t *p, int failed)
{
    if (failed)
        return ++p->fails == 1 ? 1 : 0;
    int n = p->fails;
    p->fails = 0;
    return n > 0 ? -n : 0;
}

void marvin_deck_async_start_query(marvin_deck_async_t *a, marvin_hw_1394_t *link, uint16_t node,
                                 marvin_deck_query_t q, double now_s)
{
    memset(a, 0, sizeof(*a));
    a->link = link;
    a->node = node;
    if (q == MARVIN_DECK_QUERY_TIMECODE) {
        memcpy(a->cmd, CMD_TIMECODE, sizeof(CMD_TIMECODE));
        a->cmd_len = sizeof(CMD_TIMECODE);
    } else if (q == MARVIN_DECK_QUERY_TRACK) {
        memcpy(a->cmd, CMD_TRACK, sizeof(CMD_TRACK));
        a->cmd_len = sizeof(CMD_TRACK);
    } else {
        memcpy(a->cmd, CMD_STATE, sizeof(CMD_STATE));
        a->cmd_len = sizeof(CMD_STATE);
    }
    a->next_send_at = now_s;
    a->status = node ? MARVIN_DECK_ASYNC_RUNNING : MARVIN_DECK_ASYNC_FAILED;
}

marvin_deck_async_status_t marvin_deck_async_poll(marvin_deck_async_t *a, double now_s)
{
    if (a->status != MARVIN_DECK_ASYNC_RUNNING)
        return a->status;

    /* Nothing in flight: send once next_send_at is reached. Until then (the 0.7 s pause after
     * a busy answer) there is nothing to poll: p1394_avc_poll() with no command pending says
     * -1, which would fail the command before it is sent again. */
    if (!a->in_flight) {
        if (now_s < a->next_send_at)
            return a->status;
        if (p1394_avc_begin(a->link, a->node, a->cmd, a->cmd_len) != 0) {
            a->resp_len = fail_len(a->link);
            a->status = MARVIN_DECK_ASYNC_FAILED;
            return a->status;
        }
        a->in_flight = 1;
    }

    int rl = p1394_avc_poll(a->link, a->resp, sizeof(a->resp));
    if (rl == 0)
        return a->status; /* still waiting */
    a->in_flight = 0;
    if (rl < 0) {
        a->resp_len = fail_len(a->link);
        a->status = MARVIN_DECK_ASYNC_FAILED;
        return a->status;
    }
    a->resp_len = rl;
    /* a command's own limit is for NOT_IMPLEMENTED (a deck without the operand); REJECTED is the
     * mechanism changing mode and is asked again for as long as always */
    marvin_deck_answer_t ans = marvin_deck_judge_answer_n(a->cmd, a->cmd_len, a->resp, rl, a->attempt,
                                                          a->resp[0] == 0x0a ? 0 : a->retry_limit);
    if (ans == MARVIN_DECK_ANSWER_RETRY) {
        /* busy: retry at +0.7s */
        a->attempt++;
        a->next_send_at = now_s + 0.7;
        return a->status; /* still RUNNING */
    }
    a->status = ans == MARVIN_DECK_ANSWER_DONE ? MARVIN_DECK_ASYNC_DONE : MARVIN_DECK_ASYNC_FAILED;
    return a->status;
}
