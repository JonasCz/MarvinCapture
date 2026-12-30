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

/* marvin_usbtest: the generator's bytes (worked out by hand from the definitions), the verifier against
 * streams with loss, cut, duplicate and corruption, the counters' wraps, the delivery delay with a
 * wrapping and drifting device clock, the rate helpers and meter, every verdict branch, the texts. */

#include "marvin_usbtest.h"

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

#define DLEN 64u
#define RLEN (10u + DLEN)

static marvin_usbtest_t ctx;

/* A record as the unit would send it, with `flip` XORed into byte `at` (at < 0: intact). */
static void rec_damaged(uint32_t counter, int cut, int at, unsigned flip)
{
    uint8_t r[MARVIN_USBTEST_RECORD_MAX];
    size_t n = marvin_usbtest_record_build(r, cut ? MARVIN_USBTEST_REC_CUT : 0, ctx.pattern, counter, 0,
                                           counter * 12u, DLEN);
    if (at >= 0)
        r[at] ^= (uint8_t)flip;
    marvin_usbtest_on_record(&ctx, 3, 1, r, (unsigned)n, counter / 15u);
}

static void rec(uint32_t counter)
{
    rec_damaged(counter, 0, -1, 0);
}

static void recs(uint32_t from, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        rec(from + i);
}

static void aud(uint32_t first)
{
    uint8_t p[64];
    marvin_usbtest_audio_build(p, 0, first);
    marvin_usbtest_on_audio(&ctx, p, 64, first / 48u);
}

static const marvin_usbtest_counts_t *V(void)
{
    return &ctx.stats.video;
}

static const marvin_usbtest_counts_t *A(void)
{
    return &ctx.stats.audio;
}

static void test_generator(void)
{
    uint8_t r[MARVIN_USBTEST_RECORD_MAX];
    CHECK(marvin_usbtest_record_build(r, MARVIN_USBTEST_REC_PHASE_B, 0, 0, 0xBEEF, 0x123456, 16) == 26, "length");
    static const uint8_t head[10] = { 0x02, 0, 0, 0, 0, 0xEF, 0xBE, 0x56, 0x34, 0x12 };
    CHECK(!memcmp(r, head, 10), "header bytes");
    /* s0 = 0x1D872B41: byte 0x41; s1 = 0x001D872B ^ T[0x41] (0x01DB7106) = 0x01C6F62D: byte 0x2D;
     * on with the CRC-32 table (the other bytes worked out with zlib's) */
    static const uint8_t prbs0[8] = { 0x41, 0x2D, 0x83, 0x00, 0x0C, 0xDF, 0x7D, 0xF8 };
    static const uint8_t prbs1[8] = { 0x40, 0xBB, 0xC2, 0x37, 0x69, 0x6F, 0xD8, 0x4C };
    CHECK(!memcmp(r + 10, prbs0, 8), "PRBS, counter 0");
    marvin_usbtest_data_fill(r, 8, MARVIN_USBTEST_PAT_PRBS, 1);
    CHECK(!memcmp(r, prbs1, 8), "PRBS, counter 1");

    marvin_usbtest_data_fill(r, 5, MARVIN_USBTEST_PAT_SWITCH, 77);
    CHECK(!memcmp(r, "\x00\xFF\x00\xFF\x00", 5), "switching");
    marvin_usbtest_data_fill(r, 4, MARVIN_USBTEST_PAT_COUNT, 0x1FE);
    CHECK(!memcmp(r, "\xFE\xFF\x00\x01", 4), "counting");
    memset(r, 0x55, 4);
    marvin_usbtest_data_fill(r, 4, MARVIN_USBTEST_PAT_ZERO, 9);
    CHECK(!memcmp(r, "\0\0\0\0", 4), "zero");

    CHECK(marvin_usbtest_record_build(r, MARVIN_USBTEST_REC_CUT, 2, 0x04030201, 0, 0, 100) == 10, "cut: no data");
    CHECK(r[0] == 0x21 && !memcmp(r + 1, "\x01\x02\x03\x04", 4), "cut header");

    uint8_t a[64];
    marvin_usbtest_audio_build(a, 4, 0x00012345);
    /* L = 0x2345, R = ~0x4523 ^ 0x0001 = 0xBADD */
    static const uint8_t first[8] = { 0x71, 0x04, 0x45, 0x23, 0x45, 0x23, 0xDD, 0xBA };
    CHECK(!memcmp(a, first, 8), "audio header and sample 0");
    /* sample 14: n = 0x12353: L = 0x2353, R = ~0x5323 ^ 1 = 0xACDD */
    CHECK(!memcmp(a + 60, "\x53\x23\xDD\xAC", 4), "audio sample 14");
}

static void test_patterns_clean(void)
{
    for (unsigned p = 0; p < 4; p++) {
        marvin_usbtest_init(&ctx, p, 0);
        recs(0, 1000);
        for (uint32_t s = 0; s < 1500; s += 15)
            aud(s);
        marvin_usbtest_finish(&ctx, 1000, 1500, 100);
        CHECK(V()->received == 1000 && V()->good == 1000, "video all good");
        CHECK(!V()->missing && !V()->corrupt && !V()->duplicates && !V()->malformed, "video no fault");
        CHECK(A()->good == 100 && !A()->missing && !A()->corrupt, "audio all good");
        CHECK(ctx.stats.nfaults == 0, "no fault logged");
    }
}

static void test_loss_cut_dup(void)
{
    for (unsigned p = 0; p < 4; p++) {
        marvin_usbtest_init(&ctx, p, 0);
        recs(0, 10);
        recs(15, 5);                    /* 5 lost */
        rec_damaged(20, 1, -1, 0);      /* cut */
        recs(21, 2);
        rec_damaged(30, 1, -1, 0);      /* 7 dropped, then a cut one, then 3 more gone */
        recs(34, 2);
        rec(35);                        /* twice */
        rec(36);
        marvin_usbtest_finish(&ctx, 40, 0, 0);
        CHECK(V()->missing == 5 + 7 + 3 + 3, "missing");
        CHECK(V()->gap_events == 4 && V()->longest_gap == 7, "gaps");
        CHECK(V()->tail_missing == 3, "tail");
        CHECK(V()->cut == 2 && V()->duplicates == 1 && !V()->corrupt, "cut, duplicate, nothing corrupt");
        CHECK(ctx.stats.fault[0].kind == MARVIN_USBTEST_F_MISSING && ctx.stats.fault[0].pos == 10 &&
              ctx.stats.fault[0].amount == 5, "the first fault");
    }
    /* an old record replayed */
    marvin_usbtest_init(&ctx, 1, 0);
    recs(0, 10);
    rec(4);
    recs(10, 3);
    CHECK(V()->duplicates == 1 && !V()->missing && !V()->corrupt, "replayed record");
    /* the last record is beyond a gap: finish takes it */
    marvin_usbtest_init(&ctx, 3, 0);
    recs(0, 3);
    rec(8);
    marvin_usbtest_finish(&ctx, 9, 0, 0);
    CHECK(V()->missing == 5 && V()->gap_events == 1 && !V()->corrupt && !V()->tail_missing, "gap before the last");
    /* nothing at all arrived */
    marvin_usbtest_init(&ctx, 0, 0);
    marvin_usbtest_finish(&ctx, 500, 3000, 0);
    CHECK(V()->missing == 500 && V()->tail_missing == 500 && A()->missing == 3000, "all lost");
}

