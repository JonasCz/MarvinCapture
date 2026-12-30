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
 * the replay device on the composite input. The analog source (marvin_asrc_anacap.c) replays it in
 * real time through marvin_anacap; the session's analog pipeline takes the slots: READY on the
 * input, a capture to an uncompressed AVI, the frame counters (frames with LONG lines patched
 * from the frame before count as frames with errors, nothing dropped), the analog counters and
 * the concealment API. DV on an analog dump is refused with the reason. A stream whose decoder
 * loses the vertical sync for a stretch: the frames written without sync are counted
 * (frames_unlocked, the status line and the summary say so) and the console gets a warning. The acap
 * dump has packets lost in transport and records dropped by the FPGA: counted, concealed, the file
 * is written whole (video and audio the same length at its end: marvin_av_level). An araw (raw
 * samples) dump goes through the real software decoder the same way, with lost records. */

#include "replay_test_util.h"

#include "anacap_synth.h"

#include <sys/stat.h>

static long long file_size_of(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 ? (long long)st.st_size : -1;
}

/* the AVI's video frames and audio samples (the strh dwLength of its two streams) */
static int avi_lengths(const char *path, uint64_t *frames, uint64_t *samples)
{
    static uint8_t h[65536];
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    size_t n = fread(h, 1, sizeof(h), f);
    fclose(f);
    int got = 0;
    for (size_t i = 0; i + 8 + 40 < n; i++) {
        if (memcmp(h + i, "strh", 4) != 0)
            continue;
        const uint8_t *d = h + i + 8;
        uint32_t len = (uint32_t)(d[32] | d[33] << 8 | d[34] << 16 | (uint32_t)d[35] << 24);
        if (!memcmp(d, "vids", 4)) {
            *frames = len;
            got |= 1;
        } else if (!memcmp(d, "auds", 4)) {
            *samples = len;
            got |= 2;
        }
    }
    return got == 3 ? 0 : -1;
}

/* the AVI's picture size (the video stream's BITMAPINFOHEADER) */
static int avi_size(const char *path, int *w, int *h)
{
    static uint8_t b[65536];
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    size_t n = fread(b, 1, sizeof(b), f);
    fclose(f);
    for (size_t i = 0; i + 20 < n; i++)
        if (!memcmp(b + i, "strf", 4)) {   /* the first: the video's */
            const uint8_t *d = b + i + 12;
            *w = d[0] | d[1] << 8;
            *h = d[4] | d[5] << 8;
            return 0;
        }
    return -1;
}

/* a finished file ends with both streams the same length: the audio within half a frame of the
 * video (marvin_av_level: the shorter is padded; the remainder under half a frame stays) */
static void check_av_level(const char *path, unsigned long long min_frames)
{
    uint64_t fr = 0, sm = 0;
    CHECK(avi_lengths(path, &fr, &sm) == 0);
    long long diff = (long long)sm - (long long)(fr * 1920);
    printf("%s: %llu frames, %llu audio samples (%+lld against the video)\n", path, (unsigned long long)fr,
           (unsigned long long)sm, diff);
    CHECK(fr >= min_frames);
    CHECK(diff > -960 && diff < 960);
}

/* whole frames (MARVIN_CTL_SW_FULL_FRAME) on the open araw replay: refused while capturing, the source
 * restarts at the other size, the preview keeps the picture's shape, the file has that size */
