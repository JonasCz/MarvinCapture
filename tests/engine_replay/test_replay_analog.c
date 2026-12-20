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

/* Analog capture through the whole session, without a unit: a synthetic acap stream
 * (tests/engine/anacap_synth.h, written as a MarvinFpgaTool fw-acap-capture --raw dump) opened as
 * the replay device on the composite input. The analog source (pin_asrc_anacap.c) replays it in
 * real time through pin_anacap; the session's analog pipeline takes the slots: READY on the
 * input, a capture to an uncompressed AVI, the frame counters (frames with LONG lines patched
 * from the frame before count as frames with errors, nothing dropped), the analog counters and
 * the concealment API. DV on an analog dump is refused with the reason. A stream whose decoder
 * loses the vertical sync for a stretch: the frames written without sync are counted
 * (frames_unlocked, the status line and the summary say so) and the console gets a warning. */

#include "replay_test_util.h"

#include "anacap_synth.h"

#include <sys/stat.h>

static long long file_size_of(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 ? (long long)st.st_size : -1;
}

static void write_dump(const char *path)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    asyn_t s;
    asyn_init(&s, 0, 0);
    s.on_packet = asyn_dump_packet;
    s.user = f;
    /* two LONG lines in frames 20, 45 and 70 (well under half the rows: patched) */
    for (int fr = 20; fr <= 70; fr += 25) {
        int64_t l0 = 25 + 625 * (int64_t)fr;
        s.fl[s.nfl++] = (asyn_ev_t){ l0 + 100, 0, PIN_ACAP_LINE_LONG };
        s.fl[s.nfl++] = (asyn_ev_t){ l0 + 101, 0, PIN_ACAP_LINE_LONG };
    }
    asyn_start(&s);
    asyn_run(&s, (int64_t)(90.2 * 625 * 864));   /* 3.6 s */
    asyn_pad(&s);
    fclose(f);
}

/* a stream whose V periods are 10 lines too long for 16 frames (the decoder taken as vertically
 * unlocked: pin_acap.h lock_min..max), looping like the other one */
static void write_dump_unlocked(const char *path)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    asyn_t s;
    asyn_init(&s, 0, 0);
    s.on_packet = asyn_dump_packet;
    s.user = f;
    /* generator lines of frame 0's field starts (F changes; the stream starts before frame 0) */
    int64_t g0 = ((int64_t)s.fchg[s.g.first_f] - (int64_t)s.start_line + s.lpf) % s.lpf;
    int64_t g1 = g0 + ((int64_t)s.fchg[1 - s.g.first_f] - (int64_t)s.fchg[s.g.first_f] + s.lpf) % s.lpf;
    int64_t add = 0;
    for (int fr = 30; fr < 46; fr++)
        for (int half = 0; half < 2; half++) {   /* both fields of the frame, each 10 lines longer */
            s.xl[s.nxl++] = (asyn_ev_t){ (half ? g1 : g0) + s.lpf * (int64_t)fr + add, 10, 0 };
            add += 10;
        }
    asyn_start(&s);
    asyn_run(&s, (int64_t)(90.2 * 625 * 864) + add * 864);   /* 3.6 s */
    asyn_pad(&s);
    fclose(f);
}

/* the process-wide log lines queued so far that contain `what` (NULL: just drain) */
static int count_log_lines(const char *what)
{
    int n = 0;
    pin_event_t ev;
    for (;;) {
        memset(&ev, 0, sizeof(ev));
        ev.size = sizeof(ev);
        if (!pin_poll_event(NULL, &ev))
            break;
        if (what && ev.kind == PIN_EVT_LOG && strstr(ev.text, what))
            n++;
    }
    return n;
}

