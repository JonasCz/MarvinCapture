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

/* marvin_usbtest_opts: MarvinUSBtest's times, rate lists and options, the steps they give, the stall
 * cover, the wait at a step's end, the check of what the generator made and the accounting into the result. */

#include "marvin_usbtest_opts.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c, msg)                                                         \
    do {                                                                      \
        if (!(c)) {                                                           \
            printf("FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, msg, #c);     \
            failures++;                                                       \
        }                                                                     \
    } while (0)

static void test_time_and_rates(void)
{
    unsigned ms = 0;
    CHECK(marvin_usbtest_parse_time("5", &ms) == 0 && ms == 5000, "bare seconds");
    CHECK(marvin_usbtest_parse_time("90s", &ms) == 0 && ms == 90000, "seconds");
    CHECK(marvin_usbtest_parse_time("2m", &ms) == 0 && ms == 120000, "minutes");
    CHECK(marvin_usbtest_parse_time("1.5h", &ms) == 0 && ms == 5400000, "hours");
    const char *bad[] = { "", "s", "-1", "0", "5x", "5ms", "1h30m", "900h", "nan", "inf", "0x5", "1e3", "1.2.3" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(marvin_usbtest_parse_time(bad[i], &ms) == -1, bad[i]);

    double r[4];
    CHECK(marvin_usbtest_parse_rates("23", r, 4) == 1 && r[0] == 23, "one rate");
    CHECK(marvin_usbtest_parse_rates("9,12.5,max,flat", r, 4) == 4 && r[1] == 12.5 && r[2] == 0 && r[3] == 0, "list");
    CHECK(marvin_usbtest_parse_rates("0", r, 4) == 1 && r[0] == 0, "0 is flat out");
    const char *badr[] = { "", ",", "9,", ",9", "-3", "49", "abc", "9;13", "9x", "1,2,3,4,5", "0.0",
                           "0x17", "1e1", "nan", "inf", " 9" };
    for (size_t i = 0; i < sizeof(badr) / sizeof(badr[0]); i++)
        CHECK(marvin_usbtest_parse_rates(badr[i], r, 4) == -1, badr[i]);
}

/* the arguments of one line, split at spaces */
static int parse(const char *line, marvin_usbtest_opts_t *o)
{
    static char buf[256];
    char *argv[24];
    int argc = 1;
    char err[200];
    argv[0] = "MarvinUSBtest";
    snprintf(buf, sizeof(buf), "%s", line);
    for (char *t = strtok(buf, " "); t && argc < 24; t = strtok(NULL, " "))
        argv[argc++] = t;
    int rc = marvin_usbtest_opts_parse(argc, argv, o, err, sizeof(err));
    CHECK(rc == 0 ? !err[0] : err[0], "an error text exactly on failure");
    return rc;
}

static void test_options(void)
{
    marvin_usbtest_opts_t o;
    CHECK(parse("", &o) == 0 && !o.nrates && !o.step_ms && !o.soak_ms && o.audio_hz == 48000 && !o.stall_ms &&
          o.route == MARVIN_USBTEST_ROUTE_AUTO && !o.json && !o.device, "defaults");
    CHECK(parse("--rate 9,23 --time 10s --burst --pattern switch --route direct --audio-rate 32000 -d usb:1-2", &o) == 0 &&
          o.nrates == 2 && o.step_ms == 10000 && o.burst && o.pattern == MARVIN_USBTEST_PAT_SWITCH &&
          o.route == MARVIN_USBTEST_ROUTE_DIRECT && o.audio_hz == 32000 && !strcmp(o.device, "usb:1-2"), "values");
    CHECK(parse("--soak 1h --no-audio --stall 300 --queue-ms 800 --transfer-bytes 4096 --i2c-load --json - "
                "--save-bad bad.bin --stop-on-error --debug --pattern 3", &o) == 0 &&
          o.soak_ms == 3600000 && o.no_audio && o.stall_ms == 300 && o.stall_every_ms == 1000 && o.queue_ms == 800 &&
          o.transfer_bytes == 4096 && o.i2c_load && !strcmp(o.json, "-") && !strcmp(o.save_bad, "bad.bin") &&
          o.stop_on_error && o.debug && o.pattern == 3, "the rest");
    CHECK(parse("--stall 500/2000", &o) == 0 && o.stall_ms == 500 && o.stall_every_ms == 2000, "stall period");
    CHECK(parse("--help --nonsense", &o) == 0 && o.help, "help ends the parse");
    const char *bad[] = { "--nonsense", "--rate", "--rate 60", "--time 0.1", "--soak 0", "--pattern 4",
                          "--pattern x", "--route usb", "--audio-rate 500", "--stall 0", "--stall 2000",
                          "--stall 500/400", "--stall 5/", "--queue-ms 5", "--transfer-bytes 1000",
                          "--soak 1m --time 5s", "--soak 1m --rate 9,13", "--no-audio --audio-rate 48000", "extra" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(parse(bad[i], &o) == -1, bad[i]);
}

static void test_plan(void)
{
    marvin_usbtest_opts_t o;
    marvin_usbtest_plan_t p[MARVIN_USBTEST_MAX_STEPS];
    parse("", &o);
    CHECK(marvin_usbtest_plan(&o, p) == 9, "the default steps");
    CHECK(p[0].wire_mbs == 9 && p[3].wire_mbs == 23 && p[8].wire_mbs == 0, "their rates");
    CHECK(p[0].duration_ms == 5000 && p[0].gen.audio && !p[0].gen.flat_out && !p[0].gen.burst, "defaults");
    CHECK(p[0].gen.data_len == marvin_usbtest_record_len(9) && p[0].gen.rate_a == marvin_usbtest_rate_word(9) &&
          p[0].gen.rate_b == p[0].gen.rate_a && p[0].gen.audio_period == 1000, "registers");
    CHECK(p[8].gen.flat_out && p[8].gen.data_len == MARVIN_USBTEST_DATA_MAX, "flat out");
    CHECK(!strcmp(p[3].stands_for, "acap coded, worst noise"), "what it stands for");

    parse("--rate 10,max --time 2s --burst --no-audio", &o);
    CHECK(marvin_usbtest_plan(&o, p) == 2 && p[0].duration_ms == 2000 && !p[0].gen.audio, "list");
    CHECK(p[0].gen.burst && p[0].gen.rate_a == marvin_usbtest_rate_word(15) && p[0].gen.rate_b == marvin_usbtest_rate_word(5) &&
          p[0].gen.records_a == 192 && p[0].gen.records_b == 64, "burst: 3:1 records, the rate on average");
    CHECK(!p[1].gen.burst && p[1].gen.flat_out, "no burst flat out");
    CHECK(!p[0].stands_for[0], "no default step at 10");

    parse("--soak 10m", &o);
    CHECK(marvin_usbtest_plan(&o, p) == 1 && p[0].wire_mbs == 23 && p[0].duration_ms == 600000, "soak");
    parse("--soak 1m --rate 33 --audio-rate 44100", &o);
    CHECK(marvin_usbtest_plan(&o, p) == 1 && p[0].wire_mbs == 33 && p[0].gen.audio_period == 1088, "soak at a rate");
}

static void test_stall_cover(void)
{
    /* 2 MB of video reads at 10 MB/s: 200 ms */
    CHECK(marvin_usbtest_cover_ms(2000000, 10, 0) == 200.0, "video alone");
    CHECK(marvin_usbtest_cover_ms(2000000, 10, 150) == 150.0, "the audio reads hold less");
    CHECK(marvin_usbtest_cover_ms(2000000, 10, 300) == 200.0, "the video reads hold less");
    CHECK(marvin_usbtest_cover_ms(4500000, 0, 0) == 4500000 / (MARVIN_USBTEST_FLAT_MBS * 1000.0), "flat out");
    CHECK(marvin_usbtest_audio_reads_ms(0, 640, 48000) == 200.0, "CPU route: a packet per read");
    CHECK(marvin_usbtest_audio_reads_ms(1, 128, 48000) == 320.0, "direct route: eight");
    CHECK(marvin_usbtest_audio_reads_ms(0, 640, 0) == 0, "no audio");
    char b[200];
    marvin_usbtest_stall_text(500, 420, b, sizeof(b));
    CHECK(strstr(b, "420 ms (84 %)") && !strstr(b, "warning"), b);
    marvin_usbtest_stall_text(100, 420, b, sizeof(b));
    CHECK(strstr(b, "warning") && strstr(b, "all of it"), b);
}

static void test_drain(void)
{
    CHECK(marvin_usbtest_drain(1, 0, 0, 0) == MARVIN_USBTEST_DRAIN_DONE, "passed at once");
    CHECK(marvin_usbtest_drain(0, 499, 1000, 0) == MARVIN_USBTEST_DRAIN_WAIT, "data may still come");
    CHECK(marvin_usbtest_drain(0, 500, 1000, 0) == MARVIN_USBTEST_DRAIN_QUIET, "quiet");
    CHECK(marvin_usbtest_drain(0, 700, 1000, 500) == MARVIN_USBTEST_DRAIN_WAIT, "a forced stall is waited out");
    CHECK(marvin_usbtest_drain(0, 800, 1000, 500) == MARVIN_USBTEST_DRAIN_QUIET, "longer than the stall");
    CHECK(marvin_usbtest_drain(0, 0, 5000, 0) == MARVIN_USBTEST_DRAIN_TIMEOUT, "bounded");
    CHECK(marvin_usbtest_drain(0, 0, 5999, 500) == MARVIN_USBTEST_DRAIN_WAIT, "the bound grows with the stall");
    CHECK(marvin_usbtest_packet_timeout_ms(0) == 1000 && marvin_usbtest_packet_timeout_ms(5000) == 6000,
          "a missing packet is waited for longer than a forced stall");
}

/* what the generator makes in ms at these settings, checked */
static int made(const char *line, double ms, double records_off, double samples_off, marvin_usbtest_stats_t *got,
                int past, char *why, size_t cap)
{
    marvin_usbtest_opts_t o;
    marvin_usbtest_plan_t p[MARVIN_USBTEST_MAX_STEPS];
    parse(line, &o);
    marvin_usbtest_plan(&o, p);
    marvin_usbtest_made_t m = { &p[0].gen, ms, 0, 0, 0, 0, 0, got, past };
    double rec = marvin_usbtest_expected_records(&p[0].gen, ms);
    m.records = (uint32_t)((p[0].gen.flat_out ? 1000 : rec) * records_off);
    m.samples = (uint32_t)(marvin_usbtest_expected_samples(&p[0].gen, ms) * samples_off);
    m.cut = m.cut_max = (uint32_t)got->video.cut;
    return marvin_usbtest_made(&m, why, cap);
}

static void test_made(void)
{
    static marvin_usbtest_stats_t got;
    char why[128];
    marvin_usbtest_opts_t o;
    marvin_usbtest_plan_t p[MARVIN_USBTEST_MAX_STEPS];
    parse("--rate 23", &o);
    marvin_usbtest_plan(&o, p);
    double rec = marvin_usbtest_expected_records(&p[0].gen, 5000);
    CHECK(rec > 78000 && rec < 78200, "one record per 64 us at 23 MB/s");
    CHECK(marvin_usbtest_expected_samples(&p[0].gen, 5000) == 240000, "48 kHz");
    CHECK(made("--rate 23", 5000, 1, 1, &got, 0, why, sizeof(why)) == 0 && !why[0], why);
    CHECK(made("--rate 23", 5000, 0.985, 0.992, &got, 0, why, sizeof(why)) == 0, why);
    CHECK(made("--rate 23", 5000, 0.96, 1, &got, 0, why, sizeof(why)) == -1 && strstr(why, "records"), "4 % short");
    CHECK(made("--rate 23", 5000, 1.05, 1, &got, 0, why, sizeof(why)) == -1, "too many");
    CHECK(made("--rate 23", 5000, 1, 0.97, &got, 0, why, sizeof(why)) == -1 && strstr(why, "audio samples"), why);
    CHECK(made("--rate 23", 500, 0.95, 0.96, &got, 0, why, sizeof(why)) == 0, "a short step: 20 ms allowed");
    CHECK(made("--rate 23 --burst", 5000, 1, 1, &got, 0, why, sizeof(why)) == 0, why);
    CHECK(made("--rate max", 5000, 1, 1, &got, 0, why, sizeof(why)) == 0, "flat out: any count");
    CHECK(made("--rate max", 5000, 0, 1, &got, 0, why, sizeof(why)) == -1 && !strcmp(why, "no records"), why);
    CHECK(made("--rate 23", 5000, 1, 0, &got, 0, why, sizeof(why)) == -1 && !strcmp(why, "no audio samples"), why);
    CHECK(made("--rate 23 --no-audio", 5000, 1, 0, &got, 0, why, sizeof(why)) == 0, "no audio asked");
    CHECK(made("--rate 23", 5000, 1, 1, &got, 1, why, sizeof(why)) == -1 && strstr(why, "below what arrived"), why);

    /* CUT records and register 34 */
    marvin_usbtest_made_t m = { &p[0].gen, 5000, 0, 3, (uint32_t)rec, 240000, 3, &got, 0 };
    got.video.cut = 3;
    CHECK(marvin_usbtest_made(&m, why, sizeof(why)) == 0, "as counted");
    got.video.cut = 4;
    CHECK(marvin_usbtest_made(&m, why, sizeof(why)) == -1 && strstr(why, "register 34"), "more than the unit cut");
    m.cut_max = 9;
    got.video.cut = 9;
    CHECK(marvin_usbtest_made(&m, why, sizeof(why)) == 0, "cut between the reads of 34 and 38");
    got.video.cut = 10;
    CHECK(marvin_usbtest_made(&m, why, sizeof(why)) == -1, "more than the second read");
    m.cut_max = 3;
    got.video.cut = 0;
    CHECK(marvin_usbtest_made(&m, why, sizeof(why)) == -1, "cut records that neither came nor are missing");
    got.video.missing = 3;
    CHECK(marvin_usbtest_made(&m, why, sizeof(why)) == 0, "they may be among the missing");
    m.ms = 4850;
    CHECK(marvin_usbtest_made(&m, why, sizeof(why)) == -1, "150 ms off");
    m.slack_ms = 150;
    CHECK(marvin_usbtest_made(&m, why, sizeof(why)) == 0, "a slow register access is allowed for");
    memset(&got, 0, sizeof(got));
}

static void test_account(void)
{
    static marvin_usbtest_stats_t v;
    static marvin_fpkt_stats_t f;
    marvin_usbtest_unit_t u;
    marvin_usbtest_result_t r;
    memset(&u, 0, sizeof(u));
    const uint8_t p1[4] = { 0x00, 0x10, 0x10, 0x00 }, p2[4] = { 0x00, 0x08, 0xb8, 0x0b };
    marvin_usbtest_unit_peaks(&u, p1);
    marvin_usbtest_unit_peaks(&u, p2);
    CHECK(u.fifo_high_water == 0x1000 && u.wait_ticks == 3000, "the peaks over the polls");
    const uint8_t c[12] = { 5, 0, 0, 0, 0x00, 0x01, 0, 0, 0x78, 0, 0, 1 };
    uint32_t cut, rec, smp;
    marvin_usbtest_unit_counters(c, &cut, &rec, &smp);
    CHECK(cut == 5 && rec == 256 && smp == 0x01000078u, "the counters");

    u.have_start = u.have_end = 1;
    u.dropped_start = 0xfffffffeu;
    u.dropped_end = 3;
    u.cut = 5;
    u.records = 1000;
    u.samples = 960;
    u.have_ring = 1;
    u.ring_max = 8;
    u.ring_size = 32;
    f.stream[MARVIN_FPKT_ST_VIDEO].lost = 3;
    f.stream[MARVIN_FPKT_ST_VIDEO].dropped = 4;
    f.stream[MARVIN_FPKT_ST_VIDEO].framing_errors = 1;
    f.stream[MARVIN_FPKT_ST_VIDEO].fillq[2] = 9;
    f.crc_errors[0] = 1;
    f.crc_errors[1] = 2;
    v.video.missing = 11;
    marvin_usbtest_result_init(&r);
    marvin_usbtest_account(&r, &v, &f, &u);
    CHECK(r.v.video.missing == 11 && r.packets_lost == 3 && r.header_dropped == 4 && r.framing_errors == 1 &&
          r.crc_errors == 3 && r.fillq[2] == 9, "the transport's and verifier's counts");
    CHECK(r.have_unit_dropped && r.unit_dropped == 5, "the drop counter across its wrap");
    CHECK(r.unit_cut == 5 && r.unit_records == 1000 && r.unit_samples == 960, "the step's counts");
    CHECK(r.fifo_high_water == 0x1000 && r.fifo_bytes == MARVIN_USBTEST_FIFO_BYTES && r.unit_wait_ms == 1.0, "unit");
    CHECK(r.audio_ring_pct == 25, "ring");

    u.have_end = 0;
    u.have_ring = 0;
    marvin_usbtest_result_init(&r);
    marvin_usbtest_account(&r, &v, &f, &u);
    CHECK(!r.have_unit_dropped && r.audio_ring_pct == -1 && !r.unit_records, "without the registers");

    marvin_usbtest_usb_error(&r, "first");
    marvin_usbtest_usb_error(&r, "second");
    CHECK(r.usb_errors == 2 && !strcmp(r.usb_error, "first"), "the first error's text");
}

int main(void)
{
    test_time_and_rates();
    test_options();
    test_plan();
    test_stall_cover();
    test_drain();
    test_made();
    test_account();
    printf("%s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