static void full_frame_part(marvin_session_t *s)
{
    marvin_status_snapshot_t snap;
    CHECK(marvin_set_control(s, MARVIN_CTL_SW_FULL_FRAME, 1) == MARVIN_OK);
    marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 10000, &snap);
    CHECK(snap.state == MARVIN_STATE_READY);
    marvin_capture_opts_t o;
    marvin_capture_opts_defaults(&o);
    strncpy(o.path, "analog_replay_full", sizeof(o.path) - 1);
    o.format_analog = MARVIN_FMT_ANALOG_AVI;
    remove("analog_replay_full.avi");
    CHECK(marvin_capture_start(s, &o, 1) == MARVIN_OK);
    marvin_test_wait_state(s, MARVIN_STATE_CAPTURING, MARVIN_STATE_ERROR, 10000, &snap);
    for (int t = 0; t < 4000 && snap.frames < 20; t++) {
        marvin_test_sleep_ms(5);
        marvin_get_status(s, &snap);
    }
    CHECK(snap.frames >= 20);
    CHECK(snap.width == 864 && snap.height == 628);
    CHECK(marvin_set_control(s, MARVIN_CTL_SW_FULL_FRAME, 0) == MARVIN_ERR_STATE);
    marvin_frame_t f;
    memset(&f, 0, sizeof(f));
    f.size = sizeof(f);
    int have = marvin_preview_lock(s, &f) == MARVIN_OK;
    CHECK(have);
    if (have) {
        double dar = f.dar_num / (double)f.dar_den, want = 4.0 / 3.0 * (864.0 / 720.0) * (576.0 / 628.0);
        CHECK(f.width == 864 && f.height == 628 && dar > want - 0.001 && dar < want + 0.001);
        marvin_preview_unlock(s);
    }
    CHECK(marvin_capture_stop(s) == MARVIN_OK);
    marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 10000, &snap);
    int w = 0, h = 0;
    CHECK(avi_size("analog_replay_full.avi", &w, &h) == 0);
    printf("whole frames: %d x %d\n", w, h);
    CHECK(w == 864 && h == 628);
    check_av_level("analog_replay_full.avi", 20);
    remove("analog_replay_full.avi");
}

/* the analog counters start again with each pass of a looping dump: the most each reached while
 * polled (they only grow within a pass) */
static void stats_peak(marvin_analog_stats_t *peak, const marvin_analog_stats_t *now)
{
#define PK(f) if (now->f > peak->f) peak->f = now->f
    PK(slots); PK(slots_damaged); PK(slots_repeated); PK(slots_black); PK(lines_missing);
    PK(audio_fill); PK(audio_gaps); PK(packets_lost); PK(fpga_dropped_records);
#undef PK
}

static void count_packet(void *user, unsigned ep, const uint8_t *pkt, unsigned len, uint64_t now_ms)
{
    (void)pkt;
    (void)len;
    (void)now_ms;
    *(uint64_t *)user += ep != MARVIN_AJOIN_EP_AUDIO;  /* the video's */
}

/* USB packets in one frame of a stream, to place losses by frame */
static uint64_t packets_per_frame(int raw)
{
    uint64_t n = 0;
    asyn_t p;
    asyn_init(&p, 0, raw);
    p.decimated = raw;
    p.on_packet = count_packet;
    p.user = &n;
    asyn_start(&p);
    asyn_run(&p, (int64_t)(10 * 625 * 864));
    asyn_pad(&p);
    return n / 10;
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
        s.fl[s.nfl++] = (asyn_ev_t){ l0 + 100, 0, MARVIN_ACAP_LINE_LONG };
        s.fl[s.nfl++] = (asyn_ev_t){ l0 + 101, 0, MARVIN_ACAP_LINE_LONG };
    }
    /* a second kind of fault, 12 frames later each (the capture is 2.5 s of the 3.6 s loop: it sees
     * at least two): packets lost in transport (a few lines gone), audio packets lost on their own way
     * (30 samples: the picture is not touched), and a record dropped by the FPGA */
    uint64_t ppf = packets_per_frame(0);
    for (int fr = 32; fr <= 82; fr += 25) {
        s.lose_pkt[s.nlose++] = ppf * (uint64_t)fr + ppf / 2;
        s.lose_pkt[s.nlose++] = ppf * (uint64_t)fr + ppf / 2 + 1;
        s.lose_aud[s.nlose_aud++] = 128u * (uint64_t)fr + 64;   /* 128 packets of 15 samples a frame */
        s.lose_aud[s.nlose_aud++] = 128u * (uint64_t)fr + 65;
        s.rd[s.nrd++] = 25 + 625 * (int64_t)(fr + 3) + 300;
    }
    asyn_start(&s);
    asyn_run(&s, (int64_t)(90.2 * 625 * 864));   /* 3.6 s */
    asyn_pad(&s);
    fclose(f);
}