static void test_corrupt_video(void)
{
    for (unsigned p = 0; p < 4; p++) {
        /* two bits of one data byte */
        marvin_usbtest_init(&ctx, p, 0);
        recs(0, 5);
        rec_damaged(5, 0, 10 + 7, 0x81);
        recs(6, 5);
        CHECK(V()->corrupt == 1 && V()->corrupt_bytes == 1 && !V()->missing && !V()->duplicates, "data");
        CHECK(V()->bit_errors[0] == 1 && V()->bit_errors[7] == 1 && V()->bit_errors[3] == 0, "lanes");
        CHECK(V()->first_corrupt_pos == 5 && V()->first_corrupt_offset == 17, "position");

        /* the counter, every bit */
        for (unsigned bit = 0; bit < 32; bit++) {
            marvin_usbtest_init(&ctx, p, 0);
            recs(0, 100);
            rec_damaged(100, 0, 1 + bit / 8, 1u << (bit % 8));
            recs(101, 20);
            marvin_usbtest_finish(&ctx, 121, 0, 0);
            CHECK(!V()->missing && !V()->duplicates, "a bad counter is no loss");
            CHECK(V()->corrupt == 1 && V()->corrupt_bytes == 1 && V()->bit_errors[bit % 8] == 1, "bad counter");
            CHECK(V()->first_corrupt_pos == 100 && V()->good == 120, "its position");
        }
        /* a bad counter right before a real loss, and as the very last record */
        marvin_usbtest_init(&ctx, p, 0);
        recs(0, 10);
        rec_damaged(10, 0, 4, 0x40);
        recs(14, 3);
        CHECK(V()->missing == 3 && V()->corrupt == 1 && !V()->duplicates, "bad counter, then loss");
        marvin_usbtest_init(&ctx, p, 0);
        recs(0, 10);
        rec_damaged(10, 0, 3, 0x10);
        marvin_usbtest_finish(&ctx, 11, 0, 0);
        CHECK(!V()->missing && V()->corrupt == 1, "bad counter in the last record");
        /* a real loss right before a damaged record is not hidden */
        marvin_usbtest_init(&ctx, p, 0);
        recs(0, 10);
        rec_damaged(25, 0, 40, 0x01);
        recs(26, 3);
        CHECK(V()->missing == 15 && V()->corrupt == 1 && !V()->duplicates, "loss before a damaged record");
    }
    /* the flags byte: a CUT bit set in a whole record is a fault in it, not a cut */
    marvin_usbtest_init(&ctx, 0, 0);
    recs(0, 3);
    rec_damaged(3, 0, 0, 0x01);
    CHECK(V()->corrupt == 1 && !V()->cut && !V()->missing, "false CUT bit");

    uint8_t r[MARVIN_USBTEST_RECORD_MAX] = {0};
    marvin_usbtest_init(&ctx, 0, 0);
    marvin_usbtest_on_record(&ctx, 3, 2, r, 40, 0);
    marvin_usbtest_on_record(&ctx, 3, 1, r, 9, 0);
    CHECK(V()->malformed == 2 && V()->received == 2 && !V()->missing, "malformed");

    marvin_usbtest_init(&ctx, 0, 0);
    for (uint32_t i = 0; i < 50; i++)
        rec_damaged(i, 0, 20, 1);
    CHECK(ctx.stats.nfaults == MARVIN_USBTEST_FAULTS && V()->corrupt == 50, "the log keeps 20");
}

static void rec_len(uint32_t counter, size_t data_len, int cut_flag)
{
    uint8_t r[MARVIN_USBTEST_RECORD_MAX];
    size_t n = marvin_usbtest_record_build(r, 0, ctx.pattern, counter, 0, counter * 12u, data_len);
    if (cut_flag)
        r[0] |= MARVIN_USBTEST_REC_CUT;
    marvin_usbtest_on_record(&ctx, 3, 1, r, (unsigned)n, counter / 15u);
}

static void test_data_len(void)
{
    for (unsigned p = 0; p < 4; p++) {
        /* short, long, a CUT one with data, no data without CUT: each malformed, none also missing */
        static const struct {
            size_t len;
            int cut;
        } bad[] = { { DLEN - 1, 0 }, { DLEN + 8, 0 }, { 20, 1 }, { 0, 0 } };
        for (size_t k = 0; k < 4; k++) {
            marvin_usbtest_init(&ctx, p, DLEN);
            recs(0, 10);
            rec_len(10, bad[k].len, bad[k].cut);
            recs(11, 5);
            marvin_usbtest_finish(&ctx, 16, 0, 0);
            CHECK(V()->malformed == 1 && V()->good == 15 && V()->received == 16, "malformed");
            CHECK(!V()->missing && !V()->duplicates && !V()->corrupt && !V()->cut, "and nothing else");
        }
        marvin_usbtest_init(&ctx, p, DLEN);
        recs(0, 5);
        rec_damaged(5, 1, -1, 0);           /* a real CUT record */
        rec_damaged(6, 0, 0, 0x01);         /* a flipped CUT bit on the right length: corrupt */
        recs(7, 3);
        CHECK(V()->cut == 1 && V()->corrupt == 1 && !V()->malformed && !V()->missing, "cut and flip");
        marvin_usbtest_reset(&ctx);
        CHECK(ctx.data_len == DLEN && ctx.pattern == p, "reset keeps the settings");
    }
    /* after a gap: the PRBS proves the counter, the other patterns do not (the next record does) */
    for (unsigned p = 0; p < 4; p++) {
        marvin_usbtest_init(&ctx, p, DLEN);
        recs(0, 10);
        rec_len(20, 32, 0);
        recs(21, 3);
        CHECK(V()->malformed == 1 && !V()->corrupt && !V()->duplicates, "malformed after a loss");
        CHECK(V()->missing == (p == MARVIN_USBTEST_PAT_PRBS ? 10u : 11u) && V()->gap_events == 1, "the loss");
    }
    /* a wrong length with a counter nothing proves does not move the position */
    marvin_usbtest_init(&ctx, MARVIN_USBTEST_PAT_ZERO, DLEN);
    recs(0, 10);
    rec_len(5000000, 32, 0);
    recs(11, 3);
    CHECK(V()->malformed == 1 && V()->missing == 1, "implausible counter");
    /* a record waiting for the next one, and that one malformed */
    marvin_usbtest_init(&ctx, MARVIN_USBTEST_PAT_ZERO, DLEN);
    recs(0, 10);
    rec(15);
    rec_len(16, 32, 0);
    recs(17, 2);
    CHECK(V()->malformed == 1 && V()->missing == 5 && !V()->corrupt && !V()->duplicates, "pending, then malformed");
}

