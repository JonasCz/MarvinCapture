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

/* The decoder choice (MARVIN_CTL_DECODER: acap or araw, a new bring-up) reaches the analog source
 * before a capture starts, never after: a capture must not run with the other decoder.
 *   1. A script "-i composite --decoder software --capture F --wait ...": the runner hands its
 *      settings to the session before the input is brought up, so the one bring-up opens with the
 *      software decoder (it used to open with the default, acap, and start the capture on it at
 *      once: the change was only noticed while READY, and the capture was already running).
 *   2. marvin_set_control(DECODER) while READY: PREPARING at once ("Switching the decoder"), so a
 *      capture start right after it is refused until the new bring-up is READY; while a capture
 *      runs the choice is refused.
 *   3. A capture start and a decoder change posted back to back: either the change is refused
 *      (the capture had been taken) or the capture starts after the bring-up with the new choice.
 * The replay device runs a synthetic acap dump whatever the choice (its design decides the image);
 * the session logs the choice each bring-up opened with ("decoder chosen: ..."), which is what is
 * checked. */

#include "replay_test_util.h"

#include "anacap_synth.h"

static void write_dump(const char *path)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    asyn_t s;
    asyn_init(&s, 0, 0);
    s.on_packet = asyn_dump_packet;
    s.user = f;
    asyn_start(&s);
    asyn_run(&s, (int64_t)(50.2 * 625 * 864));   /* 2 s, looped by the replay */
    asyn_pad(&s);
    fclose(f);
}

/* the bring-ups seen in the process-wide log: how many, and the choice of the last one */
static int g_opens;
static char g_last_choice[16];

static void drain_log(void)
{
    marvin_event_t ev;
    ev.size = sizeof(ev);
    while (marvin_poll_event(NULL, &ev)) {
        const char *k = "session: analog: replaying";
        if (ev.kind == MARVIN_EVT_LOG && strstr(ev.text, k)) {
            const char *c = strstr(ev.text, "decoder chosen: ");
            g_opens++;
            snprintf(g_last_choice, sizeof(g_last_choice), "%.8s", c ? c + 16 : "?");
            printf("log: %s", ev.text);
        }
        ev.size = sizeof(ev);
    }
}

static void drain_session(marvin_session_t *s, int *done, int *code)
{
    marvin_event_t ev;
    ev.size = sizeof(ev);
    while (marvin_poll_event(s, &ev)) {
        if (ev.kind == MARVIN_EVT_DONE) {
            *done = 1;
            *code = ev.a;
            if (ev.a)
                fprintf(stderr, "script: exit %d: %s\n", ev.a, ev.text);
        }
        ev.size = sizeof(ev);
    }
}

static marvin_state_t wait_state_log(marvin_session_t *s, marvin_state_t want, int timeout_ms, marvin_status_snapshot_t *snap)
{
    for (int waited = 0;; waited += 20) {
        drain_log();
        memset(snap, 0, sizeof(*snap));
        snap->size = sizeof(*snap);
        marvin_get_status(s, snap);
        if (snap->state == want || snap->state == MARVIN_STATE_ERROR || waited >= timeout_ms)
            return snap->state;
        marvin_test_sleep_ms(20);
    }
}

static void capture_opts(marvin_capture_opts_t *o, const char *path)
{
    marvin_capture_opts_defaults(o);
    snprintf(o->path, sizeof(o->path), "%s", path);
    o->format_analog = MARVIN_FMT_ANALOG_AVI;
    o->start_deck = 0;
}

