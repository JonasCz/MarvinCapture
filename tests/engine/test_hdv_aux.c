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

#include "hdv_aux.h"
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

static void ts_header(uint8_t *pkt, int pid, int pusi, int cc)
{
    memset(pkt, 0xFF, HDV_TS_PACKET_SIZE); /* stuffing beyond payload_len */
    pkt[0] = HDV_TS_SYNC_BYTE;
    pkt[1] = (uint8_t)((pusi ? 0x40 : 0) | ((pid >> 8) & 0x1F));
    pkt[2] = (uint8_t)(pid & 0xFF);
    pkt[3] = (uint8_t)(0x10 | (cc & 0x0F)); /* afc = 01 (payload only) */
}

static void put16(uint8_t *b, int v) { b[0] = (uint8_t)(v >> 8); b[1] = (uint8_t)(v & 0xFF); }

static void build_pat(uint8_t *pkt, int pmt_pid)
{
    ts_header(pkt, 0x0000, 1, 0);
    uint8_t *p = pkt + 4;
    p[0] = 0x00; /* pointer_field */
    uint8_t *s = p + 1;
    int section_length = 9 + 1 * 4; /* tsid(2)+ver(1)+secnum(1)+lastsecnum(1)+1 program(4)+crc(4) */
    s[0] = 0x00; /* table_id: PAT */
    s[1] = (uint8_t)(0xB0 | ((section_length >> 8) & 0x0F));
    s[2] = (uint8_t)(section_length & 0xFF);
    put16(s + 3, 1);      /* transport_stream_id */
    s[5] = 0xC1;           /* version/current_next */
    s[6] = 0x00;           /* section_number */
    s[7] = 0x00;           /* last_section_number */
    put16(s + 8, 1);       /* program_number = 1 */
    put16(s + 10, (uint16_t)(0xE000 | (pmt_pid & 0x1FFF))); /* reserved(3)+pmt_pid(13) */
    /* CRC not checked by our parser; leave as zero. */
}

static void build_pmt(uint8_t *pkt, int pmt_pid, int video_pid, int aux_pid, int audio_pid)
{
    ts_header(pkt, pmt_pid, 1, 0);
    uint8_t *p = pkt + 4;
    p[0] = 0x00; /* pointer_field */
    uint8_t *s = p + 1;
    int section_length = 9 + 4 * 5 + 4; /* progno+ver+secnum+lastsec+pcr+proginfolen(9) + 4 streams*5 + crc4 */
    s[0] = 0x02; /* table_id: PMT */
    s[1] = (uint8_t)(0xB0 | ((section_length >> 8) & 0x0F));
    s[2] = (uint8_t)(section_length & 0xFF);
    put16(s + 3, 1);       /* program_number */
    s[5] = 0xC1;
    s[6] = 0x00;
    s[7] = 0x00;
    put16(s + 8, (uint16_t)(0xE000 | (video_pid & 0x1FFF))); /* PCR_PID */
    put16(s + 10, 0);      /* program_info_length = 0 */
    uint8_t *es = s + 12;
    es[0] = 0x02; /* MPEG2 video */
    put16(es + 1, (uint16_t)(0xE000 | (video_pid & 0x1FFF)));
    put16(es + 3, 0);
    es += 5;
    es[0] = 0x03; /* MPEG-1 Layer II audio */
    put16(es + 1, (uint16_t)(0xE000 | (audio_pid & 0x1FFF)));
    put16(es + 3, 0);
    es += 5;
    es[0] = 0xA0; /* AUX-A, the sound's, which a Canon lists first */
    put16(es + 1, (uint16_t)(0xE000 | 0x0815));
    put16(es + 3, 0);
    es += 5;
    es[0] = 0xA1; /* AUX-V */
    put16(es + 1, (uint16_t)(0xE000 | (aux_pid & 0x1FFF)));
    put16(es + 3, 0);
}

