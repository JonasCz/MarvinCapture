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

/* Deck-control helpers that need no hardware: the TIME CODE answer parser, how answers to a command
 * are judged (retries, rewind finished / rested), the probe table, the countdown formatter, the
 * taskbar progress rule, the PLAY / WIND mode names and the poll-failure log rule. */

#include "marvin_deck.h"
#include "marvin_deck_modes.h"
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

/* The deck's own search to a place, as the DSR-1500 took it (2026-12-31). */
static void test_cue(void)
{
    static const uint8_t TC[8] = { 0x00, 0x20, 0x51, 0x20, 0x07, 0x34, 0x50, 0x12 }, TRACK[8] = { 0x00, 0x20, 0x52, 0x20, 0x40, 0x42, 0x0f, 0xff },
                         BEFORE0[4] = { 0xb9, 0xff, 0xff, 0xff };
    uint8_t c[8];
    marvin_deck_build_cue_tc(((12 * 60 + 50) * 60 + 34) * 25 + 7, 25, c);
    CHECK(!memcmp(c, TC, 8), "TIME CODE search, 12:50:34:07");
    marvin_deck_build_cue_tc(((12 * 60 + 50) * 60 + 34) * 30 + 29, 30, c);
    CHECK(c[4] == 0x29 && !memcmp(c + 5, TC + 5, 3), "at 30 frames a second");
    marvin_deck_build_cue_track(500000, 0, c);
    CHECK(!memcmp(c, TRACK, 8), "ABSOLUTE TRACK NUMBER search");
    marvin_deck_build_cue_track(-36, 1, c);
    CHECK(!memcmp(c + 4, BEFORE0, 4), "a number before 0");
}