static void test_wraps(void)
{
    for (unsigned p = 0; p < 4; p++) {
        marvin_usbtest_init(&ctx, p, 0);
        ctx.next_record = 0xFFFFFFF0u;
        recs(0xFFFFFFF0u, 14);
        recs(3, 10);                    /* 0xFFFFFFFE .. 2 lost */
        marvin_usbtest_finish(&ctx, 15, 0, 0);
        CHECK(V()->missing == 5 + 2 && V()->gap_events == 2 && !V()->duplicates && !V()->corrupt,
              "record counter wrap");
    }
    /* audio across 65,536 */
    marvin_usbtest_init(&ctx, 0, 0);
    for (uint32_t s = 0; s < 140000; s += 15)
        aud(s);
    CHECK(!A()->missing && !A()->corrupt && !A()->duplicates, "16-bit index wrap");
    /* and 2^32 */
    marvin_usbtest_init(&ctx, 0, 0);
    ctx.next_sample = 0xFFFFFFE2u;
    aud(0xFFFFFFE2u);
    aud(0xFFFFFFF1u);                   /* holds 0xFFFFFFF1 .. 0xFFFFFFFF */
    aud(0);
    aud(30);                            /* one packet lost */
    marvin_usbtest_finish(&ctx, 0, 60, 0);
    CHECK(A()->missing == 15 + 15 && !A()->duplicates && !A()->corrupt && A()->good == 4, "2^32 wrap");

    /* exactly 65,536 samples gone: the 16-bit index alone would not see it */
    marvin_usbtest_init(&ctx, 0, 0);
    aud(0);
    aud(15 + 65536);
    CHECK(A()->missing == 65536 && A()->gap_events == 1 && !A()->corrupt, "a gap of 65,536");
}

static void test_corrupt_audio(void)
{
    uint8_t p[64];
    /* one byte at every place of a packet between good ones */
    for (int at = 0; at < 64; at++) {
        marvin_usbtest_init(&ctx, 0, 0);
        aud(0);
        marvin_usbtest_audio_build(p, 0, 15);
        p[at] ^= 0x80;
        marvin_usbtest_on_audio(&ctx, p, 64, 0);
        aud(30);
        CHECK(A()->corrupt == 1 && A()->corrupt_bytes == 1 && A()->bit_errors[7] == 1, "one bit");
        CHECK(!A()->missing && !A()->duplicates && A()->good == 2, "nothing else");
        CHECK(A()->first_corrupt_pos == 15 && A()->first_corrupt_offset == (uint32_t)at, "where");
    }
    /* garbage does not move the position, and a loss around it is still counted right */
    marvin_usbtest_init(&ctx, 0, 0);
    aud(0);
    memset(p, 0x5A, 64);
    marvin_usbtest_on_audio(&ctx, p, 64, 0);
    aud(30);
    CHECK(A()->corrupt == 1 && !A()->missing && !A()->duplicates, "garbage in place of a packet");
    aud(45 + 150);
    CHECK(A()->missing == 150, "then a loss");

    /* a whole packet shifted in its samples but not in its index: not a new position */
    marvin_usbtest_init(&ctx, 0, 0);
    aud(0);
    marvin_usbtest_audio_build(p, 0, 100000);
    p[2] = 15, p[3] = 0;
    marvin_usbtest_on_audio(&ctx, p, 64, 0);
    aud(30);
    CHECK(A()->corrupt == 1 && A()->corrupt_bytes == 2 && !A()->missing && !A()->duplicates, "index disagrees");

    /* the packet after a loss, itself damaged in one sample: the loss counts once */
    marvin_usbtest_init(&ctx, 0, 0);
    aud(0);
    marvin_usbtest_audio_build(p, 0, 150);
    p[4] ^= 1;
    marvin_usbtest_on_audio(&ctx, p, 64, 0);
    aud(165);
    CHECK(A()->missing == 135 && A()->gap_events == 1 && A()->corrupt == 1, "damaged packet after a loss");

    /* duplicate, flags, a rest */
    marvin_usbtest_init(&ctx, 0, 0);
    aud(0);
    aud(0);
    aud(15);
    marvin_usbtest_audio_build(p, 7, 30);
    marvin_usbtest_on_audio(&ctx, p, 64, 0);
    CHECK(A()->duplicates == 1 && A()->good == 2 && A()->corrupt == 1 && !A()->missing, "duplicate");
    CHECK(A()->flag_codec == 1 && A()->flag_slot == 1 && A()->flag_lost == 1, "status bits");
    marvin_usbtest_on_audio(&ctx, p, 63, 0);
    CHECK(A()->malformed == 1, "a rest");
}

/* The device time of the instant t_us, the crystal off by ppm. */
static uint32_t dev_at(uint64_t t_us, int ppm)
{
    uint64_t d = t_us + (uint64_t)((int64_t)t_us * ppm / 1000000);
    return (uint32_t)(d * 3u / 16u) & 0xFFFFFFu;    /* 16/3 us per tick */
}