/* a stream whose V periods are 10 lines too long for 16 frames (the decoder taken as vertically
 * unlocked: marvin_acap.h lock_min..max), looping like the other one */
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

/* an araw dump (composite: decimated, coded by the reference encoder as the image does): 2.4 s with
 * raw records dropped by the FPGA and packets lost in transport */
static void write_dump_araw(const char *path)
{
    FILE *f = fopen(path, "wb");
    CHECK(f != NULL);
    asyn_t s;
    asyn_init(&s, 0, 1);
    s.decimated = 1;
    s.coded = 1;
    s.med = 1;
    s.on_packet = asyn_dump_packet;
    s.user = f;
    uint64_t ppf = packets_per_frame(1);
    for (int fr = 7; fr <= 58; fr += 13)   /* half a second apart: any 1.4 s of it holds some */
    {
        s.lose_pkt[s.nlose++] = ppf * (uint64_t)fr + ppf / 3;
        s.lose_aud[s.nlose_aud++] = 128u * (uint64_t)fr + 40;
    }
    int64_t rpf = (int64_t)625 * 864 / s.raw_pairs;   /* raw records a frame */
    for (int fr = 8; fr <= 50; fr += 14)
        for (int i = 0; i < 3; i++)
            s.rd[s.nrd++] = rpf * fr + 100 + i;
    asyn_start(&s);
    asyn_run(&s, (int64_t)(60.2 * 625 * 864));   /* 2.4 s */
    asyn_pad(&s);
    fclose(f);
}

/* the process-wide log lines queued so far that contain `what` (NULL: just drain) */
static int count_log_lines(const char *what)
{
    int n = 0;
    marvin_event_t ev;
    for (;;) {
        memset(&ev, 0, sizeof(ev));
        ev.size = sizeof(ev);
        if (!marvin_poll_event(NULL, &ev))
            break;
        if (what && ev.kind == MARVIN_EVT_LOG && strstr(ev.text, what))
            n++;
    }
    return n;
}