static uint32_t encode_gop_time(int drop, int h, int m, int s, int pics, int closed, int broken)
{
    uint32_t v = 0;
    v |= (uint32_t)(drop & 1) << 31;
    v |= (uint32_t)(h & 0x1F) << 26;
    v |= (uint32_t)(m & 0x3F) << 20;
    v |= 1u << 19; /* marker_bit */
    v |= (uint32_t)(s & 0x3F) << 13;
    v |= (uint32_t)(pics & 0x3F) << 7;
    v |= (uint32_t)(closed & 1) << 6;
    v |= (uint32_t)(broken & 1) << 5;
    v |= 0x1F; /* stuffing */
    return v;
}

static void build_video_picture_packet(uint8_t *pkt, int video_pid,
                                        int drop, int h, int m, int s, int pics,
                                        int closed, int broken)
{
    ts_header(pkt, video_pid, 1, 0);
    uint8_t *payload = pkt + 4; /* 184 bytes available */
    /* Minimal PES header: 00 00 01 E0, len(2)=0, flags1=0x80, flags2=0x00, hdl=0x00 */
    uint8_t pes[9] = { 0x00, 0x00, 0x01, 0xE0, 0x00, 0x00, 0x80, 0x00, 0x00 };
    memcpy(payload, pes, sizeof(pes));
    uint8_t *es = payload + sizeof(pes);
    es[0] = 0x00; es[1] = 0x00; es[2] = 0x01; es[3] = 0xB8;
    uint32_t v = encode_gop_time(drop, h, m, s, pics, closed, broken);
    es[4] = (uint8_t)(v >> 24);
    es[5] = (uint8_t)(v >> 16);
    es[6] = (uint8_t)(v >> 8);
    es[7] = (uint8_t)v;
}

/* Ends the PSI section of pkt (pointer_field 0) with its CRC-32. */
static void set_crc(uint8_t *pkt)
{
    uint8_t *s = pkt + 5;
    int section_length = ((s[1] & 0x0F) << 8) | s[2];
    uint32_t crc = hdv_crc32_mpeg(s, (size_t)(3 + section_length - 4));
    uint8_t *c = s + 3 + section_length - 4;
    c[0] = (uint8_t)(crc >> 24); c[1] = (uint8_t)(crc >> 16); c[2] = (uint8_t)(crc >> 8); c[3] = (uint8_t)crc;
}

/* A later PMT with a correct CRC moves the audio and AUX PIDs; the video PID stays; a corrupt
 * one changes nothing; a PAT naming another PMT PID is followed to that PMT. */
static void test_pid_map_follows_pmt(void)
{
    uint8_t pat[HDV_TS_PACKET_SIZE], pmt[HDV_TS_PACKET_SIZE];
    hdv_pid_map_t map;
    memset(&map, 0, sizeof(map));
    map.pmt_pid = map.video_pid = map.aux_pid = map.audio_pid = -1;
    build_pat(pat, 0x0100);
    hdv_scan_pat_pmt(pat, 1, &map);
    build_pmt(pmt, 0x0100, 0x0200, 0x0811, 0x0300);
    hdv_scan_pat_pmt(pmt, 1, &map);
    CHECK(map.audio_pid == 0x0300 && map.aux_pid == 0x0811, "first PMT");

    build_pmt(pmt, 0x0100, 0x0201, 0x0812, 0x0301);
    hdv_scan_pat_pmt(pmt, 1, &map);
    CHECK(map.audio_pid == 0x0300 && map.aux_pid == 0x0811, "a later PMT without a good CRC: ignored");

    set_crc(pmt);
    hdv_scan_pat_pmt(pmt, 1, &map);
    CHECK(map.audio_pid == 0x0301, "a later PMT moves the audio PID");
    CHECK(map.aux_pid == 0x0812, "and the AUX PID");
    CHECK(map.video_pid == 0x0200, "the video PID stays");

    pmt[5 + 12 + 5 + 2] ^= 0x01; /* the audio PID, with a matching CRC */
    set_crc(pmt);
    pmt[1] |= 0x80;               /* but a transport error */
    hdv_scan_pat_pmt(pmt, 1, &map);
    CHECK(map.audio_pid == 0x0301, "a packet with TEI changes nothing");

    build_pat(pat, 0x0101);
    set_crc(pat);
    hdv_scan_pat_pmt(pat, 1, &map);
    CHECK(map.pmt_pid == 0x0101 && !map.pmt_found, "a PAT naming another PMT PID");
    build_pmt(pmt, 0x0101, 0x0200, 0x0813, 0x0302);
    hdv_scan_pat_pmt(pmt, 1, &map);
    CHECK(map.pmt_found && map.audio_pid == 0x0302 && map.aux_pid == 0x0813, "the new PMT");
}