static void test_delay(void)
{
    static marvin_usbtest_delay_t d;
    /* 300 s (the 89 s clock wraps three times), 2 ms delivery, one record 30 ms late */
    marvin_usbtest_delay_reset(&d);
    uint64_t peak_before = 0, spike = 0, peak_after = 0;
    for (uint64_t t = 0; t < 300000; t += 4) {
        uint64_t late = t == 200000 ? 30 : 0;
        uint64_t j = marvin_usbtest_delay_add(&d, dev_at(t * 1000, 0), t + 2 + late);
        if (t < 200000 && j > peak_before)
            peak_before = j;
        else if (t == 200000)
            spike = j;
        else if (t > 200000 && j > peak_after)
            peak_after = j;
    }
    CHECK(peak_before <= 6 && peak_after <= 6, "constant delay: no jitter");
    CHECK(spike >= 29994 && spike <= 30006, "the late record");
    /* a silence longer than the clock's wrap */
    uint64_t j = marvin_usbtest_delay_add(&d, dev_at(500000000, 0), 500002);
    CHECK(j <= 6, "200 s without a record");

    /* an hour at +/- 100 ppm: the window's minimum takes the drift out (1 ms in 10 s) */
    for (int ppm = -100; ppm <= 100; ppm += 200) {
        marvin_usbtest_delay_reset(&d);
        uint64_t peak = 0;
        for (uint64_t t = 0; t < 3600000; t += 7) {
            uint64_t x = marvin_usbtest_delay_add(&d, dev_at(t * 1000, ppm), t + 2);
            if (x > peak)
                peak = x;
        }
        CHECK(peak <= 1010, "drift");
    }
}

static void test_rates(void)
{
    /* 23 MB/s on the wire = 22.4609375 MB/s of records = 30666.7 / 65536 byte per 48 MHz clock */
    CHECK(marvin_usbtest_rate_word(23) == 30667, "23 MB/s");
    CHECK(marvin_usbtest_rate_word(9) == 12000, "9 MB/s");
    CHECK(marvin_usbtest_rate_word(0) == 0 && marvin_usbtest_rate_word(-5) == 0, "nothing");
    CHECK(marvin_usbtest_rate_word(1000) == 65535, "saturates");
    CHECK(marvin_usbtest_wire_mbs(12000) > 8.9999 && marvin_usbtest_wire_mbs(12000) < 9.0001, "back");
    int ok = 1;
    for (unsigned w = 0; w <= 65535; w++)
        ok &= marvin_usbtest_rate_word(marvin_usbtest_wire_mbs((uint16_t)w)) == w;
    CHECK(ok, "every word round-trips");

    CHECK(marvin_usbtest_record_len(9) == 551, "9: 562.5 - 12");
    CHECK(marvin_usbtest_record_len(23) == 1426, "23: 1437.5 - 12");
    CHECK(marvin_usbtest_record_len(42) == 2613, "42: 2625 - 12");
    CHECK(marvin_usbtest_record_len(0) == 16 && marvin_usbtest_record_len(0.1) == 16, "low clamp");
    CHECK(marvin_usbtest_record_len(50) == 3072 && marvin_usbtest_record_len(1e9) == 3072, "high clamp");

    marvin_usbtest_gen_cfg_t c = { 2, 1, 0, 1, 1363, 29333, 0x1234, 100, 1, 1000 };
    uint8_t reg[MARVIN_USBTEST_REGS];
    marvin_usbtest_regs(&c, reg);
    static const uint8_t want[11] = { 0x16, 0x53, 0x05, 0x95, 0x72, 0x34, 0x12, 99, 0, 0xE7, 0x03 };
    CHECK(!memcmp(reg, want, 11), "registers 20-2a");
    c.flat_out = 1, c.data_len = 5000, c.records_a = 0, c.records_b = 999;
    marvin_usbtest_regs(&c, reg);
    CHECK(reg[0] == 0x1E && reg[1] == 0 && reg[2] == 0x0C && reg[7] == 0 && reg[8] == 255, "clamped");
}

static void test_meter(void)
{
    static marvin_usbtest_meter_t m;
    marvin_usbtest_meter_reset(&m);
    CHECK(marvin_usbtest_meter_avg(&m) == 0, "empty");
    for (uint64_t t = 5000; t <= 8000; t++)
        marvin_usbtest_meter_add(&m, t == 6500 ? 501000 : 1000, t);
    /* 3000 x 1000 + 500000 extra over 3 s */
    CHECK(marvin_usbtest_meter_avg(&m) > 1.16666 && marvin_usbtest_meter_avg(&m) < 1.16667, "average");
    CHECK(marvin_usbtest_meter_peak_1s(&m) == 1.5, "1 s peak");
    CHECK(marvin_usbtest_meter_peak_100ms(&m) == 6.0, "100 ms peak");
    /* after a silence the old buckets are gone */
    marvin_usbtest_meter_add(&m, 7, 60000);
    CHECK(m.sum1s == 7 && m.sum100ms == 7 && m.peak1s == 1500000, "silence");
}

static marvin_usbtest_result_t step(double mbs)
{
    marvin_usbtest_result_t r;
    marvin_usbtest_result_init(&r);
    r.wire_mbs = mbs;
    r.data_len = 1000;
    r.audio_period = 1000;
    r.v.video.received = r.v.video.good = 100;
    r.v.audio.received = r.v.audio.good = 100;
    return r;
}

static marvin_usbtest_verdict_t verdict_of(const marvin_usbtest_result_t *r, size_t n)
{
    marvin_usbtest_verdict_t v;
    marvin_usbtest_verdict(r, n, &v);
    return v;
}

/* one audio packet with a status byte, after packets 0 and 15; at: its first sample */
static void status_packet(unsigned status, uint32_t at)
{
    uint8_t p[64];
    marvin_usbtest_init(&ctx, 0, 0);
    aud(0);
    aud(15);
    marvin_usbtest_audio_build(p, status, at);
    marvin_usbtest_on_audio(&ctx, p, 64, 0);
}

static void test_status_bits(void)
{
    status_packet(0, 30);
    CHECK(!A()->corrupt && A()->good == 3, "no bits");
    status_packet(MARVIN_USBTEST_AUD_CODEC, 30);
    CHECK(A()->corrupt == 1, "codec not ready: the image never says so");
    status_packet(MARVIN_USBTEST_AUD_SLOT, 30);
    CHECK(A()->corrupt == 1, "invalid slot");
    status_packet(MARVIN_USBTEST_AUD_LOST, 30);
    CHECK(A()->corrupt == 1 && !A()->missing, "lost without a gap");
    status_packet(MARVIN_USBTEST_AUD_LOST, 90);
    CHECK(!A()->corrupt && A()->missing == 60 && A()->good == 3, "lost with its gap");
    status_packet(0, 90);
    CHECK(!A()->corrupt && A()->missing == 60, "a gap without the bit: lost on the way");
}