int main(void)
{
    const char *dump = "analog_replay_acap.bin";
    write_dump(dump);

    char why[256];
    CHECK(marvin_input_available(MARVIN_INPUT_SVIDEO, why, sizeof(why)) == 1);
    CHECK(marvin_input_available(MARVIN_INPUT_COMPOSITE, why, sizeof(why)) == 1);

    marvin_session_t *s = NULL;
    CHECK(marvin_open(dump, &s) == MARVIN_OK);

    marvin_status_snapshot_t snap;
    CHECK(marvin_set_input(s, MARVIN_INPUT_COMPOSITE) == MARVIN_OK);
    marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 5000, &snap);
    CHECK(snap.state == MARVIN_STATE_READY);
    CHECK(snap.input == MARVIN_INPUT_COMPOSITE);

    /* the concealment policy: the defaults, then set and read back */
    marvin_analog_conceal_t cp;
    memset(&cp, 0, sizeof(cp));
    cp.size = sizeof(cp);
    CHECK(marvin_get_analog_conceal(s, &cp) == MARVIN_OK);
    CHECK(cp.heavy_percent == 50 && cp.light == MARVIN_CONCEAL_PATCH && cp.heavy == MARVIN_CONCEAL_REPEAT &&
          cp.missing == MARVIN_CONCEAL_REPEAT && cp.novideo == MARVIN_CONCEAL_BLACK && cp.unlocked == MARVIN_CONCEAL_PASS);
    /* the unlocked choice: a decoder option (live), the same value as the policy's */
    marvin_control_info_t ci;
    memset(&ci, 0, sizeof(ci));
    ci.size = sizeof(ci);
    CHECK(marvin_get_control(s, MARVIN_CTL_UNLOCKED, &ci) == MARVIN_OK && ci.value == 0 && ci.enabled);
    CHECK(marvin_set_control(s, MARVIN_CTL_UNLOCKED, 1) == MARVIN_OK);
    CHECK(marvin_get_analog_conceal(s, &cp) == MARVIN_OK && cp.unlocked == MARVIN_CONCEAL_REPEAT);
    /* black is no longer a choice: a caller that asks for it gets repeat */
    CHECK(marvin_set_control(s, MARVIN_CTL_UNLOCKED, 0) == MARVIN_OK);
    cp.unlocked = MARVIN_CONCEAL_BLACK;
    CHECK(marvin_set_analog_conceal(s, &cp) == MARVIN_OK);
    CHECK(marvin_get_control(s, MARVIN_CTL_UNLOCKED, &ci) == MARVIN_OK && ci.value == 1);
    CHECK(marvin_get_analog_conceal(s, &cp) == MARVIN_OK && cp.unlocked == MARVIN_CONCEAL_REPEAT);
    {
        /* a caller from before the field: its shorter struct is taken, the choice kept */
        marvin_analog_conceal_t old = cp;
        old.size = (uint32_t)offsetof(marvin_analog_conceal_t, unlocked);
        old.unlocked = (marvin_conceal_t)77;
        CHECK(marvin_set_analog_conceal(s, &old) == MARVIN_OK);
        CHECK(marvin_get_control(s, MARVIN_CTL_UNLOCKED, &ci) == MARVIN_OK && ci.value == 1);
    }
    CHECK(marvin_set_control(s, MARVIN_CTL_UNLOCKED, 0) == MARVIN_OK);
    cp.unlocked = MARVIN_CONCEAL_PASS;
    marvin_analog_conceal_t d;
    marvin_analog_conceal_defaults(&d);
    CHECK(d.heavy_percent == cp.heavy_percent && d.light == cp.light);
    cp.heavy_percent = 40;
    CHECK(marvin_set_analog_conceal(s, &cp) == MARVIN_OK);
    memset(&cp, 0, sizeof(cp));
    cp.size = sizeof(cp);
    CHECK(marvin_get_analog_conceal(s, &cp) == MARVIN_OK && cp.heavy_percent == 40);
    cp.light = (marvin_conceal_t)9;
    CHECK(marvin_set_analog_conceal(s, &cp) == MARVIN_ERR_ARG);
    /* the stream restarted for it: READY again */
    marvin_test_sleep_ms(300);
    marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 5000, &snap);
    CHECK(snap.state == MARVIN_STATE_READY);

    /* a capture of ~2.5 s (the dump loops at its end) */
    const char *out = "analog_replay_out";
    char out_avi[64];
    snprintf(out_avi, sizeof(out_avi), "%s.avi", out);
    remove(out_avi);
    marvin_capture_opts_t opts;
    marvin_capture_opts_defaults(&opts);
    strncpy(opts.path, out, sizeof(opts.path) - 1);
    opts.format_analog = MARVIN_FMT_ANALOG_AVI;
    opts.start_deck = 0;
    /* the field rate is fixed once for the capture and freed once after it: the session's tick
     * rewrote it (an SAA7113 write + a log line) on every tick before (round 13: 40 lines / s) */
    marvin_set_log_level(0);
    count_log_lines(NULL);
    CHECK(marvin_capture_start(s, &opts, 1) == MARVIN_OK);
    marvin_test_wait_state(s, MARVIN_STATE_CAPTURING, MARVIN_STATE_ERROR, 5000, &snap);
    CHECK(snap.state == MARVIN_STATE_CAPTURING);
    int rate_lines = 0;
    marvin_analog_stats_t peak;
    memset(&peak, 0, sizeof(peak));
    /* until every loss counter asserted below has shown and 40 frames are in (the dump loops, the
     * replay is not paced: counted, not timed; 30 s at most, so a slow machine only takes longer),
     * the log queue drained as it fills */
    for (int t = 0; t < 6000; t++) {
        marvin_test_sleep_ms(5);
        rate_lines += count_log_lines("analog field rate");
        marvin_analog_stats_t now;
        memset(&now, 0, sizeof(now));
        now.size = sizeof(now);
        if (marvin_get_analog_stats(s, &now) == MARVIN_OK && now.valid)
            stats_peak(&peak, &now);
        marvin_get_status(s, &snap);
        if (snap.frames >= 40 && snap.frames_error >= 1 && peak.packets_lost >= 2 &&
            peak.fpga_dropped_records >= 1 && peak.audio_fill > 0 && peak.audio_gaps >= 1 &&
            peak.lines_missing >= 1 && peak.slots_damaged + peak.slots_repeated >= 2)
            break;
    }
    CHECK(marvin_capture_stop(s) == MARVIN_OK);
    marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 10000, &snap);
    CHECK(snap.state == MARVIN_STATE_READY);
    marvin_test_sleep_ms(300);
    rate_lines += count_log_lines("analog field rate");
    marvin_set_log_level(1);
    printf("field rate log lines over the capture: %d\n", rate_lines);
    CHECK(rate_lines >= 1 && rate_lines <= 2);
    printf("frames %llu, with errors %llu, dropped %llu\n", (unsigned long long)snap.frames,
           (unsigned long long)snap.frames_error, (unsigned long long)snap.frames_dropped);
    CHECK(snap.frames >= 40);
    CHECK(snap.frames_dropped == 0);
    CHECK(snap.frames_error >= 1);   /* a frame with LONG lines, patched */
    CHECK(snap.width == 720 && snap.height == 576);

    marvin_analog_stats_t as;
    memset(&as, 0, sizeof(as));
    as.size = sizeof(as);
    /* live counters: they start again at 0 with every pass of the dump, until its first slots */
    for (int t = 0; t < 1000; t++) {
        CHECK(marvin_get_analog_stats(s, &as) == MARVIN_OK);
        if (as.valid && as.slots > 0 && as.slots_good > 0)
            break;
        marvin_test_sleep_ms(5);
    }
    CHECK(as.valid && as.image == MARVIN_CAPTURE_IMAGE_ACAP);
    CHECK(as.slots > 0 && as.slots_good > 0);
    /* the losses: counted, the audio filled with silence to the sample (no slot short), the rows
     * concealed (the frames above are frames with errors, none dropped) */
    printf("lost %llu, fpga dropped %llu, fill %llu, gaps %llu, missing lines %llu, damaged %llu, repeated %llu\n",
           (unsigned long long)peak.packets_lost, (unsigned long long)peak.fpga_dropped_records,
           (unsigned long long)peak.audio_fill, (unsigned long long)peak.audio_gaps,
           (unsigned long long)peak.lines_missing, (unsigned long long)peak.slots_damaged,
           (unsigned long long)peak.slots_repeated);
    CHECK(peak.packets_lost >= 2 && peak.fpga_dropped_records >= 1);
    CHECK(peak.audio_fill > 0 && peak.audio_gaps >= 1);
    CHECK(peak.lines_missing >= 1 && peak.slots_damaged + peak.slots_repeated >= 2);
    CHECK(peak.slots_black == 0);
    CHECK(as.slots_unlocked == 0 && as.unlocks == 0 && as.fields_vcut == 0 && as.fields_dead == 0);

    /* the decoder choice set right before a capture start (the CLI's -i svideo --decoder software
     * --capture): the other image comes up first, then the capture (it started on the old one and
     * the choice was lost, 2026-12-20 on the 500) */
    marvin_set_log_level(0);
    count_log_lines(NULL);
    marvin_capture_opts_t opts2 = opts;
    strncpy(opts2.path, "analog_replay_sw", sizeof(opts2.path) - 1);
    remove("analog_replay_sw.avi");
    CHECK(marvin_set_control(s, MARVIN_CTL_DECODER, 1) == MARVIN_OK);
    /* the switch shows at once: no capture until the other image is READY */
    CHECK(marvin_capture_start(s, &opts2, 1) == MARVIN_ERR_STATE);
    marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 10000, &snap);
    CHECK(snap.state == MARVIN_STATE_READY);
    CHECK(marvin_capture_start(s, &opts2, 1) == MARVIN_OK);
    marvin_test_wait_state(s, MARVIN_STATE_CAPTURING, MARVIN_STATE_ERROR, 10000, &snap);
    int switches = count_log_lines("switching to the software decoder");
    printf("decoder switches before the capture: %d (state %d)\n", switches, (int)snap.state);
    CHECK(snap.state == MARVIN_STATE_CAPTURING);
    CHECK(switches == 1);
    CHECK(marvin_capture_stop(s) == MARVIN_OK);
    marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 10000, &snap);
    marvin_set_log_level(1);
    remove("analog_replay_sw.avi");

    marvin_close(s);
    /* the file: ~60 frames of 720 x 576 YUY2 */
    long long sz = file_size_of(out_avi);
    printf("%s: %lld bytes\n", out_avi, sz);
    CHECK(sz > 40LL * 720 * 576 * 2);
    check_av_level(out_avi, 40);
    remove(out_avi);

    /* DV on an analog dump: refused with the reason */
    CHECK(marvin_open(dump, &s) == MARVIN_OK);
    CHECK(marvin_set_input(s, MARVIN_INPUT_DV) == MARVIN_OK);
    marvin_test_wait_state(s, MARVIN_STATE_ERROR, MARVIN_STATE_READY, 5000, &snap);
    CHECK(snap.state == MARVIN_STATE_ERROR);
    printf("DV on the dump: %s\n", snap.error_text);
    marvin_close(s);

    /* the CLI's "-i composite --decoder software --capture": the decoder choice reaches the session
     * before the input comes up, so the input opens on it at once, no switch afterwards (before, the
     * runner brought the input up on the hardware decoder and set the choice only after it) */
    {
        CHECK(marvin_open(dump, &s) == MARVIN_OK);
        marvin_set_log_level(0);
        count_log_lines(NULL);
        const char *argv2[] = { "-i", "composite", "--decoder", "software", "--overwrite", "--capture",
                                "analog_replay_scr", "--wait", "captured=00:00:01" };
        marvin_script_t *sc = NULL;
        char err[256] = "";
        if (marvin_script_parse(9, argv2, &sc, err, sizeof(err)) != MARVIN_OK)
            printf("parse: %s\n", err);
        CHECK(sc != NULL);
        CHECK(marvin_script_run(s, sc) == MARVIN_OK);
        marvin_script_free(sc);
        int done = 0, code = -1, sw_lines = 0;
        for (int t = 0; t < 1500 && !done; t++) {
            marvin_event_t ev;
            memset(&ev, 0, sizeof(ev));
            ev.size = sizeof(ev);
            while (marvin_poll_event(s, &ev)) {
                if (ev.kind == MARVIN_EVT_DONE) {
                    done = 1;
                    code = (int)ev.a;
                }
                memset(&ev, 0, sizeof(ev));
                ev.size = sizeof(ev);
            }
            sw_lines += count_log_lines("switching to the software decoder");
            marvin_test_sleep_ms(20);
        }
        sw_lines += count_log_lines("switching to the software decoder");
        marvin_set_log_level(1);
        printf("script with --decoder software: done %d, code %d, decoder switches %d\n", done, code, sw_lines);
        CHECK(done && code == 0);
        CHECK(sw_lines == 0);
        marvin_close(s);
        remove("analog_replay_scr.avi");
    }
    remove(dump);

    /* the decoder unlocked for a stretch: the frames are written as the decoder made them (the
     * default), counted, and said */
    {
        const char *ud = "analog_replay_unl.bin";
        write_dump_unlocked(ud);
        CHECK(marvin_open(ud, &s) == MARVIN_OK);
        CHECK(marvin_set_input(s, MARVIN_INPUT_COMPOSITE) == MARVIN_OK);
        marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 5000, &snap);
        CHECK(snap.state == MARVIN_STATE_READY);
        marvin_capture_opts_t uo;
        marvin_capture_opts_defaults(&uo);
        strncpy(uo.path, "analog_replay_unl", sizeof(uo.path) - 1);
        uo.format_analog = MARVIN_FMT_ANALOG_AVI;
        remove("analog_replay_unl.avi");
        count_log_lines(NULL);
        CHECK(marvin_capture_start(s, &uo, 1) == MARVIN_OK);
        marvin_test_wait_state(s, MARVIN_STATE_CAPTURING, MARVIN_STATE_ERROR, 5000, &snap);
        CHECK(snap.state == MARVIN_STATE_CAPTURING);
        int warns = 0, seen_line = 0;
        char line[512];
        /* until a whole stretch (16 frames) is in, said and shown (the dump loops every 3.6 s; 30 s
         * at most: counted, not timed, so a slow machine only takes longer) */
        for (int t = 0; t < 1500 && !(snap.frames_unlocked >= 16 && warns >= 1 && seen_line); t++) {
            marvin_test_sleep_ms(20);
            marvin_event_t ev;
            for (;;) {
                memset(&ev, 0, sizeof(ev));
                ev.size = sizeof(ev);
                if (!marvin_poll_event(NULL, &ev))
                    break;
                if (ev.kind == MARVIN_EVT_LOG && ev.a >= 2 && strstr(ev.text, "vertical sync"))
                    warns++;
            }
            marvin_get_status(s, &snap);
            marvin_format_status_line(&snap, line, sizeof(line));
            if (strstr(line, "no sync ") && !seen_line) {
                seen_line = 1;
                printf("status: %s\n", line);
            }
        }
        CHECK(marvin_capture_stop(s) == MARVIN_OK);
        marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 10000, &snap);
        marvin_status_snapshot_t es;
        memset(&es, 0, sizeof(es));
        es.size = sizeof(es);
        CHECK(marvin_get_capture_end_status(s, &es) == MARVIN_OK);
        marvin_format_capture_summary(&es, line, sizeof(line));
        printf("%s; warnings %d\n", line, warns);
        CHECK(es.frames_unlocked >= 16 && es.frames_unlocked < es.frames);
        /* written as the decoder made them (PASS), not dropped: the drops are the few frames the
         * longer fields pushed off the grid */
        CHECK(es.frames_dropped * 4 < es.frames_unlocked);
        CHECK(strstr(line, ", without sync ") != NULL);
        CHECK(seen_line);
        CHECK(warns >= 1);
        marvin_close(s);
        check_av_level("analog_replay_unl.avi", 40);
        remove("analog_replay_unl.avi");
        remove(ud);
    }

    /* an araw dump through the real software decoder: records dropped / packets lost are counted, the
     * frames come out (decoder frames in the slots), the file ends level */
    {
        const char *ad = "analog_replay_araw.bin";
        write_dump_araw(ad);
        CHECK(marvin_open(ad, &s) == MARVIN_OK);
        CHECK(marvin_set_input(s, MARVIN_INPUT_COMPOSITE) == MARVIN_OK);
        marvin_control_info_t di;
        memset(&di, 0, sizeof(di));
        di.size = sizeof(di);
        CHECK(marvin_get_control(s, MARVIN_CTL_DECODER, &di) == MARVIN_OK);
        int ran = 0;
        if (di.enabled) {
            CHECK(marvin_set_control(s, MARVIN_CTL_DECODER, 1) == MARVIN_OK);
            marvin_test_sleep_ms(200);
            marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 10000, &snap);
            if (snap.state == MARVIN_STATE_ERROR && strstr(snap.error_text, "not installed"))
                printf("no software decoder library (%s): the araw part is skipped\n", snap.error_text);
            else
                ran = 1;
        }
        if (ran) {
            CHECK(snap.state == MARVIN_STATE_READY);
            marvin_capture_opts_t ao;
            marvin_capture_opts_defaults(&ao);
            strncpy(ao.path, "analog_replay_araw", sizeof(ao.path) - 1);
            ao.format_analog = MARVIN_FMT_ANALOG_AVI;
            remove("analog_replay_araw.avi");
            CHECK(marvin_capture_start(s, &ao, 1) == MARVIN_OK);
            marvin_test_wait_state(s, MARVIN_STATE_CAPTURING, MARVIN_STATE_ERROR, 10000, &snap);
            CHECK(snap.state == MARVIN_STATE_CAPTURING);
            marvin_analog_stats_t pk;
            memset(&pk, 0, sizeof(pk));
            marvin_analog_stats_t last;
            memset(&last, 0, sizeof(last));
            /* until everything asserted below has shown (30 s at most: counted, not timed) */
            for (int t = 0; t < 6000; t++) {
                marvin_test_sleep_ms(5);
                marvin_analog_stats_t now;
                memset(&now, 0, sizeof(now));
                now.size = sizeof(now);
                if (marvin_get_analog_stats(s, &now) == MARVIN_OK && now.valid) {
                    stats_peak(&pk, &now);
                    if (now.raw_lost > pk.raw_lost)
                        pk.raw_lost = now.raw_lost;
                    if (now.dec_frames > pk.dec_frames)
                        pk.dec_frames = now.dec_frames;
                    last = now;
                }
                marvin_get_status(s, &snap);
                if (last.image == MARVIN_CAPTURE_IMAGE_ARAW && pk.dec_frames >= 20 && pk.packets_lost >= 1 &&
                    pk.fpga_dropped_records >= 3 && pk.raw_lost >= 3 && pk.audio_fill > 0 && snap.frames >= 20)
                    break;
            }
            CHECK(marvin_capture_stop(s) == MARVIN_OK);
            marvin_test_wait_state(s, MARVIN_STATE_READY, MARVIN_STATE_ERROR, 10000, &snap);
            printf("araw: image %d, decoder frames %llu, raw records lost %llu, packets lost %llu, fpga dropped %llu, "
                   "fill %llu; frames %llu, with errors %llu, dropped %llu\n", last.image,
                   (unsigned long long)pk.dec_frames, (unsigned long long)pk.raw_lost,
                   (unsigned long long)pk.packets_lost, (unsigned long long)pk.fpga_dropped_records,
                   (unsigned long long)pk.audio_fill, (unsigned long long)snap.frames,
                   (unsigned long long)snap.frames_error, (unsigned long long)snap.frames_dropped);
            CHECK(last.image == MARVIN_CAPTURE_IMAGE_ARAW);
            CHECK(pk.dec_frames >= 20);
            CHECK(pk.packets_lost >= 1 && pk.fpga_dropped_records >= 3 && pk.raw_lost >= 3);
            CHECK(pk.audio_fill > 0);
            CHECK(snap.frames >= 20);
            full_frame_part(s);
        }
        marvin_close(s);
        if (ran)
            check_av_level("analog_replay_araw.avi", 20);
        remove("analog_replay_araw.avi");
        remove(ad);
    }
    printf("test_replay_analog: done\n");
    return 0;
}