static void test_gop_header_decode(void)
{
    uint8_t pkt[HDV_TS_PACKET_SIZE];
    build_video_picture_packet(pkt, 0x0200, 1, 1, 23, 45, 5, 1, 0);

    hdv_gop_time_t gop;
    int disc = 0;
    int rc = hdv_parse_picture(pkt, 1, 0x0200, &gop, &disc);
    CHECK(rc == 0, "parse should succeed");
    CHECK(gop.found, "GOP header found");
    CHECK(gop.drop_frame == 1, "drop frame flag");
    CHECK(gop.hours == 1 && gop.minutes == 23 && gop.seconds == 45 && gop.pictures == 5,
          "GOP time_code fields");
    CHECK(gop.closed_gop == 1 && gop.broken_link == 0, "closed_gop/broken_link");
    CHECK(disc == 0, "no discontinuity expected");
}

static void test_discontinuity_indicator(void)
{
    uint8_t pkt[HDV_TS_PACKET_SIZE];
    ts_header(pkt, 0x0200, 0, 1);
    pkt[3] = 0x30; /* afc = 11: adaptation + payload */
    pkt[4] = 1;    /* adaptation_field_length */
    pkt[5] = 0x80; /* discontinuity_indicator set */

    CHECK(hdv_ts_discontinuity_count(pkt, 1) == 1, "discontinuity indicator detected");

    uint8_t clean[HDV_TS_PACKET_SIZE];
    ts_header(clean, 0x0200, 0, 1);
    CHECK(hdv_ts_discontinuity_count(clean, 1) == 0, "no false positive without adaptation field");
}

static void test_find_sequence_header(void)
{
    const uint8_t mid[] = { 0x12, 0x34, 0x00, 0x00, 0x01, 0x00, 0x00, 0x08, 0x00, 0x00, 0x01, 0xb8 };
    CHECK(hdv_find_sequence_header(mid, sizeof(mid)) == (size_t)-1, "no sequence header (picture, GOP only)");
    const uint8_t with[] = { 0x55, 0x00, 0x00, 0x01, 0xb5, 0x00, 0x00, 0x01, 0xb3, 0x5a, 0x04 };
    CHECK(hdv_find_sequence_header(with, sizeof(with)) == 5, "sequence header found after other start codes");
    const uint8_t cut[] = { 0x00, 0x00, 0x01 };
    CHECK(hdv_find_sequence_header(cut, sizeof(cut)) == (size_t)-1, "start code cut short");
    CHECK(hdv_find_sequence_header(mid, 0) == (size_t)-1, "empty");
}