int main(void)
{
    test_cue();
    marvin_deck_timecode_t tc;

    /* the Canon's answer from docs/reference/deck-control.md: 00:01:33:06 */
    const uint8_t ok[8] = { 0x0c, 0x20, 0x51, 0x71, 0x06, 0x33, 0x01, 0x00 };
    CHECK(marvin_deck_parse_timecode(ok, 8, &tc) == 0 && tc.valid, "valid answer parses");
    CHECK(tc.hour == 0 && tc.minute == 1 && tc.second == 33 && tc.frame == 6, "fields");
    CHECK(!tc.drop_frame, "not drop frame");

    /* IN_TRANSITION (tape moving) still carries the position; drop-frame flag */
    const uint8_t moving[8] = { 0x0b, 0x20, 0x51, 0x71, 0x46, 0x59, 0x59, 0x01 };
    CHECK(marvin_deck_parse_timecode(moving, 8, &tc) == 0 && tc.drop_frame && tc.hour == 1 &&
          tc.minute == 59 && tc.second == 59 && tc.frame == 6, "in-transition + drop frame");
    /* drop frame (bit 6) on frame 26: still valid */
    const uint8_t df26[8] = { 0x0c, 0x20, 0x51, 0x71, 0x66, 0x00, 0x10, 0x00 };
    CHECK(marvin_deck_parse_timecode(df26, 8, &tc) == 0 && tc.drop_frame && tc.frame == 26 &&
          tc.minute == 10, "drop frame, frame 26");
    /* bit 7 is the colour-frame flag, not drop frame */
    const uint8_t cf[8] = { 0x0c, 0x20, 0x51, 0x71, 0x86, 0x00, 0x00, 0x00 };
    CHECK(marvin_deck_parse_timecode(cf, 8, &tc) == 0 && !tc.drop_frame && tc.frame == 6,
          "colour frame flag is not drop frame");

    /* not usable: not implemented, short, wrong opcode, no time code (0xff) */
    const uint8_t notimpl[8] = { 0x08, 0x20, 0x51, 0x71, 0xff, 0xff, 0xff, 0xff };
    const uint8_t blank[8] = { 0x0c, 0x20, 0x51, 0x71, 0xff, 0xff, 0xff, 0xff };
    const uint8_t wrongop[8] = { 0x0c, 0x20, 0x52, 0x71, 0x06, 0x33, 0x01, 0x00 };
    CHECK(marvin_deck_parse_timecode(notimpl, 8, &tc) != 0 && !tc.valid, "not implemented");
    CHECK(marvin_deck_parse_timecode(blank, 8, &tc) != 0, "0xff = no time code");
    CHECK(marvin_deck_parse_timecode(ok, 7, &tc) != 0, "short");
    /* blank tape: Sony HDR-HC1E, 2026-12-31 */
    const uint8_t none[8] = { 0x0c, 0x20, 0x51, 0x71, 0xff, 0xff, 0xff, 0xff };
    CHECK(marvin_deck_parse_timecode(none, 8, &tc) != 0 && !tc.valid, "STABLE, but no time code");

    /* ABSOLUTE TRACK NUMBER */
    uint32_t atn = 0;
    int bf = 0;
    const uint8_t t1[8] = { 0x0c, 0x20, 0x52, 0x71, 0x41, 0x0d, 0x03, 0xff };
    CHECK(marvin_deck_parse_track(t1, 8, &atn, &bf) == 0 && atn == 0x30d41 >> 1 && bf == 1, "track number");
    const uint8_t t0[8] = { 0x0b, 0x20, 0x52, 0x71, 0x00, 0x00, 0x00, 0xff };
    CHECK(marvin_deck_parse_track(t0, 8, &atn, &bf) == 0 && atn == 0 && bf == 0, "track 0, while it moves");
    const uint8_t tn[8] = { 0x0c, 0x20, 0x52, 0x71, 0xff, 0xff, 0xff, 0xff }, tr[8] = { 0x08, 0x20, 0x52, 0x71, 0xff, 0xff, 0xff, 0xff };
    CHECK(marvin_deck_parse_track(tn, 8, &atn, &bf) != 0 && marvin_deck_parse_track(tr, 8, &atn, &bf) != 0 &&
          marvin_deck_parse_track(ok, 8, &atn, &bf) != 0 && marvin_deck_parse_track(t1, 6, &atn, &bf) != 0, "none, not implemented, TIME CODE, short");
    CHECK(marvin_deck_parse_timecode(wrongop, 8, &tc) != 0, "wrong opcode");

    {
        /* a probe gives up after its own retry limit */
        {
            const uint8_t cmd[4] = { 0x00, 0x20, 0xc3, 0x4f };
            const uint8_t ni[4] = { 0x08, 0x20, 0xc3, 0x4f };
            CHECK(marvin_deck_judge_answer_n(cmd, 4, ni, 4, 0, 1) == MARVIN_DECK_ANSWER_RETRY &&
                  marvin_deck_judge_answer_n(cmd, 4, ni, 4, 1, 1) == MARVIN_DECK_ANSWER_FAILED &&
                  marvin_deck_judge_answer_n(cmd, 4, ni, 4, 1, 0) == MARVIN_DECK_ANSWER_RETRY,
                  "retry limit of a probe");
        }
    }
    /* the 4-byte commands sent to the deck */
    uint8_t b[8];
    CHECK(marvin_deck_build_cmd(MARVIN_DECK_CMD_REW, b) == 4 && b[2] == 0xc4 && b[3] == 0x65, "REW bytes");
    CHECK(marvin_deck_build_cmd(MARVIN_DECK_CMD_STOP, b) == 4 && b[2] == 0xc4 && b[3] == 0x60, "STOP bytes");
    {
        /* what the deck supports: the probe table and its answers */
        char a[64];
        CHECK(marvin_deck_probe_count() > 20 && marvin_deck_probe(MARVIN_DECK_PROBE_EJECT)->cmd[2] == 0xc1 &&
              marvin_deck_probe(MARVIN_DECK_PROBE_EJECT)->cmd[0] == 0x02, "probe table, eject first");
        const uint8_t yes[4] = { 0x0c, 0x20, 0xc1, 0x60 }, no[4] = { 0x08, 0x20, 0xc4, 0x45 };
        marvin_deck_probe_answer(MARVIN_DECK_PROBE_EJECT, 1, yes, 4, a, sizeof(a));
        CHECK(strcmp(a, "yes") == 0, "probe: IMPLEMENTED is yes");
        marvin_deck_probe_answer(MARVIN_DECK_PROBE_EJECT, 0, no, 4, a, sizeof(a));
        CHECK(strcmp(a, "no") == 0, "probe: NOT IMPLEMENTED (after the transport retries) is no");
        marvin_deck_probe_answer(MARVIN_DECK_PROBE_EJECT, 0, NULL, -1, a, sizeof(a));
        CHECK(strcmp(a, "no answer") == 0, "probe: timeout");
        for (int i = 0; i < marvin_deck_probe_count(); i++)
            if (marvin_deck_probe(i)->cmd[2] == 0x78) {
                const uint8_t m[4] = { 0x0c, 0x20, 0x78, 0x9a };
                marvin_deck_probe_answer(i, 1, m, 4, a, sizeof(a));
                CHECK(strstr(a, "HDV 1080i") != NULL, "probe: output signal mode decoded");
            }
    }
    CHECK(marvin_deck_build_cmd(MARVIN_DECK_CMD_EJECT, b) == 4 && b[0] == 0x00 && b[1] == 0x20 && b[2] == 0xc1 &&
          b[3] == 0x60, "EJECT bytes: LOAD MEDIUM eject");

    /* async queries build the right status request without a link */
    marvin_deck_async_t a;
    marvin_deck_async_start_query(&a, NULL, 1, MARVIN_DECK_QUERY_TIMECODE, 0);
    CHECK(a.cmd_len == 8 && a.cmd[0] == 0x01 && a.cmd[2] == 0x51 && a.status == MARVIN_DECK_ASYNC_RUNNING,
          "timecode query");
    marvin_deck_async_start_query(&a, NULL, 1, MARVIN_DECK_QUERY_STATE, 0);
    CHECK(a.cmd_len == 4 && a.cmd[0] == 0x01 && a.cmd[2] == 0xd0, "state query");
    marvin_deck_async_start_query(&a, NULL, 0, MARVIN_DECK_QUERY_STATE, 0);
    CHECK(a.status == MARVIN_DECK_ASYNC_FAILED, "no camera");

    /* how an answer to a transport command is judged */
    {
        uint8_t rew[8];
        unsigned rl = marvin_deck_build_cmd(MARVIN_DECK_CMD_REW, rew);
        const uint8_t accepted[4] = { 0x09, 0x20, 0xc4, 0x65 };
        const uint8_t rejected[4] = { 0x0a, 0x20, 0xc4, 0x65 };
        const uint8_t notimpl4[4] = { 0x08, 0x20, 0xc4, 0x65 };
        CHECK(marvin_deck_judge_answer(rew, rl, accepted, 4, 0) == MARVIN_DECK_ANSWER_DONE, "accepted");
        CHECK(marvin_deck_judge_answer(rew, rl, rejected, 4, 0) == MARVIN_DECK_ANSWER_RETRY &&
              marvin_deck_judge_answer(rew, rl, rejected, 4, MARVIN_DECK_REJECT_RETRIES - 1) == MARVIN_DECK_ANSWER_RETRY &&
              marvin_deck_judge_answer(rew, rl, rejected, 4, MARVIN_DECK_REJECT_RETRIES) == MARVIN_DECK_ANSWER_FAILED,
              "rejected: again while the mechanism may change mode, then refused");
        CHECK(marvin_deck_judge_answer_n(rew, rl, rejected, 4, 1, 1) == MARVIN_DECK_ANSWER_FAILED, "rejected: own limit");
        {
            const uint8_t st[4] = { 0x01, 0x20, 0xd0, 0x7f }, eject[4] = { 0x00, 0x20, 0xc1, 0x60 };
            CHECK(marvin_deck_judge_answer(st, 4, rejected, 4, 0) == MARVIN_DECK_ANSWER_FAILED &&
                  marvin_deck_judge_answer(eject, 4, rejected, 4, 0) == MARVIN_DECK_ANSWER_FAILED,
                  "a rejected query or eject is final");
        }
        CHECK(marvin_deck_judge_answer(rew, rl, accepted, 3, 0) == MARVIN_DECK_ANSWER_FAILED, "short");
        CHECK(marvin_deck_judge_answer(rew, rl, accepted, -1, 0) == MARVIN_DECK_ANSWER_FAILED, "no answer");
        CHECK(marvin_deck_judge_answer(rew, rl, notimpl4, 4, 0) == MARVIN_DECK_ANSWER_RETRY, "08: retry");
        CHECK(marvin_deck_judge_answer(rew, rl, notimpl4, 4, MARVIN_DECK_RETRIES - 1) == MARVIN_DECK_ANSWER_RETRY,
              "08: last retry");
        CHECK(marvin_deck_judge_answer(rew, rl, notimpl4, 4, MARVIN_DECK_RETRIES) == MARVIN_DECK_ANSWER_FAILED,
              "08 after the retries: the tape never moved, not done");
        /* TIME CODE is no transport opcode: its 08 is an answer (the caller ignores it) */
        marvin_deck_async_t q;
        marvin_deck_async_start_query(&q, NULL, 1, MARVIN_DECK_QUERY_TIMECODE, 0);
        const uint8_t qnot[8] = { 0x08, 0x20, 0x51, 0x71, 0xff, 0xff, 0xff, 0xff };
        CHECK(marvin_deck_judge_answer(q.cmd, q.cmd_len, qnot, 8, 0) == MARVIN_DECK_ANSWER_DONE, "query 08");

        /* the rewind is finished only on a STOPPED deck, 3 s after an accepted REW */
        CHECK(marvin_deck_rewind_finished(MARVIN_DECK_STOPPED, 0, 10.0, 9.0, 13.5), "finished");
        CHECK(!marvin_deck_rewind_finished(MARVIN_DECK_STOPPED, 0, 10.0, 9.0, 12.0), "too soon after REW");
        CHECK(!marvin_deck_rewind_finished(MARVIN_DECK_REWINDING, 0, 10.0, 9.0, 20.0), "still winding");
        CHECK(!marvin_deck_rewind_finished(MARVIN_DECK_STOPPED, 1, 10.0, 9.0, 20.0), "command in flight");
        /* a REW that failed leaves the answer time from before the rewind began */
        CHECK(!marvin_deck_rewind_finished(MARVIN_DECK_STOPPED, 0, 5.0, 9.0, 20.0), "REW never accepted");

        /* PLAY waits until the rewound deck has rested */
        double rest = 0;
        CHECK(!marvin_deck_rewind_rested(MARVIN_DECK_REWINDING, 0, &rest, 50.0) && rest == 0, "winding: no rest");
        CHECK(!marvin_deck_rewind_rested(MARVIN_DECK_STOPPED, 0, &rest, 51.0) && rest == 0, "not finished yet");
        CHECK(!marvin_deck_rewind_rested(MARVIN_DECK_STOPPED, 1, &rest, 52.0) && rest == 52.0, "the rest begins");
        CHECK(!marvin_deck_rewind_rested(MARVIN_DECK_STOPPED, 0, &rest, 53.0) && rest == 52.0, "a poll in flight");
        CHECK(!marvin_deck_rewind_rested(MARVIN_DECK_STOPPED, 1, &rest, 54.0), "still resting");
        CHECK(marvin_deck_rewind_rested(MARVIN_DECK_STOPPED, 1, &rest, 54.5), "rested");
        CHECK(!marvin_deck_rewind_rested(MARVIN_DECK_REWINDING, 0, &rest, 55.0) && rest == 0, "moved again");
    }

    char buf[32];
    marvin_format_remaining(330.0, buf, sizeof(buf));
    CHECK(!strcmp(buf, "5m30s"), "5m30s");
    marvin_format_remaining(45.2, buf, sizeof(buf));
    CHECK(!strcmp(buf, "46s"), "rounds up");
    marvin_format_remaining(3725, buf, sizeof(buf));
    CHECK(!strcmp(buf, "1h02m05s"), "hours");
    marvin_format_remaining(-3, buf, sizeof(buf));
    CHECK(!strcmp(buf, "0s"), "clamped");

    /* taskbar progress mode */
    {
        marvin_status_snapshot_t st;
        double f;
        memset(&st, 0, sizeof(st));
        st.idle_stop_remaining_s = st.duration_remaining_s = -1;
        st.progress_percent = -1;
        st.state = MARVIN_STATE_READY;
        CHECK(marvin_status_progress(&st, 0, 0, &f) == MARVIN_PROGRESS_NONE && f == 0, "ready: none");
        st.state = MARVIN_STATE_PREPARING;
        CHECK(marvin_status_progress(&st, 0, 0, &f) == MARVIN_PROGRESS_INDETERMINATE, "preparing: unknown length");
        st.progress_percent = 25;
        CHECK(marvin_status_progress(&st, 0, 0, &f) == MARVIN_PROGRESS_NORMAL && f == 0.25, "preparing: percent");
        st.state = MARVIN_STATE_ERROR;
        CHECK(marvin_status_progress(&st, 0, 0, &f) == MARVIN_PROGRESS_ERROR, "error");
        st.state = MARVIN_STATE_CAPTURING;
        st.signal = 1;
        CHECK(marvin_status_progress(&st, 300, 0, &f) == MARVIN_PROGRESS_INDETERMINATE, "capturing, no limit");
        st.duration_remaining_s = 750;
        CHECK(marvin_status_progress(&st, 0, 1000, &f) == MARVIN_PROGRESS_NORMAL && f == 0.25, "elapsed / limit");
        st.signal = 0;
        st.idle_stop_remaining_s = 75;
        CHECK(marvin_status_progress(&st, 300, 1000, &f) == MARVIN_PROGRESS_NORMAL && f == 0.25,
              "no-signal countdown wins, falls");
        st.idle_stop_remaining_s = -1;
        CHECK(marvin_status_progress(&st, 300, 1000, &f) == MARVIN_PROGRESS_NORMAL && f == 0.25, "limit without timeout");
        st.duration_remaining_s = -1;
        CHECK(marvin_status_progress(&st, 0, 0, &f) == MARVIN_PROGRESS_PAUSED && f == 1, "waiting for signal");
        /* low disk space: yellow while capturing, keeping a bar's value, never over an error */
        st.signal = 1;
        st.disk_low = 1;
        CHECK(marvin_status_progress(&st, 0, 0, &f) == MARVIN_PROGRESS_PAUSED && f == 1, "low disk, no limit: full yellow");
        st.duration_remaining_s = 750;
        CHECK(marvin_status_progress(&st, 0, 1000, &f) == MARVIN_PROGRESS_PAUSED && f == 0.25, "low disk keeps the limit value");
        st.signal = 0;
        st.idle_stop_remaining_s = 75;
        CHECK(marvin_status_progress(&st, 300, 1000, &f) == MARVIN_PROGRESS_PAUSED && f == 0.25, "low disk keeps the countdown");
        st.idle_stop_remaining_s = st.duration_remaining_s = -1;
        st.state = MARVIN_STATE_READY;
        CHECK(marvin_status_progress(&st, 0, 0, &f) == MARVIN_PROGRESS_NONE, "low disk while idle: none");
        st.state = MARVIN_STATE_ERROR;
        CHECK(marvin_status_progress(&st, 0, 0, &f) == MARVIN_PROGRESS_ERROR, "error beats low disk");
        st.disk_low = 0;
        st.state = MARVIN_STATE_REWINDING;
        CHECK(marvin_status_progress(&st, 0, 0, NULL) == MARVIN_PROGRESS_PAUSED, "rewinding");
        st.state = MARVIN_STATE_STOPPING;
        CHECK(marvin_status_progress(&st, 0, 0, &f) == MARVIN_PROGRESS_INDETERMINATE, "stopping");
    }

    /* the playback speed menu: labels, groups, and what the deck's answers grey out */
    {
        int n = marvin_deck_speed_count(), groups = 0;
        CHECK(n == 30, "normal, 7 fast, 7 slow, and the same in reverse");
        CHECK(marvin_deck_probe_count() <= MARVIN_DECK_PROBE_MAX, "the session has room for every probe answer");
        for (int i = 0; i < n; i++) {
            int op = marvin_deck_speeds_operand(i), asked = 0;
            CHECK(marvin_deck_speed_label(i)[0] != '\0', "speed label");
            CHECK(marvin_deck_modes_by_code(0xc3, (uint8_t)op) != NULL, "speed is a PLAY mode");
            groups += marvin_deck_speed_starts_group(i);
            for (int k = 0; k < marvin_deck_probe_count(); k++) {
                const marvin_deck_probe_t *p = marvin_deck_probe(k);
                asked += p->cmd[0] == 0x02 && p->cmd[2] == 0xc3 && p->cmd[3] == op;
            }
            CHECK(asked == 1, "the deck is asked about every speed once");
            const uint8_t q[4] = { 0x02, 0x20, 0xc3, (uint8_t)op };
            const uint8_t has[4] = { 0x0c, 0x20, 0xc3, (uint8_t)op }, not[4] = { 0x08, 0x20, 0xc3, (uint8_t)op };
            const uint8_t rej[4] = { 0x0a, 0x20, 0xc3, (uint8_t)op };
            uint32_t m = marvin_deck_speeds_answer(0, q, not, 4);
            CHECK(m == (i ? UINT32_C(1) << i : 0), "NOT IMPLEMENTED: missing (normal speed never)");
            CHECK(marvin_deck_speeds_answer(m, q, has, 4) == 0, "IMPLEMENTED: not missing");
            CHECK(marvin_deck_speeds_answer(0, q, rej, 4) == 0 && marvin_deck_speeds_answer(m, q, not, -1) == m,
                  "no clear answer changes nothing");
            CHECK(marvin_deck_speed_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_PLAYING, m, i) == (i == 0) &&
                  marvin_deck_speed_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_PLAYING, 0, i), "greyed out");
        }
        CHECK(groups == 4, "five groups");
        CHECK(marvin_deck_speeds_operand(0) == 0x75, "normal speed first");
        CHECK(marvin_deck_speeds_operand(15) == 0x65 && marvin_deck_speeds_operand(22) == 0x4f &&
              marvin_deck_speeds_operand(29) == 0x41, "reverse speeds last");
        CHECK(marvin_deck_speed_label(-1)[0] == '\0' && marvin_deck_speed_label(n)[0] == '\0' &&
              marvin_deck_speeds_operand(n) == -1 && marvin_deck_speed(NULL, n) == MARVIN_ERR_ARG &&
              !marvin_deck_speed_allowed(MARVIN_STATE_READY, 1, MARVIN_DECK_PLAYING, 0, n), "speed out of range");
        const uint8_t eq[4] = { 0x02, 0x20, 0xc1, 0x60 }, en[4] = { 0x08, 0x20, 0xc1, 0x60 };
        CHECK(marvin_deck_speeds_answer(0, eq, en, 4) == 0, "another command's answer");
        CHECK(marvin_deck_speed_button(MARVIN_STATE_READY, 1, MARVIN_DECK_STOPPED) == 1, "speed menu: stopped");
        CHECK(marvin_deck_speed_button(MARVIN_STATE_READY, 1, MARVIN_DECK_NO_TAPE) == 0 &&
              marvin_deck_speed_button(MARVIN_STATE_READY, 1, MARVIN_DECK_RECORDING) == 0 &&
              marvin_deck_speed_button(MARVIN_STATE_READY, 0, MARVIN_DECK_STOPPED) == 0 &&
              marvin_deck_speed_button(MARVIN_STATE_CAPTURING, 1, MARVIN_DECK_PLAYING) == 0, "speed menu: disabled");
    }

    /* every PLAY / WIND mode by name (--play-mode, --list-play-modes) */
    {
        int n = marvin_deck_modes_count();
        CHECK(n == 40, "36 PLAY + 4 WIND modes");
        int play = 0;
        for (int i = 0; i < n; i++) {
            const marvin_deck_mode_t *m = marvin_deck_modes_at(i);
            CHECK(m && m->name && m->label, "entry");
            if (!m) continue;
            CHECK(marvin_deck_modes_find(m->name) == m, "name -> mode");
            CHECK(marvin_deck_modes_by_code(m->opcode, m->operand) == m, "code -> mode");
            for (int k = 0; k < i; k++)
                CHECK(strcmp(marvin_deck_modes_at(k)->name, m->name) != 0, "names unique");
            if (m->opcode == 0xc3) play++;
            else CHECK(m->opcode == 0xc4, "PLAY or WIND");
        }
        CHECK(play == 36, "PLAY operands 30-4f, 65 6d 75 7d");
        CHECK(marvin_deck_modes_at(n) == NULL && marvin_deck_modes_at(-1) == NULL, "out of range");
        /* the spec's PLAY operands (AV/C Tape Recorder/Player 4.15) */
        for (int op = 0x30; op <= 0x4f; op++)
            CHECK(marvin_deck_modes_by_code(0xc3, (uint8_t)op) != NULL, "30-4f all named");
        CHECK(marvin_deck_modes_find("Slow-Rev-1") == marvin_deck_modes_find("slow-rev-1"), "case does not matter");
        CHECK(marvin_deck_modes_find("slow-rev") == NULL && marvin_deck_modes_find("") == NULL &&
              marvin_deck_modes_find(NULL) == NULL, "unknown names");
        CHECK(marvin_deck_modes_by_code(0xc3, 0x50) == NULL && marvin_deck_modes_by_code(0xc2, 0x75) == NULL,
              "undefined codes");
        const uint8_t acc[4] = { 0x09, 0x20, 0xc3, 0x41 }, rej[4] = { 0x0a, 0x20, 0xc3, 0x41 };
        const uint8_t ni[4] = { 0x08, 0x20, 0xc3, 0x41 }, impl[4] = { 0x0c, 0x20, 0xc3, 0x41 };
        CHECK(strcmp(marvin_deck_answer_name(acc, 4), "ACCEPTED") == 0, "accepted");
        CHECK(strcmp(marvin_deck_answer_name(rej, 4), "REJECTED") == 0, "rejected");
        CHECK(strcmp(marvin_deck_answer_name(ni, 4), "NOT IMPLEMENTED") == 0, "not implemented");
        CHECK(strcmp(marvin_deck_answer_name(impl, 4), "IMPLEMENTED") == 0, "implemented");
        CHECK(strcmp(marvin_deck_answer_name(acc, 0), "no answer") == 0, "none");
        CHECK(strcmp(marvin_deck_answer_name(NULL, MARVIN_DECK_NO_ANSWER), "no answer") == 0, "no answer");
        CHECK(strstr(marvin_deck_answer_name(NULL, MARVIN_DECK_NOT_TAKEN), "stayed busy") != NULL, "never delivered: busy");
        CHECK(strcmp(marvin_deck_answer_name(NULL, MARVIN_DECK_NOT_SENT), "not delivered") == 0, "never delivered");
        CHECK(strcmp(marvin_deck_fail_text(4), "refused") == 0, "refused only with an answer");
        CHECK(strcmp(marvin_deck_fail_text(MARVIN_DECK_NO_ANSWER), "did not answer") == 0, "taken, no answer");
        CHECK(strcmp(marvin_deck_fail_text(MARVIN_DECK_NOT_TAKEN), "stayed busy and did not take") == 0, "busy");
        CHECK(strcmp(marvin_deck_fail_text(MARVIN_DECK_NOT_SENT), "could not be reached with") == 0, "gone");
    }

    {
        /* the drop-frame separator only at 29.97 / 59.94: a PAL deck that sets the flag keeps ':' */
        char buf[16];
        marvin_deck_format_timecode(buf, sizeof(buf), 1, 2, 3, 4, 1, 1);
        CHECK(strcmp(buf, "01:02:03;04") == 0, "NTSC drop frame: ';'");
        marvin_deck_format_timecode(buf, sizeof(buf), 1, 2, 3, 4, 1, 0);
        CHECK(strcmp(buf, "01:02:03:04") == 0, "PAL with the flag set: ':'");
        marvin_deck_format_timecode(buf, sizeof(buf), 0, 0, 0, 0, 0, 1);
        CHECK(strcmp(buf, "00:00:00:00") == 0, "NTSC non-drop: ':'");
    }

    {
        /* After a busy (NOT_IMPLEMENTED) answer nothing is in flight until the resend 0.7 s
         * later: polling in that pause must keep the command RUNNING without touching the link
         * (it used to ask p1394_avc_poll(), which says -1 with nothing pending: FAILED). */
        marvin_deck_async_t a;
        memset(&a, 0, sizeof(a));
        a.link = NULL;   /* any use of the link would crash */
        a.node = 0xffc0;
        a.status = MARVIN_DECK_ASYNC_RUNNING;
        a.attempt = 1;
        a.in_flight = 0;
        a.next_send_at = 10.7;
        CHECK(marvin_deck_async_poll(&a, 10.1) == MARVIN_DECK_ASYNC_RUNNING, "busy pause: still running");
        CHECK(marvin_deck_async_poll(&a, 10.6) == MARVIN_DECK_ASYNC_RUNNING && !a.in_flight,
              "busy pause: nothing sent early");
    }

    /* failed TRANSPORT STATE polls: logged once per run, the count when they recover */
    {
        const uint8_t st[4] = { 0x01, 0x20, 0xd0, 0x7f };
        const uint8_t tc[8] = { 0x01, 0x20, 0x51, 0x71, 0xff, 0xff, 0xff, 0xff };
        const uint8_t play[4] = { 0x00, 0x20, 0xc3, 0x75 };
        CHECK(marvin_deck_is_state_query(st, 4), "state query");
        CHECK(!marvin_deck_is_state_query(tc, 8), "timecode query is not");
        CHECK(!marvin_deck_is_state_query(play, 4), "PLAY is not");
        marvin_deck_pollfail_t pf = { 0 };
        CHECK(marvin_deck_pollfail_note(&pf, 0) == 0, "answered: nothing to log");
        CHECK(marvin_deck_pollfail_note(&pf, 1) == 1, "first failure: log");
        CHECK(marvin_deck_pollfail_note(&pf, 1) == 0, "second: quiet");
        CHECK(marvin_deck_pollfail_note(&pf, 1) == 0, "third: quiet");
        CHECK(marvin_deck_pollfail_note(&pf, 0) == -3, "recovered after 3");
        CHECK(marvin_deck_pollfail_note(&pf, 0) == 0, "answered again: quiet");
        CHECK(marvin_deck_pollfail_note(&pf, 1) == 1, "a new run: log again");
    }

    if (g_failures == 0)
        printf("test_marvin_deck: all passed\n");
    return g_failures ? 1 : 0;
}
