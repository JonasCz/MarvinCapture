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

/* Deck-control helpers that need no hardware: the TIME CODE answer parser,
 * the transport-state mapping and the countdown formatter. */

#include "pin_deck.h"
#include <stdio.h>
#include <string.h>

static int g_failures = 0;
#define CHECK(cond, msg)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);             \
            g_failures++;                                                    \
        }                                                                    \
    } while (0)

int main(void)
{
    pin_deck_timecode_t tc;

    /* the Canon's answer from docs/reference/deck-control.md: 00:01:33:06 */
    const uint8_t ok[8] = { 0x0c, 0x20, 0x51, 0x71, 0x06, 0x33, 0x01, 0x00 };
    CHECK(pin_deck_parse_timecode(ok, 8, &tc) == 0 && tc.valid, "valid answer parses");
    CHECK(tc.hour == 0 && tc.minute == 1 && tc.second == 33 && tc.frame == 6, "fields");
    CHECK(!tc.drop_frame, "not drop frame");

    /* IN_TRANSITION (tape moving) still carries the position; drop-frame flag */
    const uint8_t moving[8] = { 0x0b, 0x20, 0x51, 0x71, 0x46, 0x59, 0x59, 0x01 };
    CHECK(pin_deck_parse_timecode(moving, 8, &tc) == 0 && tc.drop_frame && tc.hour == 1 &&
          tc.minute == 59 && tc.second == 59 && tc.frame == 6, "in-transition + drop frame");
    /* drop frame (bit 6) on frame 26: still valid */
    const uint8_t df26[8] = { 0x0c, 0x20, 0x51, 0x71, 0x66, 0x00, 0x10, 0x00 };
    CHECK(pin_deck_parse_timecode(df26, 8, &tc) == 0 && tc.drop_frame && tc.frame == 26 &&
          tc.minute == 10, "drop frame, frame 26");
    /* bit 7 is the colour-frame flag, not drop frame */
    const uint8_t cf[8] = { 0x0c, 0x20, 0x51, 0x71, 0x86, 0x00, 0x00, 0x00 };
    CHECK(pin_deck_parse_timecode(cf, 8, &tc) == 0 && !tc.drop_frame && tc.frame == 6,
          "colour frame flag is not drop frame");

    /* not usable: not implemented, short, wrong opcode, no time code (0xff) */
    const uint8_t notimpl[8] = { 0x08, 0x20, 0x51, 0x71, 0xff, 0xff, 0xff, 0xff };
    const uint8_t blank[8] = { 0x0c, 0x20, 0x51, 0x71, 0xff, 0xff, 0xff, 0xff };
    const uint8_t wrongop[8] = { 0x0c, 0x20, 0x52, 0x71, 0x06, 0x33, 0x01, 0x00 };
    CHECK(pin_deck_parse_timecode(notimpl, 8, &tc) != 0 && !tc.valid, "not implemented");
    CHECK(pin_deck_parse_timecode(blank, 8, &tc) != 0, "0xff = no time code");
    CHECK(pin_deck_parse_timecode(ok, 7, &tc) != 0, "short");
    CHECK(pin_deck_parse_timecode(wrongop, 8, &tc) != 0, "wrong opcode");

    /* TRANSPORT STATE (replaces the opcode with the transport mode) */
    {
        pin_capture_opts_t o;
        pin_capture_opts_defaults(&o);
        CHECK(o.retry == 0 && o.retry_attempts == 2 && o.retry_window_s == 0 &&
              o.retry_preroll_s == 0 && o.retry_trigger == PIN_RETRY_ON_ANY_DAMAGE &&
              o.retry_storage == PIN_RETRY_STORAGE_AUTO, "retry defaults: window, preroll, storage automatic");
        CHECK(pin_capture_opts_normalize(&o) == 0, "defaults are normal");
        o.retry = 5; o.retry_attempts = 0; o.retry_window_s = 5; o.retry_preroll_s = 99;
        o.retry_trigger = 7;
        CHECK(pin_capture_opts_normalize(&o) == 1, "out of range changed");
        CHECK(o.retry == 1 && o.retry_attempts == 2 && o.retry_window_s == 0 &&
              o.retry_preroll_s == 30 && o.retry_trigger == PIN_RETRY_ON_ANY_DAMAGE, "clamped");
        o.retry_attempts = 99; o.retry_window_s = 9999;
        pin_capture_opts_normalize(&o);
        CHECK(o.retry_attempts == 10 && o.retry_window_s == 3600, "above the range: the maximum");
        int lo, hi, def;
        pin_retry_setting_range(1, &lo, &hi, &def);
        CHECK(lo == 10 && hi == 3600 && def == 0, "window range (0 = automatic)");
        o.retry_mode = 9; o.retry_storage = 5;
        pin_capture_opts_normalize(&o);
        CHECK(o.retry_mode == PIN_RETRY_AUTO && o.retry_storage == PIN_RETRY_STORAGE_AUTO, "mode / storage clamped");
        o.retry_storage = PIN_RETRY_IN_FILE; o.retry_window_s = 1800;
        pin_capture_opts_normalize(&o);
        CHECK(o.retry_window_s == 1800, "a temporary file holds longer sections");
        o.retry_storage = PIN_RETRY_IN_MEMORY;
        pin_capture_opts_normalize(&o);
        CHECK(o.retry_window_s == 600, "memory: at most 600 s");
        CHECK(pin_retry_setting_help(7)[0] != 0, "whole tape note");
        pin_capture_opts_defaults(&o);
        CHECK(o.retry_ignore_s == 5, "ignore start: 5 s by default");
        o.retry_ignore_s = 5000;
        pin_capture_opts_normalize(&o);
        CHECK(o.retry_ignore_s == 600, "ignore start: clamped to the maximum");
        o.retry_ignore_s = -3;
        pin_capture_opts_normalize(&o);
        CHECK(o.retry_ignore_s == 5, "ignore start: negative = the default");
        pin_retry_setting_range(8, &lo, &hi, &def);
        CHECK(lo == 0 && hi == 600 && def == 5 && pin_retry_setting_help(8)[0] != 0,
              "ignore start: range and help");
        CHECK(o.retry_wind == PIN_RETRY_BACK_AUTO, "wind back: automatic by default");
        o.retry_wind = 7;
        pin_capture_opts_normalize(&o);
        CHECK(o.retry_wind == PIN_RETRY_BACK_AUTO, "wind back: out of range = automatic");
        o.retry_wind = PIN_RETRY_BACK_SEARCH;
        CHECK(pin_capture_opts_normalize(&o) == 0, "wind back: search kept");
        /* a reverse search shows as winding, a forward one as fast forward */
        CHECK(pin_deck_state_from_avc(0xc3, 0x4f) == PIN_DECK_REWINDING &&
              pin_deck_state_from_avc(0xc3, 0x49) == PIN_DECK_REWINDING &&
              pin_deck_state_from_avc(0xc3, 0x3f) == PIN_DECK_FAST_FORWARD &&
              pin_deck_state_from_avc(0xc3, 0x65) == PIN_DECK_PLAYING, "search states");
        /* a probe gives up after its own retry limit */
        {
            const uint8_t cmd[4] = { 0x00, 0x20, 0xc3, 0x4f };
            const uint8_t ni[4] = { 0x08, 0x20, 0xc3, 0x4f };
            CHECK(pin_deck_judge_answer_n(cmd, 4, ni, 4, 0, 1) == PIN_DECK_ANSWER_RETRY &&
                  pin_deck_judge_answer_n(cmd, 4, ni, 4, 1, 1) == PIN_DECK_ANSWER_FAILED &&
                  pin_deck_judge_answer_n(cmd, 4, ni, 4, 1, 0) == PIN_DECK_ANSWER_RETRY,
                  "retry limit of a probe");
        }
        CHECK(pin_retry_setting_help(4)[0] != 0 && pin_retry_setting_help(9)[0] != 0 &&
              pin_retry_setting_help(10)[0] == 0, "help texts");
    }
    CHECK(pin_deck_state_from_avc(0xc4, 0x60) == PIN_DECK_STOPPED, "wind stop");
    CHECK(pin_deck_state_from_avc(0xc4, 0x65) == PIN_DECK_REWINDING, "rewind");
    CHECK(pin_deck_state_from_avc(0xc4, 0x75) == PIN_DECK_FAST_FORWARD, "ff");
    CHECK(pin_deck_state_from_avc(0xc1, 0x60) == PIN_DECK_NO_TAPE, "load medium eject: no cassette");
    CHECK(pin_deck_state_from_avc(0xc3, 0x75) == PIN_DECK_PLAYING, "play");
    CHECK(pin_deck_state_from_avc(0xc3, 0x65) == PIN_DECK_PLAYING, "reverse play");
    CHECK(pin_deck_state_from_avc(0xc3, 0x7d) == PIN_DECK_PAUSED, "pause");
    CHECK(pin_deck_state_from_avc(0xc3, 0x6d) == PIN_DECK_PAUSED, "reverse pause");
    CHECK(pin_deck_state_from_avc(0xd0, 0x7f) == PIN_DECK_UNKNOWN, "echoed query");

    /* the 4-byte commands sent to the deck */
    uint8_t b[8];
    CHECK(pin_deck_build_cmd(PIN_DECK_CMD_REW, b) == 4 && b[2] == 0xc4 && b[3] == 0x65, "REW bytes");
    CHECK(pin_deck_build_cmd(PIN_DECK_CMD_STOP, b) == 4 && b[2] == 0xc4 && b[3] == 0x60, "STOP bytes");
    {
        /* what the deck supports: the probe table and its answers */
        char a[64];
        CHECK(pin_deck_probe_count() > 20 && pin_deck_probe(PIN_DECK_PROBE_EJECT)->cmd[2] == 0xc1 &&
              pin_deck_probe(PIN_DECK_PROBE_EJECT)->cmd[0] == 0x02, "probe table, eject first");
        const uint8_t yes[4] = { 0x0c, 0x20, 0xc1, 0x60 }, no[4] = { 0x08, 0x20, 0xc4, 0x45 };
        pin_deck_probe_answer(PIN_DECK_PROBE_EJECT, 1, yes, 4, a, sizeof(a));
        CHECK(strcmp(a, "yes") == 0, "probe: IMPLEMENTED is yes");
        pin_deck_probe_answer(PIN_DECK_PROBE_EJECT, 0, no, 4, a, sizeof(a));
        CHECK(strcmp(a, "no") == 0, "probe: NOT IMPLEMENTED (after the transport retries) is no");
        pin_deck_probe_answer(PIN_DECK_PROBE_EJECT, 0, NULL, -1, a, sizeof(a));
        CHECK(strcmp(a, "no answer") == 0, "probe: timeout");
        for (int i = 0; i < pin_deck_probe_count(); i++)
            if (pin_deck_probe(i)->cmd[2] == 0x78) {
                const uint8_t m[4] = { 0x0c, 0x20, 0x78, 0x90 };
                pin_deck_probe_answer(i, 1, m, 4, a, sizeof(a));
                CHECK(strstr(a, "HDV 1080i") != NULL, "probe: output signal mode decoded");
            }
    }
    CHECK(pin_deck_build_cmd(PIN_DECK_CMD_EJECT, b) == 4 && b[0] == 0x00 && b[1] == 0x20 && b[2] == 0xc1 &&
          b[3] == 0x60, "EJECT bytes: LOAD MEDIUM eject");

    /* async queries build the right status request without a link */
    pin_deck_async_t a;
    pin_deck_async_start_query(&a, NULL, 1, PIN_DECK_QUERY_TIMECODE, 0);
    CHECK(a.cmd_len == 8 && a.cmd[0] == 0x01 && a.cmd[2] == 0x51 && a.status == PIN_DECK_ASYNC_RUNNING,
          "timecode query");
    pin_deck_async_start_query(&a, NULL, 1, PIN_DECK_QUERY_STATE, 0);
    CHECK(a.cmd_len == 4 && a.cmd[0] == 0x01 && a.cmd[2] == 0xd0, "state query");
    pin_deck_async_start_query(&a, NULL, 0, PIN_DECK_QUERY_STATE, 0);
    CHECK(a.status == PIN_DECK_ASYNC_FAILED, "no camera");

    /* how an answer to a transport command is judged */
    {
        uint8_t rew[8];
        unsigned rl = pin_deck_build_cmd(PIN_DECK_CMD_REW, rew);
        const uint8_t accepted[4] = { 0x09, 0x20, 0xc4, 0x65 };
        const uint8_t rejected[4] = { 0x0a, 0x20, 0xc4, 0x65 };
        const uint8_t notimpl4[4] = { 0x08, 0x20, 0xc4, 0x65 };
        CHECK(pin_deck_judge_answer(rew, rl, accepted, 4, 0) == PIN_DECK_ANSWER_DONE, "accepted");
        CHECK(pin_deck_judge_answer(rew, rl, rejected, 4, 0) == PIN_DECK_ANSWER_FAILED, "rejected");
        CHECK(pin_deck_judge_answer(rew, rl, accepted, 3, 0) == PIN_DECK_ANSWER_FAILED, "short");
        CHECK(pin_deck_judge_answer(rew, rl, accepted, -1, 0) == PIN_DECK_ANSWER_FAILED, "no answer");
        CHECK(pin_deck_judge_answer(rew, rl, notimpl4, 4, 0) == PIN_DECK_ANSWER_RETRY, "08: retry");
        CHECK(pin_deck_judge_answer(rew, rl, notimpl4, 4, PIN_DECK_RETRIES - 1) == PIN_DECK_ANSWER_RETRY,
              "08: last retry");
        CHECK(pin_deck_judge_answer(rew, rl, notimpl4, 4, PIN_DECK_RETRIES) == PIN_DECK_ANSWER_FAILED,
              "08 after the retries: the tape never moved, not done");
        /* TIME CODE is no transport opcode: its 08 is an answer (the caller ignores it) */
        pin_deck_async_t q;
        pin_deck_async_start_query(&q, NULL, 1, PIN_DECK_QUERY_TIMECODE, 0);
        const uint8_t qnot[8] = { 0x08, 0x20, 0x51, 0x71, 0xff, 0xff, 0xff, 0xff };
        CHECK(pin_deck_judge_answer(q.cmd, q.cmd_len, qnot, 8, 0) == PIN_DECK_ANSWER_DONE, "query 08");

        /* the rewind is finished only on a STOPPED deck, 3 s after an accepted REW */
        CHECK(pin_deck_rewind_finished(PIN_DECK_STOPPED, 0, 10.0, 9.0, 13.5), "finished");
        CHECK(!pin_deck_rewind_finished(PIN_DECK_STOPPED, 0, 10.0, 9.0, 12.0), "too soon after REW");
        CHECK(!pin_deck_rewind_finished(PIN_DECK_REWINDING, 0, 10.0, 9.0, 20.0), "still winding");
        CHECK(!pin_deck_rewind_finished(PIN_DECK_STOPPED, 1, 10.0, 9.0, 20.0), "command in flight");
        /* a REW that failed leaves the answer time from before the rewind began */
        CHECK(!pin_deck_rewind_finished(PIN_DECK_STOPPED, 0, 5.0, 9.0, 20.0), "REW never accepted");

        /* PLAY waits until the rewound deck has rested */
        double rest = 0;
        CHECK(!pin_deck_rewind_rested(PIN_DECK_REWINDING, 0, &rest, 50.0) && rest == 0, "winding: no rest");
        CHECK(!pin_deck_rewind_rested(PIN_DECK_STOPPED, 0, &rest, 51.0) && rest == 0, "not finished yet");
        CHECK(!pin_deck_rewind_rested(PIN_DECK_STOPPED, 1, &rest, 52.0) && rest == 52.0, "the rest begins");
        CHECK(!pin_deck_rewind_rested(PIN_DECK_STOPPED, 0, &rest, 53.0) && rest == 52.0, "a poll in flight");
        CHECK(!pin_deck_rewind_rested(PIN_DECK_STOPPED, 1, &rest, 54.0), "still resting");
        CHECK(pin_deck_rewind_rested(PIN_DECK_STOPPED, 1, &rest, 54.5), "rested");
        CHECK(!pin_deck_rewind_rested(PIN_DECK_REWINDING, 0, &rest, 55.0) && rest == 0, "moved again");
    }

    char buf[32];
    pin_format_remaining(330.0, buf, sizeof(buf));
    CHECK(!strcmp(buf, "5m30s"), "5m30s");
    pin_format_remaining(45.2, buf, sizeof(buf));
    CHECK(!strcmp(buf, "46s"), "rounds up");
    pin_format_remaining(3725, buf, sizeof(buf));
    CHECK(!strcmp(buf, "1h02m05s"), "hours");
    pin_format_remaining(-3, buf, sizeof(buf));
    CHECK(!strcmp(buf, "0s"), "clamped");

    /* taskbar progress mode */
    {
        pin_status_snapshot_t st;
        double f;
        memset(&st, 0, sizeof(st));
        st.idle_stop_remaining_s = st.duration_remaining_s = -1;
        st.progress_percent = -1;
        st.state = PIN_STATE_READY;
        CHECK(pin_status_progress(&st, 0, 0, &f) == PIN_PROGRESS_NONE && f == 0, "ready: none");
        st.state = PIN_STATE_PREPARING;
        CHECK(pin_status_progress(&st, 0, 0, &f) == PIN_PROGRESS_INDETERMINATE, "preparing: unknown length");
        st.progress_percent = 25;
        CHECK(pin_status_progress(&st, 0, 0, &f) == PIN_PROGRESS_NORMAL && f == 0.25, "preparing: percent");
        st.state = PIN_STATE_ERROR;
        CHECK(pin_status_progress(&st, 0, 0, &f) == PIN_PROGRESS_ERROR, "error");
        st.state = PIN_STATE_CAPTURING;
        st.signal = 1;
        CHECK(pin_status_progress(&st, 300, 0, &f) == PIN_PROGRESS_INDETERMINATE, "capturing, no limit");
        st.duration_remaining_s = 750;
        CHECK(pin_status_progress(&st, 0, 1000, &f) == PIN_PROGRESS_NORMAL && f == 0.25, "elapsed / limit");
        st.signal = 0;
        st.idle_stop_remaining_s = 75;
        CHECK(pin_status_progress(&st, 300, 1000, &f) == PIN_PROGRESS_NORMAL && f == 0.25,
              "no-signal countdown wins, falls");
        st.idle_stop_remaining_s = -1;
        CHECK(pin_status_progress(&st, 300, 1000, &f) == PIN_PROGRESS_NORMAL && f == 0.25, "limit without timeout");
        st.duration_remaining_s = -1;
        CHECK(pin_status_progress(&st, 0, 0, &f) == PIN_PROGRESS_PAUSED && f == 1, "waiting for signal");
        /* low disk space: yellow while capturing, keeping a bar's value, never over an error */
        st.signal = 1;
        st.disk_low = 1;
        CHECK(pin_status_progress(&st, 0, 0, &f) == PIN_PROGRESS_PAUSED && f == 1, "low disk, no limit: full yellow");
        st.duration_remaining_s = 750;
        CHECK(pin_status_progress(&st, 0, 1000, &f) == PIN_PROGRESS_PAUSED && f == 0.25, "low disk keeps the limit value");
        st.signal = 0;
        st.idle_stop_remaining_s = 75;
        CHECK(pin_status_progress(&st, 300, 1000, &f) == PIN_PROGRESS_PAUSED && f == 0.25, "low disk keeps the countdown");
        st.idle_stop_remaining_s = st.duration_remaining_s = -1;
        st.state = PIN_STATE_READY;
        CHECK(pin_status_progress(&st, 0, 0, &f) == PIN_PROGRESS_NONE, "low disk while idle: none");
        st.state = PIN_STATE_ERROR;
        CHECK(pin_status_progress(&st, 0, 0, &f) == PIN_PROGRESS_ERROR, "error beats low disk");
        st.disk_low = 0;
        st.state = PIN_STATE_REWINDING;
        CHECK(pin_status_progress(&st, 0, 0, NULL) == PIN_PROGRESS_PAUSED, "rewinding");
        st.state = PIN_STATE_STOPPING;
        CHECK(pin_status_progress(&st, 0, 0, &f) == PIN_PROGRESS_INDETERMINATE, "stopping");
    }

    /* every PLAY / WIND mode by name (--play-mode, --list-play-modes) */
    {
        int n = pin_deck_mode_count();
        CHECK(n == 40, "36 PLAY + 4 WIND modes");
        int play = 0;
        for (int i = 0; i < n; i++) {
            const pin_deck_mode_t *m = pin_deck_mode_at(i);
            CHECK(m && m->name && m->label, "entry");
            if (!m) continue;
            CHECK(pin_deck_mode_find(m->name) == m, "name -> mode");
            CHECK(pin_deck_mode_by_code(m->opcode, m->operand) == m, "code -> mode");
            for (int k = 0; k < i; k++)
                CHECK(strcmp(pin_deck_mode_at(k)->name, m->name) != 0, "names unique");
            if (m->opcode == 0xc3) play++;
            else CHECK(m->opcode == 0xc4, "PLAY or WIND");
        }
        CHECK(play == 36, "PLAY operands 30-4f, 65 6d 75 7d");
        CHECK(pin_deck_mode_at(n) == NULL && pin_deck_mode_at(-1) == NULL, "out of range");
        /* the spec's PLAY operands (AV/C Tape Recorder/Player 4.15) */
        for (int op = 0x30; op <= 0x4f; op++)
            CHECK(pin_deck_mode_by_code(0xc3, (uint8_t)op) != NULL, "30-4f all named");
        static const struct { const char *name; uint8_t op, operand; int dir; } want[] = {
            { "next-frame", 0xc3, 0x30, 1 }, { "slowest-fwd", 0xc3, 0x31, 1 }, { "slow-fwd-6", 0xc3, 0x32, 1 },
            { "slow-fwd-1", 0xc3, 0x37, 1 }, { "x1", 0xc3, 0x38, 1 }, { "ff-1", 0xc3, 0x39, 1 },
            { "ff-6", 0xc3, 0x3e, 1 }, { "fastest-fwd", 0xc3, 0x3f, 1 }, { "prev-frame", 0xc3, 0x40, -1 },
            { "slowest-rev", 0xc3, 0x41, -1 }, { "slow-rev-6", 0xc3, 0x42, -1 }, { "slow-rev-1", 0xc3, 0x47, -1 },
            { "x1-rev", 0xc3, 0x48, -1 }, { "fr-1", 0xc3, 0x49, -1 }, { "fr-6", 0xc3, 0x4e, -1 },
            { "fastest-rev", 0xc3, 0x4f, -1 }, { "reverse", 0xc3, 0x65, -1 }, { "reverse-pause", 0xc3, 0x6d, 0 },
            { "forward", 0xc3, 0x75, 1 }, { "forward-pause", 0xc3, 0x7d, 0 },
            { "wind-hs-rew", 0xc4, 0x45, -1 }, { "wind-stop", 0xc4, 0x60, 0 }, { "wind-rew", 0xc4, 0x65, -1 },
            { "wind-ff", 0xc4, 0x75, 1 },
        };
        for (unsigned i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
            const pin_deck_mode_t *m = pin_deck_mode_find(want[i].name);
            CHECK(m && m->opcode == want[i].op && m->operand == want[i].operand && m->direction == want[i].dir,
                  want[i].name);
        }
        CHECK(pin_deck_mode_find("Slow-Rev-1") == pin_deck_mode_find("slow-rev-1"), "case does not matter");
        CHECK(pin_deck_mode_find("slow-rev") == NULL && pin_deck_mode_find("") == NULL &&
              pin_deck_mode_find(NULL) == NULL, "unknown names");
        CHECK(pin_deck_mode_by_code(0xc3, 0x50) == NULL && pin_deck_mode_by_code(0xc2, 0x75) == NULL,
              "undefined codes");
        /* the deck state the TRANSPORT STATE answer to these modes gives */
        CHECK(pin_deck_state_from_avc(0xc3, 0x47) == PIN_DECK_PLAYING, "slow reverse: playing");
        CHECK(pin_deck_state_from_avc(0xc3, 0x4c) == PIN_DECK_REWINDING, "fast reverse: winding");
        const uint8_t acc[4] = { 0x09, 0x20, 0xc3, 0x41 }, rej[4] = { 0x0a, 0x20, 0xc3, 0x41 };
        const uint8_t ni[4] = { 0x08, 0x20, 0xc3, 0x41 }, impl[4] = { 0x0c, 0x20, 0xc3, 0x41 };
        CHECK(strcmp(pin_deck_answer_name(acc, 4), "ACCEPTED") == 0, "accepted");
        CHECK(strcmp(pin_deck_answer_name(rej, 4), "REJECTED") == 0, "rejected");
        CHECK(strcmp(pin_deck_answer_name(ni, 4), "NOT IMPLEMENTED") == 0, "not implemented");
        CHECK(strcmp(pin_deck_answer_name(impl, 4), "IMPLEMENTED") == 0, "implemented");
        CHECK(strcmp(pin_deck_answer_name(acc, 0), "no answer") == 0, "none");
    }

    {
        /* the drop-frame separator only at 29.97 / 59.94: a PAL deck that sets the flag keeps ':' */
        char buf[16];
        pin_deck_format_timecode(buf, sizeof(buf), 1, 2, 3, 4, 1, 1);
        CHECK(strcmp(buf, "01:02:03;04") == 0, "NTSC drop frame: ';'");
        pin_deck_format_timecode(buf, sizeof(buf), 1, 2, 3, 4, 1, 0);
        CHECK(strcmp(buf, "01:02:03:04") == 0, "PAL with the flag set: ':'");
        pin_deck_format_timecode(buf, sizeof(buf), 0, 0, 0, 0, 0, 1);
        CHECK(strcmp(buf, "00:00:00:00") == 0, "NTSC non-drop: ':'");
    }

    {
        /* After a busy (NOT_IMPLEMENTED) answer nothing is in flight until the resend 0.7 s
         * later: polling in that pause must keep the command RUNNING without touching the link
         * (it used to ask p1394_avc_poll(), which says -1 with nothing pending: FAILED). */
        pin_deck_async_t a;
        memset(&a, 0, sizeof(a));
        a.link = NULL;   /* any use of the link would crash */
        a.node = 0xffc0;
        a.status = PIN_DECK_ASYNC_RUNNING;
        a.attempt = 1;
        a.in_flight = 0;
        a.next_send_at = 10.7;
        CHECK(pin_deck_async_poll(&a, 10.1) == PIN_DECK_ASYNC_RUNNING, "busy pause: still running");
        CHECK(pin_deck_async_poll(&a, 10.6) == PIN_DECK_ASYNC_RUNNING && !a.in_flight,
              "busy pause: nothing sent early");
    }

    /* failed TRANSPORT STATE polls: logged once per run, the count when they recover */
    {
        const uint8_t st[4] = { 0x01, 0x20, 0xd0, 0x7f };
        const uint8_t tc[8] = { 0x01, 0x20, 0x51, 0x71, 0xff, 0xff, 0xff, 0xff };
        const uint8_t play[4] = { 0x00, 0x20, 0xc3, 0x75 };
        CHECK(pin_deck_is_state_query(st, 4), "state query");
        CHECK(!pin_deck_is_state_query(tc, 8), "timecode query is not");
        CHECK(!pin_deck_is_state_query(play, 4), "PLAY is not");
        pin_deck_pollfail_t pf = { 0 };
        CHECK(pin_deck_pollfail_note(&pf, 0) == 0, "answered: nothing to log");
        CHECK(pin_deck_pollfail_note(&pf, 1) == 1, "first failure: log");
        CHECK(pin_deck_pollfail_note(&pf, 1) == 0, "second: quiet");
        CHECK(pin_deck_pollfail_note(&pf, 1) == 0, "third: quiet");
        CHECK(pin_deck_pollfail_note(&pf, 0) == -3, "recovered after 3");
        CHECK(pin_deck_pollfail_note(&pf, 0) == 0, "answered again: quiet");
        CHECK(pin_deck_pollfail_note(&pf, 1) == 1, "a new run: log again");
    }

    if (g_failures == 0)
        printf("test_pin_deck: all passed\n");
    return g_failures ? 1 : 0;
}