/* A record whose time and sample index are given: 12 ticks of 256 clocks = 3 samples of 1024 clocks. */
static void rec_clock(uint32_t counter, uint32_t time24, uint16_t index, unsigned flags)
{
    uint8_t r[MARVIN_USBTEST_RECORD_MAX];
    size_t n = marvin_usbtest_record_build(r, flags, 0, counter, index, time24, DLEN);
    marvin_usbtest_on_record(&ctx, 3, 1, r, (unsigned)n, counter);
}

static void clocks(uint32_t from, uint32_t n)
{
    for (uint32_t i = from; i < from + n; i++)
        rec_clock(i, 0xFFFF00u + i * 12u, (uint16_t)(65500u + i * 3u), 0);
}

static void test_record_clock(void)
{
    marvin_usbtest_init(&ctx, 0, DLEN);
    marvin_usbtest_expect(&ctx, 0, 1024);
    clocks(0, 100);                 /* both wrap */
    CHECK(!V()->corrupt && V()->good == 100, "as the unit's clocks run");
    rec_clock(100, 0xFFFF00u + 1190u, (uint16_t)(65500u + 300u), 0);
    clocks(101, 3);
    CHECK(!V()->corrupt, "within the steps of the two clocks");
    rec_clock(104, 0xFFFF00u + 100u, (uint16_t)(65500u + 312u), 0);
    clocks(105, 3);
    CHECK(V()->corrupt == 1 && V()->first_corrupt_pos == 104 && V()->first_corrupt_offset == 7, "backwards");
    rec_clock(108, 0xFFFF00u + 108u * 12u + 4000000u, (uint16_t)(65500u + 324u), 0);
    clocks(109, 3);
    CHECK(V()->corrupt == 2, "a jump of 21 s");
    rec_clock(112, 0xFFFF00u + 112u * 12u, (uint16_t)(65500u + 112u * 3u + 1000u), 0);
    clocks(113, 3);
    CHECK(V()->corrupt == 3, "the sample index jumps");
    rec_clock(116, 0xFFFF00u + 116u * 12u, (uint16_t)(65500u + 116u * 3u), MARVIN_USBTEST_REC_PHASE_B);
    clocks(117, 3);
    CHECK(V()->corrupt == 4, "phase bit without burst");
    CHECK(!V()->missing && !V()->duplicates, "nothing else");

    /* the very first record's fields are the bad ones: two records say so, then the good ones count */
    marvin_usbtest_init(&ctx, 0, DLEN);
    marvin_usbtest_expect(&ctx, 0, 1024);
    rec_clock(0, 5000000u, 1234, 0);
    clocks(1, 10);
    CHECK(V()->corrupt == 1 && V()->good == 10, "a bad first record");

    marvin_usbtest_init(&ctx, 0, DLEN);
    marvin_usbtest_expect(&ctx, 1, 0);
    rec_clock(0, 0, 0, MARVIN_USBTEST_REC_PHASE_B);
    rec_clock(1, 12, 0, 0);
    CHECK(!V()->corrupt, "burst: either phase; audio off: index 0");
    rec_clock(2, 24, 1, 0);
    CHECK(V()->corrupt == 1 && V()->first_corrupt_offset == 5, "an index without audio");
    marvin_usbtest_reset(&ctx);
    CHECK(ctx.expect && ctx.burst, "reset keeps what is expected");
}

/* n records, `step` ticks apart, the sample index at rate_ppm from what the time says (1024 clocks a
 * sample: 4 ticks); stuck: the index stays. A loss of 70,000 samples in the middle. Returns the corrupt
 * records. */
static uint64_t clock_run(uint32_t n, uint32_t step, int rate_ppm, int stuck)
{
    marvin_usbtest_init(&ctx, 0, DLEN);
    marvin_usbtest_expect(&ctx, 0, 1024);
    uint64_t t = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t counter = i < n / 2 ? i : i + 100;
        t += i == n / 2 ? 280000u : step;
        uint64_t s = t / 4;
        s = (uint64_t)((int64_t)s + (int64_t)s * rate_ppm / 1000000);
        rec_clock(counter, (uint32_t)t & 0xFFFFFFu, stuck ? 77 : (uint16_t)s, 0);
    }
    return V()->corrupt;
}

static void test_record_index(void)
{
    /* 64 us records (12 ticks, 3 samples) and 16 ms ones, over many wraps of the index and of the time */
    CHECK(clock_run(200000, 12, 0, 0) == 0 && V()->good == 200000, "correct, short records");
    CHECK(clock_run(8000, 3001, 0, 0) == 0 && V()->good == 8000, "correct over 90 wraps");
    CHECK(clock_run(200000, 12, 0, 1) > 199000, "stuck, short records");
    CHECK(clock_run(8000, 3001, 0, 1) > 7800, "stuck, long records");
    CHECK(clock_run(200000, 12, 1000, 0) > 190000, "0.1 % fast");
    CHECK(clock_run(200000, 12, -1000, 0) > 190000, "0.1 % slow");
    CHECK(clock_run(200000, 12, 100, 0) > 100000, "0.01 % fast adds up");
}

