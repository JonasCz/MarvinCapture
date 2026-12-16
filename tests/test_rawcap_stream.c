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

/* rawcap_stream.c: pack/unpack round trips at 8/7/6 bits, header fields, sequence gaps, drops,
 * audio packets. */

#include "pinnacle_rawcap.h"
#include "rawcap_stream.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

typedef struct {
    uint8_t video[4096];
    size_t nvideo;
    uint64_t gap_pairs;
    int gaps, seq_gaps;
    int16_t audio[RAWCAP_AUDIO_FRAMES * 2];
    size_t frames;
    uint32_t ts;
} cap_t;

static void on_video(void *u, const uint8_t *s, size_t n)
{
    cap_t *c = u;
    if (c->nvideo + n <= sizeof(c->video)) {
        memcpy(c->video + c->nvideo, s, n);
        c->nvideo += n;
    }
}
static void on_gap(void *u, uint64_t pairs, int sat) { cap_t *c = u; (void)sat; c->gap_pairs += pairs; c->gaps++; }
static void on_audio(void *u, const int16_t *lr, size_t frames, uint32_t ts)
{
    cap_t *c = u;
    memcpy(c->audio, lr, frames * 4);
    c->frames = frames;
    c->ts = ts;
}
static void on_seq(void *u, uint32_t e, uint32_t g) { cap_t *c = u; (void)e; (void)g; c->seq_gaps++; }

static void test_roundtrip(int bits, uint8_t fmt)
{
    size_t n = rawcap_fmt_samples(fmt);
    CHECK(rawcap_fmt_bits(fmt) == bits);
    CHECK(n * (size_t)bits == RAWCAP_PAYLOAD * 8);
    uint8_t s[RAWCAP_MAX_SAMPLES], pkt[RAWCAP_PACKET];
    for (size_t i = 0; i < n; i++)
        s[i] = (uint8_t)((i * 37 + 11) & 0xff);
    rawcap_build_header(pkt, 'V', fmt, 7, 0);
    CHECK(rawcap_pack(s, n, bits, pkt + RAWCAP_HEADER) == RAWCAP_PAYLOAD);

    cap_t c;
    memset(&c, 0, sizeof(c));
    rawcap_sink_t sink = { on_video, on_gap, on_audio, on_seq, &c };
    rawcap_parser_t p;
    rawcap_parser_init(&p, &sink);
    CHECK(rawcap_parse_packet(&p, pkt) == 0);
    CHECK(c.nvideo == n);
    int bad = 0;
    for (size_t i = 0; i < n; i++)
        if (c.video[i] != (uint8_t)(s[i] >> (8 - bits) << (8 - bits)))
            bad++;
    CHECK(bad == 0);
    CHECK(p.fmt == fmt);
}

static void test_bitorder(void)
{
    /* 6 bits, MSB first: samples 0x3f<<2, 0, 0x15<<2, 0x2a<<2 -> 111111 000000 010101 101010 */
    uint8_t s[4] = { 0xfc, 0x00, 0x54, 0xa8 }, out[3];
    CHECK(rawcap_pack(s, 4, 6, out) == 3);
    CHECK(out[0] == 0xfc && out[1] == 0x05 && out[2] == 0x6a);
}

static void test_stream(void)
{
    cap_t c;
    memset(&c, 0, sizeof(c));
    rawcap_sink_t sink = { on_video, on_gap, on_audio, on_seq, &c };
    rawcap_parser_t p;
    rawcap_parser_init(&p, &sink);
    uint8_t pkt[RAWCAP_PACKET];

    memset(pkt, 0, sizeof(pkt));
    rawcap_build_header(pkt, 'V', 0, 100, 0);
    CHECK(rawcap_parse_packet(&p, pkt) == 0);
    rawcap_build_header(pkt, 'V', RAWCAP_FLAG_VDROP, 101, 5);
    CHECK(rawcap_parse_packet(&p, pkt) == 0);
    CHECK(c.gaps == 1 && c.gap_pairs == 5 && p.dropped_pairs == 5);
    CHECK(c.seq_gaps == 0);
    CHECK(p.fmt == 0);

    /* audio: ts and samples little-endian */
    memset(pkt, 0, sizeof(pkt));
    rawcap_build_header(pkt, 'A', 0, 102, RAWCAP_AUDIO_FRAMES);
    uint8_t *a = pkt + RAWCAP_HEADER;
    a[0] = 0x78; a[1] = 0x56; a[2] = 0x34; a[3] = 0x12;
    a[4] = 0x34; a[5] = 0x12;           /* L0 = 0x1234 */
    a[6] = 0xff; a[7] = 0xff;           /* R0 = -1 */
    CHECK(rawcap_parse_packet(&p, pkt) == 0);
    CHECK(c.frames == RAWCAP_AUDIO_FRAMES && c.ts == 0x12345678u);
    CHECK(c.audio[0] == 0x1234 && c.audio[1] == -1);

    /* lost packets: 103 and 104 missing */
    rawcap_build_header(pkt, 'V', 0, 105, 0);
    CHECK(rawcap_parse_packet(&p, pkt) == 0);
    CHECK(c.seq_gaps == 1 && p.lost_packets == 2);

    /* garbage */
    pkt[0] = 0x00;
    CHECK(rawcap_parse_packet(&p, pkt) == -1);
    CHECK(p.bad_packets == 1);

    /* wrap of the 32-bit sequence */
    rawcap_parser_init(&p, &sink);
    c.seq_gaps = 0;
    rawcap_build_header(pkt, 'V', 0, 0xffffffffu, 0);
    CHECK(rawcap_parse_packet(&p, pkt) == 0);
    rawcap_build_header(pkt, 'V', 0, 0, 0);
    CHECK(rawcap_parse_packet(&p, pkt) == 0);
    CHECK(c.seq_gaps == 0);
}

/* --free-run: SAA7113 0x08 with HPLL (bit 2) set, the rest as the analog setting */
static void test_free_run_reg(void)
{
    pinnacle_rawcap_config_t cfg;
    pinnacle_rawcap_config_defaults(&cfg);
    uint8_t locked = pinnacle_rawcap_saa_reg08(&cfg);
    CHECK(!(locked & 0x04));
    cfg.free_run = 1;
    CHECK(pinnacle_rawcap_saa_reg08(&cfg) == (locked | 0x04));
}

int main(void)
{
    test_free_run_reg();
    test_roundtrip(8, 0);
    test_roundtrip(7, 1);
    test_roundtrip(6, 2);
    test_roundtrip(6, 2 | RAWCAP_FMT_ROUND | RAWCAP_FMT_DECIMATE);
    test_bitorder();
    test_stream();
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("test_rawcap_stream: ok\n");
    return 0;
}