/* the latest PAT and PMT, as a file is started with them */
static void test_psi_tracking(void)
{
    hdv_psi_t psi;
    memset(&psi, 0, sizeof(psi));
    uint8_t pkts[5 * HDV_TS_PACKET_SIZE];
    build_video_picture_packet(pkts, 0x0810, 0, 0, 0, 0, 0, 0, 0);
    build_pmt(pkts + 1 * HDV_TS_PACKET_SIZE, 0x0081, 0x0810, 0x0811, 0x0814); /* PAT not yet seen */
    build_pat(pkts + 2 * HDV_TS_PACKET_SIZE, 0x0081);
    build_pmt(pkts + 3 * HDV_TS_PACKET_SIZE, 0x0081, 0x0810, 0x0811, 0x0814);
    build_video_picture_packet(pkts + 4 * HDV_TS_PACKET_SIZE, 0x0810, 0, 0, 0, 0, 0, 0, 0);
    hdv_psi_scan(&psi, pkts, 2);
    CHECK(!psi.pat_valid && !psi.pmt_valid, "a PMT before any PAT is not taken");
    hdv_psi_scan(&psi, pkts, 5);
    CHECK(psi.pat_valid && psi.pmt_pid == 0x0081, "PAT kept, its PMT PID");
    CHECK(psi.pmt_valid, "PMT kept");
    CHECK(!memcmp(psi.pat, pkts + 2 * HDV_TS_PACKET_SIZE, HDV_TS_PACKET_SIZE), "PAT packet as sent");
    CHECK(!memcmp(psi.pmt, pkts + 3 * HDV_TS_PACKET_SIZE, HDV_TS_PACKET_SIZE), "PMT packet as sent");

    /* a newer PMT replaces it */
    uint8_t pmt2[HDV_TS_PACKET_SIZE];
    build_pmt(pmt2, 0x0081, 0x0810, 0x0811, 0x0815);
    hdv_psi_scan(&psi, pmt2, 1);
    CHECK(!memcmp(psi.pmt, pmt2, HDV_TS_PACKET_SIZE), "the latest PMT");

    /* a PAT pointing elsewhere drops the PMT until one on the new PID */
    uint8_t pat2[HDV_TS_PACKET_SIZE];
    build_pat(pat2, 0x0100);
    hdv_psi_scan(&psi, pat2, 1);
    CHECK(psi.pat_valid && psi.pmt_pid == 0x0100 && !psi.pmt_valid, "PMT PID changed: none held");
    hdv_psi_scan(&psi, pkts + 3 * HDV_TS_PACKET_SIZE, 1);
    CHECK(!psi.pmt_valid, "a PMT on the old PID is not taken");

    /* a continuation packet (no payload_unit_start) or another table is not a PAT */
    uint8_t odd[HDV_TS_PACKET_SIZE];
    build_pat(odd, 0x0200);
    odd[1] &= (uint8_t)~0x40;
    hdv_psi_scan(&psi, odd, 1);
    CHECK(psi.pmt_pid == 0x0100, "no payload_unit_start: ignored");
    build_pat(odd, 0x0200);
    odd[5] = 0x42; /* table_id: SDT */
    hdv_psi_scan(&psi, odd, 1);
    CHECK(psi.pmt_pid == 0x0100, "another table on PID 0: ignored");
}

/* MPEG-2 CRC-32: the CRC catalogue's check value for "123456789", and nothing at all. */
static void test_crc32_mpeg(void)
{
    CHECK(hdv_crc32_mpeg((const uint8_t *)"123456789", 9) == 0x0376E6E7u, "CRC-32/MPEG-2 check value");
    CHECK(hdv_crc32_mpeg(NULL, 0) == 0xFFFFFFFFu, "no data: the initial value");
}

/* The SDT's service name of a packet hdv_sdt_packet() made: its length and where it starts (the
 * 0x15 selector included), after checking everything around it. NULL if the layout is wrong. */
static const uint8_t *sdt_name(const uint8_t *pkt, size_t *len)
{
    const uint8_t *s = pkt + 5;
    size_t sl = ((size_t)(s[1] & 0x0F) << 8) | s[2];
    if (5 + 3 + sl > HDV_TS_PACKET_SIZE || hdv_crc32_mpeg(s, 3 + sl) != 0)
        return NULL;
    const uint8_t *d = s + 16, *n = d + 4 + d[3];
    if (n + 1 + n[0] + 4 != s + 3 + sl)
        return NULL;
    if (d[3] != n[0] || memcmp(d + 4, n + 1, n[0]) != 0) /* the provider: the same text */
        return NULL;
    for (const uint8_t *q = s + 3 + sl; q < pkt + HDV_TS_PACKET_SIZE; q++)
        if (*q != 0xFF)
            return NULL;
    *len = n[0];
    return n + 1;
}