static void test_mark(void)
{
    /* the data is short of the mark, passes it, and what lies beyond does not count */
    marvin_usbtest_init(&ctx, 0, DLEN);
    marvin_usbtest_set_mark(&ctx, 10, 30);
    recs(0, 9);
    aud(0);
    CHECK(!marvin_usbtest_passed(&ctx, 1) && !marvin_usbtest_passed(&ctx, 0), "short of it");
    rec(9);
    CHECK(marvin_usbtest_passed(&ctx, 0) && !marvin_usbtest_passed(&ctx, 1), "the audio is still to come");
    aud(15);
    CHECK(marvin_usbtest_passed(&ctx, 1), "passed");
    rec_damaged(10, 1, -1, 0);      /* a CUT record after the mark */
    rec_damaged(11, 0, 20, 1);
    recs(20, 3);                    /* and a loss after it */
    aud(30);
    aud(150);
    marvin_usbtest_finish(&ctx, 10, 30, 0);
    CHECK(V()->good == 10 && !V()->cut && !V()->corrupt && !V()->missing && !V()->duplicates, "video: the window");
    CHECK(A()->good == 2 && !A()->missing && !A()->corrupt && !ctx.past_mark, "audio: the window");

    /* a gap across the mark: only what lies before it is missing */
    marvin_usbtest_init(&ctx, 0, DLEN);
    marvin_usbtest_set_mark(&ctx, 10, 45);
    recs(0, 8);
    recs(14, 2);
    aud(0);
    aud(90);
    CHECK(marvin_usbtest_passed(&ctx, 1), "passed over the gap");
    marvin_usbtest_finish(&ctx, 10, 45, 0);
    CHECK(V()->missing == 2 && V()->good == 8 && A()->missing == 30, "up to the mark");

    /* waiting is over short of it: what is missing up to the mark is lost */
    marvin_usbtest_init(&ctx, 0, DLEN);
    marvin_usbtest_set_mark(&ctx, 100, 1200);
    recs(0, 60);
    aud(0);
    marvin_usbtest_finish(&ctx, 100, 1200, 0);
    CHECK(V()->missing == 40 && V()->tail_missing == 40 && A()->missing == 1185, "a real loss");

    /* a record whose counter waits for the next one, beyond the mark */
    marvin_usbtest_init(&ctx, MARVIN_USBTEST_PAT_ZERO, DLEN);
    recs(0, 10);
    marvin_usbtest_set_mark(&ctx, 10, 0);
    rec(15);
    marvin_usbtest_finish(&ctx, 10, 0, 0);
    CHECK(!V()->missing && !V()->corrupt && !V()->duplicates, "a pending one past the mark");

    /* more arrived before the mark was read than the unit says it made */
    marvin_usbtest_init(&ctx, 0, DLEN);
    recs(0, 10);
    marvin_usbtest_set_mark(&ctx, 5, 0);
    CHECK(ctx.past_mark && marvin_usbtest_passed(&ctx, 0), "counters below what arrived");

    /* the counters' wrap */
    marvin_usbtest_init(&ctx, 0, DLEN);
    ctx.next_record = 0xFFFFFFF0u;
    marvin_usbtest_set_mark(&ctx, 5, 0);
    recs(0xFFFFFFF0u, 16);
    CHECK(!marvin_usbtest_passed(&ctx, 0), "not yet across the wrap");
    recs(0, 8);
    CHECK(marvin_usbtest_passed(&ctx, 0) && V()->good == 21 && !V()->missing, "passed");

    /* more than 2^31 never arrived */
    marvin_usbtest_init(&ctx, 0, 0);
    marvin_usbtest_finish(&ctx, 0x90000000u, 0, 0);
    CHECK(V()->missing == 0x90000000u, "a tail above the int32 range");
}

static void test_new_grades(void)
{
    static char big[16384];
    marvin_usbtest_result_t r[3] = { step(9), step(23), step(0) };
    marvin_usbtest_verdict_t v;

    /* flat out nothing may be cut: a loss there is marginal; above 28 it is "loss", not "ok" */
    r[2].v.video.cut = 1;
    v = verdict_of(r, 3);
    CHECK(v.verdict == MARVIN_USBTEST_MARGINAL && v.step == 2 && v.exit_code == 6, "loss flat out");
    r[2] = step(38);
    r[2].v.video.missing = 5;
    v = verdict_of(r, 3);
    marvin_usbtest_report_step(&r[2], big, sizeof(big));
    CHECK(v.verdict == MARVIN_USBTEST_PASS && strstr(big, "loss: video loss") && !strstr(big, "  ok"), big);

    /* incomplete: never a pass, not clean */
    r[2] = step(38);
    r[1].incomplete = 1;
    v = verdict_of(r, 3);
    CHECK(v.verdict == MARVIN_USBTEST_INCOMPLETE && v.step == 1 && v.exit_code == 5 && v.clean_up_to_mbs == 9, v.reason);
    marvin_usbtest_report_summary(r, 3, &v, big, sizeof(big));
    CHECK(strstr(big, "Result: INCOMPLETE: ") && strstr(big, "incomplete: not judged"), big);
    v.exit_code = 130;
    marvin_usbtest_json(NULL, r, 3, &v, big, sizeof(big));
    CHECK(strstr(big, "\"result\":\"incomplete\",\"reason\"") && strstr(big, "\"exit_code\":130}") &&
          strstr(big, "\"incomplete\":true"), "JSON");
    r[0].v.video.missing = 1;
    CHECK(verdict_of(r, 3).verdict == MARVIN_USBTEST_FAIL, "a fail outranks it");
    r[0] = step(9);
    r[1].v.video.received = r[1].v.audio.received = 0;
    CHECK(verdict_of(&r[1], 1).verdict == MARVIN_USBTEST_INCOMPLETE, "incomplete and nothing received");
    r[1] = step(23);
    r[1].incomplete = 1;
    r[1].v.video.corrupt = 1;
    CHECK(verdict_of(&r[1], 1).verdict == MARVIN_USBTEST_FAIL, "corruption seen stays");

    /* not made as asked, or a stream that never came: a fail */
    r[1] = step(23);
    snprintf(r[1].not_made, sizeof(r[1].not_made), "no records");
    v = verdict_of(&r[1], 1);
    marvin_usbtest_report_step(&r[1], big, sizeof(big));
    CHECK(v.verdict == MARVIN_USBTEST_FAIL && !strncmp(v.reason, "the generator did not make what was asked", 41) &&
          strstr(big, "did not make what was asked: no records"), v.reason);
    for (int k = 0; k < 2; k++) {
        r[1] = step(k ? 0 : 38);
        r[1].v.audio.received = r[1].v.audio.good = 0;
        CHECK(verdict_of(&r[1], 1).verdict == MARVIN_USBTEST_FAIL, "no audio at all");
        r[1] = step(k ? 0 : 38);
        r[1].v.video.received = r[1].v.video.good = 0;
        r[1].v.video.missing = 100;
        CHECK(verdict_of(&r[1], 1).verdict == MARVIN_USBTEST_FAIL, "no video at all");
    }
    r[1].audio_period = 0;
    r[1] = step(23);
    r[1].audio_period = 0;
    r[1].v.audio.received = 0;
    CHECK(verdict_of(&r[1], 1).verdict == MARVIN_USBTEST_PASS, "audio off");

    /* the endpoints' balance, the host's own loss, the saturated wait */
    r[1] = step(23);
    r[1].cpu_route = 1;
    r[1].ep_bytes[0] = 9000000;
    r[1].ep_bytes[1] = 1000000;
    r[1].unit_wait_ms = 65535 * 16.0 * 1000.0 / 48000000;
    marvin_usbtest_report_step(&r[1], big, sizeof(big));
    CHECK(strstr(big, "warning: EP 0x86 delivered only 10 % of the video") && strstr(big, "longest wait >= 21.84 ms"), big);
    r[1].ep_bytes[1] = 8000000;
    r[1].unit_wait_ms = 2;
    r[1].host_dropped = 3;
    r[1].v.video.missing = 50;
    marvin_usbtest_report_step(&r[1], big, sizeof(big));
    CHECK(!strstr(big, "warning: EP") && !strstr(big, ">=") && !strstr(big, "on USB") &&
          strstr(big, "3 transfer(s) thrown away here") && strstr(big, "loss on this computer"), big);
    CHECK(verdict_of(&r[1], 1).verdict == MARVIN_USBTEST_FAIL, "still a loss");
}