int main(void)
{
    const char *dump = "analog_replay_acap.bin";
    write_dump(dump);

    char why[256];
    CHECK(pin_input_available(PIN_INPUT_SVIDEO, why, sizeof(why)) == 1);
    CHECK(pin_input_available(PIN_INPUT_COMPOSITE, why, sizeof(why)) == 1);

    pin_session_t *s = NULL;
    CHECK(pin_open(dump, &s) == PIN_OK);

    pin_status_snapshot_t snap;
    CHECK(pin_set_input(s, PIN_INPUT_COMPOSITE) == PIN_OK);
    pin_test_wait_state(s, PIN_STATE_READY, PIN_STATE_ERROR, 5000, &snap);
    CHECK(snap.state == PIN_STATE_READY);
    CHECK(snap.input == PIN_INPUT_COMPOSITE);

    /* the concealment policy: the defaults, then set and read back */
    pin_analog_conceal_t cp;
    memset(&cp, 0, sizeof(cp));
    cp.size = sizeof(cp);
    CHECK(pin_get_analog_conceal(s, &cp) == PIN_OK);
    CHECK(cp.heavy_percent == 50 && cp.light == PIN_CONCEAL_PATCH && cp.heavy == PIN_CONCEAL_REPEAT &&
          cp.missing == PIN_CONCEAL_REPEAT && cp.novideo == PIN_CONCEAL_BLACK && cp.unlocked == PIN_CONCEAL_PASS);
    /* the unlocked choice: a decoder option (live), the same value as the policy's */
    pin_control_info_t ci;
    memset(&ci, 0, sizeof(ci));
    ci.size = sizeof(ci);
    CHECK(pin_get_control(s, PIN_CTL_UNLOCKED, &ci) == PIN_OK && ci.value == 0 && ci.enabled);
    CHECK(pin_set_control(s, PIN_CTL_UNLOCKED, 2) == PIN_OK);
    CHECK(pin_get_analog_conceal(s, &cp) == PIN_OK && cp.unlocked == PIN_CONCEAL_REPEAT);
    cp.unlocked = PIN_CONCEAL_BLACK;
    CHECK(pin_set_analog_conceal(s, &cp) == PIN_OK);
    CHECK(pin_get_control(s, PIN_CTL_UNLOCKED, &ci) == PIN_OK && ci.value == 1);
    {
        /* a caller from before the field: its shorter struct is taken, the choice kept */
        pin_analog_conceal_t old = cp;
        old.size = (uint32_t)offsetof(pin_analog_conceal_t, unlocked);
        old.unlocked = (pin_conceal_t)77;
        CHECK(pin_set_analog_conceal(s, &old) == PIN_OK);
        CHECK(pin_get_control(s, PIN_CTL_UNLOCKED, &ci) == PIN_OK && ci.value == 1);
    }
    CHECK(pin_set_control(s, PIN_CTL_UNLOCKED, 0) == PIN_OK);
    cp.unlocked = PIN_CONCEAL_PASS;
    pin_analog_conceal_t d;
    pin_analog_conceal_defaults(&d);
    CHECK(d.heavy_percent == cp.heavy_percent && d.light == cp.light);
    cp.heavy_percent = 40;
    CHECK(pin_set_analog_conceal(s, &cp) == PIN_OK);
    memset(&cp, 0, sizeof(cp));
    cp.size = sizeof(cp);
    CHECK(pin_get_analog_conceal(s, &cp) == PIN_OK && cp.heavy_percent == 40);
    cp.light = (pin_conceal_t)9;
    CHECK(pin_set_analog_conceal(s, &cp) == PIN_ERR_ARG);
    /* the stream restarted for it: READY again */
    pin_test_sleep_ms(300);
    pin_test_wait_state(s, PIN_STATE_READY, PIN_STATE_ERROR, 5000, &snap);
    CHECK(snap.state == PIN_STATE_READY);

    /* a capture of ~2.5 s (the dump loops at its end) */
    const char *out = "analog_replay_out";
    char out_avi[64];
    snprintf(out_avi, sizeof(out_avi), "%s.avi", out);
    remove(out_avi);
    pin_capture_opts_t opts;
    pin_capture_opts_defaults(&opts);
    strncpy(opts.path, out, sizeof(opts.path) - 1);
    opts.format_analog = PIN_FMT_ANALOG_AVI;
    opts.start_deck = 0;
    /* the field rate is fixed once for the capture and freed once after it: the session's tick
     * rewrote it (an SAA7113 write + a log line) on every tick before (round 13: 40 lines / s) */
    pin_set_log_level(0);
    count_log_lines(NULL);
    CHECK(pin_capture_start(s, &opts, 1) == PIN_OK);
    pin_test_wait_state(s, PIN_STATE_CAPTURING, PIN_STATE_ERROR, 5000, &snap);
    CHECK(snap.state == PIN_STATE_CAPTURING);
    int rate_lines = 0;
    for (int t = 0; t < 125; t++) {   /* 2.5 s, the log queue drained as it fills */
        pin_test_sleep_ms(20);
        rate_lines += count_log_lines("analog field rate");
    }
    CHECK(pin_capture_stop(s) == PIN_OK);
    pin_test_wait_state(s, PIN_STATE_READY, PIN_STATE_ERROR, 10000, &snap);
    CHECK(snap.state == PIN_STATE_READY);
    pin_test_sleep_ms(300);
    rate_lines += count_log_lines("analog field rate");
    pin_set_log_level(1);
    printf("field rate log lines over the capture: %d\n", rate_lines);
    CHECK(rate_lines >= 1 && rate_lines <= 2);
    printf("frames %llu, with errors %llu, dropped %llu\n", (unsigned long long)snap.frames,
           (unsigned long long)snap.frames_error, (unsigned long long)snap.frames_dropped);
    CHECK(snap.frames >= 40);
    CHECK(snap.frames_dropped == 0);
    CHECK(snap.frames_error >= 1);   /* a frame with LONG lines, patched */
    CHECK(snap.width == 720 && snap.height == 576);

    pin_analog_stats_t as;
    memset(&as, 0, sizeof(as));
    as.size = sizeof(as);
    CHECK(pin_get_analog_stats(s, &as) == PIN_OK);
    CHECK(as.valid && as.image == PIN_CAPTURE_IMAGE_ACAP);
    CHECK(as.slots > 0 && as.slots_good > 0);
    CHECK(as.packets_lost == 0 && as.audio_fill == 0);
    CHECK(as.slots_unlocked == 0 && as.unlocks == 0 && as.fields_vcut == 0 && as.fields_dead == 0);
    char line[512];
    pin_format_analog_stats(&as, line, sizeof(line));
    printf("%s\n", line);
    CHECK(strncmp(line, "acap: ", 6) == 0);

    /* the decoder choice set right before a capture start (the CLI's -i svideo --decoder software
     * --capture): the other image comes up first, then the capture (it started on the old one and
     * the choice was lost, 2026-12-20 on the 500) */
    pin_set_log_level(0);
    count_log_lines(NULL);
    pin_capture_opts_t opts2 = opts;
    strncpy(opts2.path, "analog_replay_sw", sizeof(opts2.path) - 1);
    remove("analog_replay_sw.avi");
    CHECK(pin_set_control(s, PIN_CTL_DECODER, 1) == PIN_OK);
    /* the switch shows at once: no capture until the other image is READY */
    CHECK(pin_capture_start(s, &opts2, 1) == PIN_ERR_STATE);
    pin_test_wait_state(s, PIN_STATE_READY, PIN_STATE_ERROR, 10000, &snap);
    CHECK(snap.state == PIN_STATE_READY);
    CHECK(pin_capture_start(s, &opts2, 1) == PIN_OK);
    pin_test_wait_state(s, PIN_STATE_CAPTURING, PIN_STATE_ERROR, 10000, &snap);
    int switches = count_log_lines("switching to the software decoder");
    printf("decoder switches before the capture: %d (state %d)\n", switches, (int)snap.state);
    CHECK(snap.state == PIN_STATE_CAPTURING);
    CHECK(switches == 1);
    CHECK(pin_capture_stop(s) == PIN_OK);
    pin_test_wait_state(s, PIN_STATE_READY, PIN_STATE_ERROR, 10000, &snap);
    pin_set_log_level(1);
    remove("analog_replay_sw.avi");

    pin_close(s);
    /* the file: ~60 frames of 720 x 576 YUY2 */
    long long sz = file_size_of(out_avi);
    printf("%s: %lld bytes\n", out_avi, sz);
    CHECK(sz > 40LL * 720 * 576 * 2);
    remove(out_avi);

    /* DV on an analog dump: refused with the reason */
    CHECK(pin_open(dump, &s) == PIN_OK);
    CHECK(pin_set_input(s, PIN_INPUT_DV) == PIN_OK);
    pin_test_wait_state(s, PIN_STATE_ERROR, PIN_STATE_READY, 5000, &snap);
    CHECK(snap.state == PIN_STATE_ERROR);
    printf("DV on the dump: %s\n", snap.error_text);
    pin_close(s);

    /* the CLI's "-i composite --decoder software --capture": the decoder choice reaches the session
     * before the input comes up, so the input opens on it at once, no switch afterwards (before, the
     * runner brought the input up on the hardware decoder and set the choice only after it) */
    {
        CHECK(pin_open(dump, &s) == PIN_OK);
        pin_set_log_level(0);
        count_log_lines(NULL);
        const char *argv2[] = { "-i", "composite", "--decoder", "software", "--overwrite", "--capture",
                                "analog_replay_scr", "--wait", "captured=00:00:01" };
        pin_script_t *sc = NULL;
        char err[256] = "";
        if (pin_script_parse(9, argv2, &sc, err, sizeof(err)) != PIN_OK)
            printf("parse: %s\n", err);
        CHECK(sc != NULL);
        CHECK(pin_script_run(s, sc) == PIN_OK);
        pin_script_free(sc);
        int done = 0, code = -1, sw_lines = 0;
        for (int t = 0; t < 1500 && !done; t++) {
            pin_event_t ev;
            memset(&ev, 0, sizeof(ev));
            ev.size = sizeof(ev);
            while (pin_poll_event(s, &ev)) {
                if (ev.kind == PIN_EVT_DONE) {
                    done = 1;
                    code = (int)ev.a;
                }
                memset(&ev, 0, sizeof(ev));
                ev.size = sizeof(ev);
            }
            sw_lines += count_log_lines("switching to the software decoder");
            pin_test_sleep_ms(20);
        }
        sw_lines += count_log_lines("switching to the software decoder");
        pin_set_log_level(1);
        printf("script with --decoder software: done %d, code %d, decoder switches %d\n", done, code, sw_lines);
        CHECK(done && code == 0);
        CHECK(sw_lines == 0);
        pin_close(s);
        remove("analog_replay_scr.avi");
    }
    remove(dump);

    /* the decoder unlocked for a stretch: the frames are written as the decoder made them (the
     * default), counted, and said */
    {
        const char *ud = "analog_replay_unl.bin";
        write_dump_unlocked(ud);
        CHECK(pin_open(ud, &s) == PIN_OK);
        CHECK(pin_set_input(s, PIN_INPUT_COMPOSITE) == PIN_OK);
        pin_test_wait_state(s, PIN_STATE_READY, PIN_STATE_ERROR, 5000, &snap);
        CHECK(snap.state == PIN_STATE_READY);
        pin_capture_opts_t uo;
        pin_capture_opts_defaults(&uo);
        strncpy(uo.path, "analog_replay_unl", sizeof(uo.path) - 1);
        uo.format_analog = PIN_FMT_ANALOG_AVI;
        remove("analog_replay_unl.avi");
        count_log_lines(NULL);
        CHECK(pin_capture_start(s, &uo, 1) == PIN_OK);
        pin_test_wait_state(s, PIN_STATE_CAPTURING, PIN_STATE_ERROR, 5000, &snap);
        CHECK(snap.state == PIN_STATE_CAPTURING);
        int warns = 0, seen_line = 0;
        char line[512];
        /* until a whole stretch (16 frames) is in, said and shown (the dump loops every 3.6 s; 30 s
         * at most: counted, not timed, so a slow machine only takes longer) */
        for (int t = 0; t < 1500 && !(snap.frames_unlocked >= 16 && warns >= 1 && seen_line); t++) {
            pin_test_sleep_ms(20);
            pin_event_t ev;
            for (;;) {
                memset(&ev, 0, sizeof(ev));
                ev.size = sizeof(ev);
                if (!pin_poll_event(NULL, &ev))
                    break;
                if (ev.kind == PIN_EVT_LOG && ev.a >= 2 && strstr(ev.text, "vertical sync"))
                    warns++;
            }
            pin_get_status(s, &snap);
            pin_format_status_line(&snap, line, sizeof(line));
            if (strstr(line, "no sync ") && !seen_line) {
                seen_line = 1;
                printf("status: %s\n", line);
            }
        }
        CHECK(pin_capture_stop(s) == PIN_OK);
        pin_test_wait_state(s, PIN_STATE_READY, PIN_STATE_ERROR, 10000, &snap);
        pin_status_snapshot_t es;
        memset(&es, 0, sizeof(es));
        es.size = sizeof(es);
        CHECK(pin_get_capture_end_status(s, &es) == PIN_OK);
        pin_format_capture_summary(&es, line, sizeof(line));
        printf("%s; warnings %d\n", line, warns);
        CHECK(es.frames_unlocked >= 16 && es.frames_unlocked < es.frames);
        /* written as the decoder made them (PASS), not dropped: the drops are the few frames the
         * longer fields pushed off the grid */
        CHECK(es.frames_dropped * 4 < es.frames_unlocked);
        CHECK(strstr(line, ", without sync ") != NULL);
        CHECK(seen_line);
        CHECK(warns >= 1);
        pin_close(s);
        remove("analog_replay_unl.avi");
        remove(ud);
    }
    printf("test_replay_analog: done\n");
    return 0;
}