static void test_sdt_packet(void)
{
    hdv_psi_t psi;
    memset(&psi, 0, sizeof(psi));
    uint8_t pkt[HDV_TS_PACKET_SIZE];
    CHECK(!hdv_sdt_packet(&psi, "Tape", 0, pkt), "no PAT: no SDT");

    /* a PAT with the NIT (program 0) first, then program 7; transport_stream_id 0x1234 */
    uint8_t pat[HDV_TS_PACKET_SIZE];
    build_pat(pat, 0x0081);
    uint8_t *ps = pat + 5;
    ps[2] = 9 + 2 * 4;
    put16(ps + 3, 0x1234);
    put16(ps + 8, 0);
    put16(ps + 10, 0xE010);
    put16(ps + 12, 7);
    put16(ps + 14, 0xE081);
    hdv_psi_scan(&psi, pat, 1);
    CHECK(psi.pat_valid && psi.pmt_pid == 0x0081, "PAT with the NIT first");
    CHECK(!hdv_sdt_packet(&psi, "", 0, pkt), "empty title: no SDT");
    CHECK(!hdv_sdt_packet(&psi, NULL, 0, pkt), "no title: no SDT");

    const char *title = "Tape 3 \xE2\x80\x93 \xC3\x96sterreich $#"; /* en dash, O umlaut, UTF-8 */
    CHECK(hdv_sdt_packet(&psi, title, 17, pkt), "SDT made");
    CHECK(pkt[0] == 0x47 && pkt[1] == 0x40 && pkt[2] == 0x11 && pkt[3] == 0x11 && pkt[4] == 0,
          "TS header: PID 0x11, section start, payload only, cc 17 & 15, pointer_field 0");
    const uint8_t *s = pkt + 5;
    CHECK(s[0] == 0x42 && (s[1] & 0xF0) == 0xF0, "table_id: SDT actual, section syntax");
    CHECK(s[3] == 0x12 && s[4] == 0x34, "transport_stream_id: the PAT's");
    CHECK(s[5] == 0xC1 && s[6] == 0 && s[7] == 0, "version 0, current, one section");
    CHECK(s[8] == 0xFF && s[9] == 0x01 && s[10] == 0xFF, "original_network_id 0xFF01");
    CHECK(s[11] == 0 && s[12] == 7, "service_id: the PAT's program, not the NIT");
    CHECK(s[13] == 0xFC && (s[14] >> 5) == 4 && !(s[14] & 0x10), "no EIT, running, not scrambled");
    const uint8_t *d = s + 16;
    CHECK(((size_t)(s[14] & 0x0F) << 8 | s[15]) == 2u + d[1], "one descriptor in the loop");
    CHECK(d[0] == 0x48 && d[2] == 0x01, "service_descriptor, digital television");
    CHECK(d[3] == 1 + strlen(title) && d[4] == 0x15 && !memcmp(d + 5, title, strlen(title)),
          "provider: the title too, 0x15 UTF-8");
    size_t nl = 0;
    const uint8_t *n = sdt_name(pkt, &nl);
    CHECK(n && nl == 1 + strlen(title) && n[0] == 0x15 && !memcmp(n + 1, title, strlen(title)),
          "service name: 0x15 then the title as it is (CRC, lengths and stuffing right)");

    /* too long for one packet: cut, never inside a character */
    char lng[256];
    size_t k = 0;
    lng[k++] = 'x'; /* the characters start at odd offsets, so byte 78 is inside one */
    while (k + 2 < sizeof(lng)) {
        lng[k++] = (char)0xC3;
        lng[k++] = (char)0x96;
    }
    lng[k] = 0;
    CHECK(hdv_sdt_packet(&psi, lng, 0, pkt), "long title: SDT made");
    n = sdt_name(pkt, &nl);
    CHECK(n && nl == 1 + 77 && !memcmp(n + 1, lng, 77),
          "two-byte characters: 38 whole ones behind the x (78 bytes of room after the 0x15)");
    memset(lng, 'A', sizeof(lng) - 1);
    lng[sizeof(lng) - 1] = 0;
    CHECK(hdv_sdt_packet(&psi, lng, 0, pkt), "long ASCII title: SDT made");
    n = sdt_name(pkt, &nl);
    CHECK(n && nl == 1 + 78, "ASCII: the room filled");
    CHECK(HDV_SDT_TEXT_ROOM == 2 * (1 + 78), "the room: provider and name with their selectors");
    lng[78] = 0;
    CHECK(hdv_sdt_packet(&psi, lng, 0, pkt), "title of 78 bytes: SDT made");
    n = sdt_name(pkt, &nl);
    CHECK(n && nl == 1 + 78 && !memcmp(n + 1, lng, 78), "78 bytes: not cut");
}