int main(void)
{
    const char *dump = "analog_decoder_acap.bin";
    write_dump(dump);
    marvin_set_log_level(1);
    drain_log();
    g_opens = 0;

    /* 1. the script's settings before its first open */
    {
        marvin_session_t *s = NULL;
        CHECK(marvin_open(dump, &s) == MARVIN_OK);
        remove("dec_script.avi");
        const char *argv[] = { "-i", "composite", "--decoder", "software", "--capture", "dec_script.avi",
                               "--wait", "captured=00:00:01" };
        marvin_script_t *sc = NULL;
        char err[256] = "";
        CHECK(marvin_script_parse((int)(sizeof(argv) / sizeof(argv[0])), argv, &sc, err, sizeof(err)) == MARVIN_OK);
        CHECK(marvin_script_run(s, sc) == MARVIN_OK);
        marvin_script_free(sc);
        int done = 0, code = -1;
        for (int waited = 0; !done && waited < 30000; waited += 20) {
            drain_log();
            drain_session(s, &done, &code);
            marvin_test_sleep_ms(20);
        }
        drain_log();
        CHECK(done && code == 0);
        /* one bring-up, with the software decoder chosen */
        CHECK_EQ_I(g_opens, 1);
        CHECK(strncmp(g_last_choice, "software", 8) == 0);
        marvin_control_info_t ci = { .size = sizeof(ci) };
        CHECK(marvin_get_control(s, MARVIN_CTL_DECODER, &ci) == MARVIN_OK && ci.value == 1);
        marvin_close(s);
        remove("dec_script.avi");
        printf("OK: script: --decoder software applied before the first bring-up\n");
    }

    /* 2. the choice while READY: PREPARING at once, a capture waits for READY */
    {
        g_opens = 0;
        marvin_session_t *s = NULL;
        marvin_status_snapshot_t snap;
        CHECK(marvin_open(dump, &s) == MARVIN_OK);
        CHECK(marvin_set_input(s, MARVIN_INPUT_COMPOSITE) == MARVIN_OK);
        CHECK(wait_state_log(s, MARVIN_STATE_READY, 5000, &snap) == MARVIN_STATE_READY);
        CHECK_EQ_I(g_opens, 1);
        CHECK(strncmp(g_last_choice, "hardware", 8) == 0);

        CHECK(marvin_set_control(s, MARVIN_CTL_DECODER, 1) == MARVIN_OK);
        memset(&snap, 0, sizeof(snap));
        snap.size = sizeof(snap);
        marvin_get_status(s, &snap);
        CHECK_EQ_I(snap.state, MARVIN_STATE_PREPARING);
        marvin_capture_opts_t o;
        capture_opts(&o, "dec_api");
        CHECK(marvin_capture_start(s, &o, 1) == MARVIN_ERR_STATE);  /* not on the image that runs now */
        CHECK(wait_state_log(s, MARVIN_STATE_READY, 10000, &snap) == MARVIN_STATE_READY);
        drain_log();
        CHECK_EQ_I(g_opens, 2);
        CHECK(strncmp(g_last_choice, "software", 8) == 0);

        /* the same choice again: nothing to do */
        CHECK(marvin_set_control(s, MARVIN_CTL_DECODER, 1) == MARVIN_OK);
        marvin_get_status(s, &snap);
        CHECK_EQ_I(snap.state, MARVIN_STATE_READY);

        CHECK(marvin_capture_start(s, &o, 1) == MARVIN_OK);
        CHECK(wait_state_log(s, MARVIN_STATE_CAPTURING, 5000, &snap) == MARVIN_STATE_CAPTURING);
        CHECK(marvin_set_control(s, MARVIN_CTL_DECODER, 0) == MARVIN_ERR_STATE);  /* not during a capture */
        marvin_control_info_t ci = { .size = sizeof(ci) };
        CHECK(marvin_get_control(s, MARVIN_CTL_DECODER, &ci) == MARVIN_OK && ci.value == 1 && !ci.enabled);
        marvin_test_sleep_ms(100);
        CHECK(marvin_capture_stop(s) == MARVIN_OK);
        CHECK(wait_state_log(s, MARVIN_STATE_READY, 10000, &snap) == MARVIN_STATE_READY);
        CHECK_EQ_I(g_opens, 2);
        printf("OK: the choice while READY: PREPARING at once, the capture refused until READY\n");

        /* 3. a capture start and a change back to back: never a capture with the other choice */
        for (int round = 0; round < 4; round++) {
            CHECK(marvin_get_control(s, MARVIN_CTL_DECODER, &ci) == MARVIN_OK);
            int from = ci.value, to = !from;
            int opens0 = g_opens;
            CHECK(marvin_capture_start(s, &o, 1) == MARVIN_OK);
            marvin_status_t r = marvin_set_control(s, MARVIN_CTL_DECODER, to);
            CHECK(r == MARVIN_OK || r == MARVIN_ERR_STATE);
            CHECK(wait_state_log(s, MARVIN_STATE_CAPTURING, 15000, &snap) == MARVIN_STATE_CAPTURING);
            drain_log();
            if (r == MARVIN_OK) {
                /* the capture waited for the bring-up with the new choice */
                CHECK_EQ_I(g_opens, opens0 + 1);
                CHECK(strncmp(g_last_choice, to ? "software" : "hardware", 8) == 0);
            } else {
                /* the capture had been taken: the choice stays */
                CHECK_EQ_I(g_opens, opens0);
                CHECK(marvin_get_control(s, MARVIN_CTL_DECODER, &ci) == MARVIN_OK && ci.value == from);
            }
            printf("round %d: change %s\n", round, r == MARVIN_OK ? "taken, the capture waited for it" : "refused");
            marvin_test_sleep_ms(50);
            CHECK(marvin_capture_stop(s) == MARVIN_OK);
            CHECK(wait_state_log(s, MARVIN_STATE_READY, 10000, &snap) == MARVIN_STATE_READY);
        }
        printf("OK: capture start + change back to back\n");
        marvin_close(s);
        remove("dec_api.avi");
    }

    remove(dump);
    printf("test_replay_analog_decoder: done\n");
    return 0;
}