static void test_verdict(void)
{
    size_t n;
    const marvin_usbtest_step_t *s = marvin_usbtest_steps(&n);
    CHECK(n == 9 && s[0].wire_mbs == 9 && s[3].wire_mbs == 23 && s[4].wire_mbs == 28 && s[7].wire_mbs == 42 &&
          s[8].wire_mbs == 0, "the default steps");

    marvin_usbtest_result_t r[9];
#define ALL() for (size_t i = 0; i < n; i++) r[i] = step(s[i].wire_mbs)
    ALL();
    marvin_usbtest_verdict_t v = verdict_of(r, n);
    CHECK(v.verdict == MARVIN_USBTEST_PASS && v.clean_up_to_mbs == 42 && v.step == -1, "all clean");

    ALL();
    r[3].v.video.missing = 1;
    v = verdict_of(r, n);
    CHECK(v.verdict == MARVIN_USBTEST_FAIL && v.step == 3 && v.clean_up_to_mbs == 18, "loss at 23");
    CHECK(!strcmp(v.reason, "video loss at 23 MB/s; clean up to 18 MB/s"), v.reason);

    ALL();
    r[0].v.video.cut = 1;
    v = verdict_of(r, n);
    CHECK(v.verdict == MARVIN_USBTEST_FAIL && v.clean_up_to_mbs == 0, "a cut record at 9");
    CHECK(!strcmp(v.reason, "video loss at 9 MB/s; no clean rate"), v.reason);

    ALL();
    r[1].v.audio.missing = 15;
    CHECK(verdict_of(r, n).verdict == MARVIN_USBTEST_FAIL, "audio loss");
    ALL();
    r[1].packets_lost = 1;
    CHECK(verdict_of(r, n).verdict == MARVIN_USBTEST_FAIL, "packet loss");

    ALL();
    r[4].v.video.missing = 1;
    v = verdict_of(r, n);
    CHECK(v.verdict == MARVIN_USBTEST_MARGINAL && v.clean_up_to_mbs == 23 && v.step == 4, "loss at 28");
    ALL();
    r[3].wire_mbs = 23.5;               /* a rate of one's own just past the limit */
    r[3].v.video.missing = 1;
    CHECK(verdict_of(r, n).verdict == MARVIN_USBTEST_MARGINAL, "loss above 23");

    ALL();
    r[5].v.video.missing = 99;
    v = verdict_of(r, n);
    CHECK(v.verdict == MARVIN_USBTEST_PASS && v.clean_up_to_mbs == 28, "loss above 28 only limits");

    /* corruption fails at any rate, flat out too */
    for (int kind = 0; kind < 6; kind++) {
        ALL();
        marvin_usbtest_result_t *x = &r[8];
        if (kind == 0)
            x->v.video.corrupt = 1;
        else if (kind == 1)
            x->v.audio.duplicates = 1;
        else if (kind == 2)
            x->v.video.malformed = 1;
        else if (kind == 3)
            x->crc_errors = 1;
        else if (kind == 4)
            x->bad_headers = 1;
        else
            x->framing_errors = 1;
        v = verdict_of(r, n);
        CHECK(v.verdict == MARVIN_USBTEST_FAIL && v.step == 8 && v.clean_up_to_mbs == 42, "corruption");
        CHECK(!strncmp(v.reason, "corrupt data at flat out", 24), v.reason);
    }

    ALL();
    r[3].fifo_bytes = 4096;
    r[3].fifo_high_water = 3072;
    CHECK(verdict_of(r, n).verdict == MARVIN_USBTEST_PASS, "FIFO at 75 %");
    r[3].fifo_high_water = 3073;
    CHECK(verdict_of(r, n).verdict == MARVIN_USBTEST_MARGINAL, "FIFO above 75 %");
    ALL();
    r[4].fillq[3] = 1;
    CHECK(verdict_of(r, n).verdict == MARVIN_USBTEST_MARGINAL, "a packet in the top quartile");
    ALL();
    r[6].fillq[3] = 1000;
    r[8].audio_ring_pct = 100;
    CHECK(verdict_of(r, n).verdict == MARVIN_USBTEST_PASS, "full buffers above 28 do not matter");
    ALL();
    r[4].audio_ring_pct = 50;
    CHECK(verdict_of(r, n).verdict == MARVIN_USBTEST_PASS, "ring at 50 %");
    r[4].audio_ring_pct = 51;
    v = verdict_of(r, n);
    CHECK(v.verdict == MARVIN_USBTEST_MARGINAL && !strncmp(v.reason, "audio ring above 50 % at 28 MB/s", 32),
          v.reason);
    /* a fail outranks an earlier marginal */
    r[5].v.video.corrupt = 1;
    CHECK(verdict_of(r, n).verdict == MARVIN_USBTEST_FAIL && verdict_of(r, n).step == 5, "worst wins");

    ALL();
    for (size_t i = 0; i < n; i++)
        r[i].v.video.received = r[i].v.audio.received = 0;
    v = verdict_of(r, n);
    CHECK(v.verdict == MARVIN_USBTEST_NODATA && v.clean_up_to_mbs == 0, "nothing anywhere");
    CHECK(verdict_of(r, 0).verdict == MARVIN_USBTEST_NODATA, "no steps");
    ALL();
    r[6].v.video.received = r[6].v.audio.received = 0;
    v = verdict_of(r, n);
    CHECK(v.verdict == MARVIN_USBTEST_FAIL && v.clean_up_to_mbs == 33, "one step silent");

    ALL();
    r[2].stall_ms = 200;
    r[2].i2c_load = 1;
    v = verdict_of(r, n);
    CHECK(!strcmp(v.reason, "no fault that counts; clean up to 42 MB/s (forced stall 200 ms) (I2C load)"),
          v.reason);

    CHECK(marvin_usbtest_exit_code(MARVIN_USBTEST_PASS) == 0 && marvin_usbtest_exit_code(MARVIN_USBTEST_FAIL) == 4 &&
          marvin_usbtest_exit_code(MARVIN_USBTEST_NODATA) == 5 && marvin_usbtest_exit_code(MARVIN_USBTEST_MARGINAL) == 6,
          "exit codes");
#undef ALL
}