/* The stream's own SDT left out of a unit: the other packets, in their order. */
static void test_drop_pid(void)
{
    uint8_t pkts[5 * HDV_TS_PACKET_SIZE], out[5 * HDV_TS_PACKET_SIZE];
    const int pids[5] = { 0x11, 0x0810, 0x0011, 0x0814, 0x0011 };
    for (int i = 0; i < 5; i++) {
        ts_header(pkts + i * HDV_TS_PACKET_SIZE, pids[i], 0, i);
        pkts[i * HDV_TS_PACKET_SIZE + 4] = (uint8_t)i; /* which one it was */
    }
    CHECK(hdv_ts_count_pid(pkts, 5, 0x11) == 3 && hdv_ts_count_pid(pkts, 5, 0x0810) == 1, "count");
    CHECK(hdv_ts_count_pid(pkts, 0, 0x11) == 0, "count: none");
    CHECK(hdv_ts_drop_pid(pkts, 5, 0x11, out) == 2, "two left");
    CHECK(!memcmp(out, pkts + 1 * HDV_TS_PACKET_SIZE, HDV_TS_PACKET_SIZE) &&
          !memcmp(out + HDV_TS_PACKET_SIZE, pkts + 3 * HDV_TS_PACKET_SIZE, HDV_TS_PACKET_SIZE),
          "video, then audio, as they came");
    CHECK(hdv_ts_drop_pid(pkts, 5, 0x0812, out) == 5 && !memcmp(out, pkts, sizeof(pkts)),
          "no packet on the PID: all of them");
    CHECK(hdv_ts_drop_pid(pkts, 5, 0x11, pkts) == 2 && pkts[4] == 1 &&
          pkts[HDV_TS_PACKET_SIZE + 4] == 3, "in place");
}

/* AUX-V as a Canon HV10 sent it (a tape of 2008-02-16), the first PES packet of a capture: the video
 * frame pack, a NO INFO pack and a DV multi-pack. */
static const uint8_t k_auxv[87] = {
    0x00, 0x00, 0x01, 0xbf, 0x00, 0x51, 0x44, 0x39, 0xd8, 0xf7, 0x02, 0x03, 0x01, 0x3c, 0x62, 0x06, 0x20, 0x71,
    0x7a, 0x03, 0x00, 0x43, 0x16, 0xa0, 0x05, 0x38, 0x04, 0x33, 0x24, 0xf4, 0x00, 0xc0, 0x01, 0x46, 0x04, 0x63,
    0x07, 0xc0, 0xc8, 0x90, 0xc0, 0xc1, 0xd6, 0xe2, 0x08, 0xff, 0xd4, 0x83, 0xd6, 0x30, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x3f, 0xff, 0xff, 0xff, 0xff, 0x48, 0x0f,
    0x70, 0xc7, 0xf7, 0xff, 0xff, 0x71, 0xff, 0xff, 0xff, 0xff, 0x7f, 0xff, 0xff, 0x33, 0x82 };

static void test_auxv_parse(void)
{
    hdv_auxv_t a;
    CHECK(hdv_auxv_parse(k_auxv, sizeof(k_auxv), &a), "auxv: a camera's packet");
    CHECK(a.dts == 58356000 && !a.rec_start, "auxv: DTS, no rec start");
    CHECK(a.tc_valid && a.hours == 0 && a.minutes == 10 && a.seconds == 48 && a.frames == 0 && !a.drop_frame,
          "auxv: timecode 00:10:48:00 (its flag is no drop frame at 25 Hz)");
    CHECK(a.date_valid && a.year == 2008 && a.month == 2 && a.day == 16, "auxv: 2008-02-16");
    CHECK(a.time_valid && a.hour == 16 && a.minute == 3 && a.second == 54, "auxv: 16:03:54");

    uint8_t b[sizeof(k_auxv)];
    memcpy(b, k_auxv, sizeof(b));
    b[6 + 43] = 0x10;
    CHECK(hdv_auxv_parse(b, sizeof(b), &a) && a.rec_start, "auxv: rec start");
    memcpy(b, k_auxv, sizeof(b));
    b[6 + 30] = 0;
    CHECK(hdv_auxv_parse(b, sizeof(b), &a) && !a.tc_valid && !a.date_valid && !a.time_valid,
          "auxv: parts the camera marked as not valid");
    memcpy(b, k_auxv, sizeof(b));
    b[6 + 32] = 0xFF; b[6 + 37] = 0xFF; b[6 + 42] = 0xFF;
    CHECK(hdv_auxv_parse(b, sizeof(b), &a) && !a.tc_valid && !a.date_valid && !a.time_valid, "auxv: no such values");
    memcpy(b, k_auxv, sizeof(b));
    b[6 + 21] = 0x34;       /* 29.97 Hz: the drop frame flag counts */
    b[6 + 31] = 0xE9;
    CHECK(hdv_auxv_parse(b, sizeof(b), &a) && a.tc_valid && a.frames == 29 && a.drop_frame, "auxv: drop frame");
    CHECK(!hdv_auxv_parse(k_auxv, sizeof(k_auxv) - 1, &a), "auxv: cut short");
    memcpy(b, k_auxv, sizeof(b));
    b[7] = 0xF0;            /* a pack longer than the packet */
    CHECK(!hdv_auxv_parse(b, sizeof(b), &a), "auxv: a length that cannot be");
}

