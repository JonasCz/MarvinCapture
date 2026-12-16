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

#include "rawcap_stream.h"

#include <string.h>

int rawcap_fmt_bits(uint8_t fmt)
{
    switch (fmt & RAWCAP_FMT_DEPTH_MASK) {
    case 1: return 7;
    case 2: return 6;
    default: return 8;
    }
}

size_t rawcap_fmt_samples(uint8_t fmt)
{
    return (size_t)RAWCAP_PAYLOAD * 8 / (size_t)rawcap_fmt_bits(fmt);
}

uint8_t rawcap_reduce(uint8_t v, uint8_t fmt)
{
    int bits = rawcap_fmt_bits(fmt), sh = 8 - bits;
    if (!sh)
        return v;
    unsigned r = (fmt & RAWCAP_FMT_ROUND) ? ((unsigned)v + (1u << (sh - 1))) >> sh : (unsigned)v >> sh;
    unsigned max = (1u << bits) - 1;
    return (uint8_t)((r > max ? max : r) << sh);
}

size_t rawcap_unpack(const uint8_t *payload, int bits, uint8_t *out)
{
    if (bits == 8) {
        memcpy(out, payload, RAWCAP_PAYLOAD);
        return RAWCAP_PAYLOAD;
    }
    size_t n = 0;
    uint32_t acc = 0;
    int nb = 0;
    const uint32_t mask = (1u << bits) - 1;
    for (size_t i = 0; i < RAWCAP_PAYLOAD; i++) {
        acc = (acc << 8) | payload[i];
        nb += 8;
        while (nb >= bits) {
            nb -= bits;
            out[n++] = (uint8_t)(((acc >> nb) & mask) << (8 - bits));
        }
    }
    return n;
}

size_t rawcap_pack(const uint8_t *samples, size_t n, int bits, uint8_t *out)
{
    size_t o = 0;
    uint32_t acc = 0;
    int nb = 0;
    for (size_t i = 0; i < n; i++) {
        acc = (acc << bits) | (uint32_t)(samples[i] >> (8 - bits));
        nb += bits;
        while (nb >= 8) {
            nb -= 8;
            out[o++] = (uint8_t)(acc >> nb);
        }
    }
    return o;
}

void rawcap_build_header(uint8_t *pkt, char type, uint8_t flags_fmt, uint32_t seq, uint16_t extra)
{
    pkt[0] = (uint8_t)type;
    pkt[1] = flags_fmt;
    pkt[2] = (uint8_t)seq;
    pkt[3] = (uint8_t)(seq >> 8);
    pkt[4] = (uint8_t)(seq >> 16);
    pkt[5] = (uint8_t)(seq >> 24);
    pkt[6] = (uint8_t)extra;
    pkt[7] = (uint8_t)(extra >> 8);
}

void rawcap_parser_init(rawcap_parser_t *p, const rawcap_sink_t *sink)
{
    memset(p, 0, sizeof(*p));
    if (sink)
        p->sink = *sink;
}

static uint32_t rd32(const uint8_t *b)
{
    return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

int rawcap_parse_packet(rawcap_parser_t *p, const uint8_t *pkt)
{
    if (pkt[0] != 'V' && pkt[0] != 'A') {
        p->bad_packets++;
        return -1;
    }
    uint32_t seq = rd32(pkt + 2);
    if (p->have_seq && seq != p->next_seq) {
        p->seq_gaps++;
        p->lost_packets += (uint32_t)(seq - p->next_seq);
        if (p->sink.seq_gap)
            p->sink.seq_gap(p->sink.user, p->next_seq, seq);
    }
    p->have_seq = 1;
    p->next_seq = seq + 1;
    p->packets++;
    if (pkt[1] & RAWCAP_FLAG_AOVF)
        p->audio_overflow = 1;
    uint16_t extra = (uint16_t)(pkt[6] | pkt[7] << 8);

    if (pkt[0] == 'A') {
        p->audio_packets++;
        int16_t lr[RAWCAP_AUDIO_FRAMES * 2];
        const uint8_t *s = pkt + RAWCAP_HEADER + 4;
        for (int i = 0; i < RAWCAP_AUDIO_FRAMES * 2; i++)
            lr[i] = (int16_t)(s[2 * i] | s[2 * i + 1] << 8);
        p->audio_frames += RAWCAP_AUDIO_FRAMES;
        if (p->sink.audio)
            p->sink.audio(p->sink.user, lr, RAWCAP_AUDIO_FRAMES, rd32(pkt + RAWCAP_HEADER));
        return 0;
    }

    uint8_t fmt = pkt[1] & 0x3f;
    if (p->have_fmt && fmt != p->fmt)
        p->format_changed = 1;
    p->have_fmt = 1;
    p->fmt = fmt;
    p->video_packets++;
    if (extra) {
        p->dropped_pairs += extra;
        if (extra == 0xffff)
            p->drop_saturated++;
        if (p->sink.video_gap)
            p->sink.video_gap(p->sink.user, extra, extra == 0xffff);
    }
    uint8_t out[RAWCAP_MAX_SAMPLES];
    size_t n = rawcap_unpack(pkt + RAWCAP_HEADER, rawcap_fmt_bits(fmt), out);
    p->video_samples += n;
    if (p->sink.video)
        p->sink.video(p->sink.user, out, n);
    return 0;
}