static void test_dropped(void)
{
    static char big[16384];
    marvin_usbtest_result_t r = step(33);
    marvin_usbtest_verdict_t v;
    /* heavy dropping: 100,000 missing, the unit dropped 99,997 of them; the headers saturate */
    r.v.video.missing = 100000;
    r.unit_dropped = 99997;
    r.have_unit_dropped = 1;
    r.header_dropped = 6300;
    marvin_usbtest_verdict(&r, 1, &v);
    marvin_usbtest_report_step(&r, big, sizeof(big));
    CHECK(strstr(big, "100000 missing (3 on USB, unit dropped 99997)") != NULL, "from the register");
    CHECK(strstr(big, "inconsistent") == NULL, "consistent");
    marvin_usbtest_json(NULL, &r, 1, &v, big, sizeof(big));
    CHECK(strstr(big, "\"video_lost_usb\":3,") && strstr(big, "\"video_lost_usb_approximate\":false") &&
          strstr(big, "\"unit_dropped\":99997,\"unit_dropped_read\":true") &&
          strstr(big, "\"unit_dropped_inconsistent\":false"), "JSON exact");

    r.have_unit_dropped = 0;
    r.unit_dropped = 0;
    marvin_usbtest_report_step(&r, big, sizeof(big));
    CHECK(strstr(big, "(about 93700 on USB, unit dropped about 6300 by the packet headers)") != NULL, "fallback");
    marvin_usbtest_json(NULL, &r, 1, &v, big, sizeof(big));
    CHECK(strstr(big, "\"video_lost_usb\":93700,") && strstr(big, "\"video_lost_usb_approximate\":true") &&
          strstr(big, "\"header_dropped\":6300"), "JSON approximate");

    r.have_unit_dropped = 1;
    r.unit_dropped = 100001;
    marvin_usbtest_report_step(&r, big, sizeof(big));
    CHECK(strstr(big, "(0 on USB, unit dropped 100001)") != NULL, "never below 0");
    CHECK(strstr(big, "inconsistent: the unit reports 100001 records dropped, but only 100000 are missing") != NULL,
          "said so");
    marvin_usbtest_json(NULL, &r, 1, &v, big, sizeof(big));
    CHECK(strstr(big, "\"video_lost_usb\":0,") && strstr(big, "\"unit_dropped_inconsistent\":true"), "JSON");
}

static void test_text(void)
{
    char b[64];
    CHECK(marvin_usbtest_json_string("a\"b\\c\n\t\r\x01\xC3\xA9", b, sizeof(b)) == strlen(b), "length");
    CHECK(!strcmp(b, "\"a\\\"b\\\\c\\n\\t\\r\\u0001\xC3\xA9\""), b);
    marvin_usbtest_json_string("a\xE9 b\xC3", b, sizeof(b));
    CHECK(!strcmp(b, "\"a? b?\""), "bytes that are no UTF-8");
    marvin_usbtest_json_string(NULL, b, sizeof(b));
    CHECK(!strcmp(b, "null"), "no string");
    memset(b, 'x', sizeof(b));
    CHECK(marvin_usbtest_json_string("abcdefgh", b, 5) == 10 && !strcmp(b, "\"abc") && b[5] == 'x', "cut off");
    CHECK(marvin_usbtest_json_string("abcdefgh", NULL, 0) == 10, "size only");

    marvin_usbtest_result_t r = step(23);
    r.v.video.missing = 3;
    r.v.video.longest_gap = 3;
    r.data_len = 1426;                  /* 1438 bytes a record: 64 us */
    r.unit_dropped = 1;
    r.have_unit_dropped = 1;
    r.header_dropped = 63;              /* saturated: not used with the register */
    r.v.nfaults = 1;
    r.v.fault[0] = (marvin_usbtest_fault_t){ MARVIN_USBTEST_F_MISSING, 0, 1500, 77, 3 };
    r.start_ms = 1000;
    memset(r.usb_error, 'e', sizeof(r.usb_error));      /* a full field without its 0 */
    marvin_usbtest_verdict_t v = verdict_of(&r, 1);
    marvin_usbtest_info_t info = { .version = "1", .os = "a \"quoted\" OS", .hub_depth = 2, .other_devices = -1 };

    static char big[16384], small[128];
    size_t n = marvin_usbtest_report_step(&r, big, sizeof(big));
    CHECK(n == strlen(big) && n < sizeof(big), "report");
    CHECK(strstr(big, "3 missing (2 on USB, unit dropped 1)") != NULL, "lost on the USB");
    CHECK(strstr(big, "longest 3 (0.2 ms)") != NULL, "gap in ms");
    CHECK(strstr(big, "+0.500 s: video missing at 77, 3") != NULL, "fault line");
    CHECK(marvin_usbtest_report_step(&r, small, sizeof(small)) == n && strlen(small) == 127 &&
          !memcmp(small, big, 127), "report cut off");

    n = marvin_usbtest_report_summary(&r, 1, &v, big, sizeof(big));
    CHECK(n == strlen(big) && strstr(big, "Result: FAIL: video loss at 23 MB/s") != NULL, "summary");

    n = marvin_usbtest_json(&info, &r, 1, &v, big, sizeof(big));
    CHECK(n == strlen(big) && n < sizeof(big), "JSON");
    CHECK(!strncmp(big, "{\"schema\":1,\"tool\":\"MarvinUSBtest\"", 33), "JSON schema");
    CHECK(strstr(big, "\"os\":\"a \\\"quoted\\\" OS\"") != NULL, "JSON escaped");
    CHECK(strstr(big, "\"firmware\":null") != NULL, "JSON unknown");
    CHECK(strstr(big, "\"exit_code\":4") != NULL && strstr(big, "\"video_lost_usb\":2") != NULL, "JSON values");
    CHECK(big[n - 1] == '}', "JSON end");
    CHECK(marvin_usbtest_json(&info, &r, 1, &v, small, sizeof(small)) == n && strlen(small) == 127, "JSON cut off");
    CHECK(marvin_usbtest_json(NULL, &r, 1, &v, NULL, 0) > 0, "JSON size only");
}

int main(void)
{
    test_generator();
    test_patterns_clean();
    test_loss_cut_dup();
    test_corrupt_video();
    test_data_len();
    test_wraps();
    test_corrupt_audio();
    test_delay();
    test_rates();
    test_meter();
    test_status_bits();
    test_record_clock();
    test_record_index();
    test_mark();
    test_new_grades();
    test_verdict();
    test_dropped();
    test_text();
    printf("%s (%d failures)\n", failures ? "FAILED" : "OK", failures);
    return failures != 0;
}