/* The PES as TS packets with n bytes of it in the first one. */
static int auxv_ts(uint8_t *out, size_t first, int cc)
{
    size_t at = 0;
    int k = 0;
    while (at < sizeof(k_auxv)) {
        uint8_t *p = out + k * HDV_TS_PACKET_SIZE;
        size_t n = k == 0 ? first : sizeof(k_auxv) - at;
        memset(p, 0xFF, HDV_TS_PACKET_SIZE);
        p[0] = 0x47; p[1] = (uint8_t)((k ? 0 : 0x40) | 0x08); p[2] = 0x11; p[3] = (uint8_t)(0x30 | ((cc + k) & 15));
        p[4] = (uint8_t)(183 - n); p[5] = 0;
        memcpy(p + HDV_TS_PACKET_SIZE - n, k_auxv + at, n);
        at += n;
        k++;
    }
    return k;
}

static void test_auxv_reader(void)
{
    static hdv_auxv_reader_t r;
    uint8_t ts[4 * HDV_TS_PACKET_SIZE];
    memset(&r, 0, sizeof(r));
    CHECK(!hdv_auxv_find(&r, 58356000), "auxv: nothing read yet");
    int n = auxv_ts(ts, sizeof(k_auxv), 3);
    hdv_auxv_feed(&r, ts, (size_t)n, 0x0820);
    CHECK(r.n == 0, "auxv: another PID");
    hdv_auxv_feed(&r, ts, (size_t)n, -1);
    CHECK(hdv_auxv_find(&r, 58356000) && !hdv_auxv_find(&r, 58356001), "auxv: found by its DTS");
    memset(&r, 0, sizeof(r));
    n = auxv_ts(ts, 40, 15);
    CHECK(n == 2, "two packets");
    hdv_auxv_feed(&r, ts, 1, 0x0811);
    CHECK(r.n == 0, "auxv: half of it");
    hdv_auxv_feed(&r, ts + HDV_TS_PACKET_SIZE, 1, 0x0811);
    CHECK(r.n == 1, "auxv: in two packets");
    memset(&r, 0, sizeof(r));
    ts[HDV_TS_PACKET_SIZE + 3] ^= 1;
    hdv_auxv_feed(&r, ts, 2, 0x0811);
    CHECK(r.n == 0, "auxv: a packet lost in between");
    n = auxv_ts(ts, sizeof(k_auxv), 0);
    ts[1] |= 0x80;
    hdv_auxv_feed(&r, ts, (size_t)n, 0x0811);
    CHECK(r.n == 0, "auxv: flagged as damaged");
}

int main(void)
{
    test_auxv_parse();
    test_auxv_reader();
    test_crc32_mpeg();
    test_drop_pid();
    test_sdt_packet();
    test_find_sequence_header();
    test_psi_tracking();
    test_pid_map_follows_pmt();
    test_gop_header_decode();
    test_discontinuity_indicator();

    if (g_failures == 0) {
        printf("test_hdv_aux: all tests passed\n");
        return 0;
    }
    printf("test_hdv_aux: %d failure(s)\n", g_failures);
    return g_failures;
}
