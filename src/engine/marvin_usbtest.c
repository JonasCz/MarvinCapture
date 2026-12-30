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

/* The USB stress test's host side (marvin_usbtest.h): generator reference, verifier, delay, rates,
 * verdict and reports. */

#include "marvin_usbtest.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define SEED          0x1D872B41u
#define CONFIRM_MAX   (1u << 20)    /* records: how far the next record may be past a pending one */
#define AGREE_MIN     8             /* of 15 samples: enough to know a damaged packet's position */

static void put16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static uint32_t get16(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, v);
    put16(p + 2, v >> 16);
}

static uint32_t get32(const uint8_t *p)
{
    return get16(p) | get16(p + 2) << 16;
}

/* ---- the generator's reference ---- */

static void crc_table(uint32_t t[256])
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1u) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
        t[i] = c;
    }
}

static void fill(const uint32_t t[256], uint8_t *data, size_t n, unsigned pattern, uint32_t counter)
{
    switch (pattern) {
    case MARVIN_USBTEST_PAT_PRBS: {
        uint32_t s = counter ^ SEED;
        for (size_t i = 0; i < n; i++) {
            data[i] = (uint8_t)s;
            s = (s >> 8) ^ t[s & 255u];
        }
        break;
    }
    case MARVIN_USBTEST_PAT_SWITCH:
        for (size_t i = 0; i < n; i++)
            data[i] = (i & 1u) ? 0xFF : 0x00;
        break;
    case MARVIN_USBTEST_PAT_COUNT:
        for (size_t i = 0; i < n; i++)
            data[i] = (uint8_t)(counter + (uint32_t)i);
        break;
    default:
        memset(data, 0, n);
        break;
    }
}

void marvin_usbtest_data_fill(uint8_t *data, size_t n, unsigned pattern, uint32_t counter)
{
    uint32_t t[256];
    crc_table(t);
    fill(t, data, n, pattern, counter);
}

size_t marvin_usbtest_record_build(uint8_t *out, unsigned flags, unsigned pattern, uint32_t counter,
                                   uint16_t sample_index, uint32_t dev_time, size_t data_len)
{
    if (data_len > MARVIN_USBTEST_DATA_MAX)
        data_len = MARVIN_USBTEST_DATA_MAX;
    if (flags & MARVIN_USBTEST_REC_CUT)
        data_len = 0;
    out[0] = (uint8_t)((flags & (MARVIN_USBTEST_REC_CUT | MARVIN_USBTEST_REC_PHASE_B)) | (pattern & 3u) << 4);
    put32(out + 1, counter);
    put16(out + 5, sample_index);
    put16(out + 7, dev_time);
    out[9] = (uint8_t)(dev_time >> 16);
    if (data_len)
        marvin_usbtest_data_fill(out + MARVIN_USBTEST_RECORD_HEADER, data_len, pattern, counter);
    return MARVIN_USBTEST_RECORD_HEADER + data_len;
}

static uint16_t audio_left(uint32_t n)
{
    return (uint16_t)n;
}

static uint16_t audio_right(uint32_t n)
{
    uint16_t swapped = (uint16_t)((n & 0xFFu) << 8 | (n >> 8 & 0xFFu));
    return (uint16_t)(~swapped ^ (n >> 16));
}

void marvin_usbtest_audio_build(uint8_t out[MARVIN_USBTEST_AUDIO_BYTES], unsigned status, uint32_t first_sample)
{
    out[0] = MARVIN_USBTEST_AUDIO_MAGIC;
    out[1] = (uint8_t)status;
    put16(out + 2, first_sample);
    for (unsigned k = 0; k < MARVIN_USBTEST_AUDIO_SAMPLES; k++) {
        put16(out + 4 + 4 * k, audio_left(first_sample + k));
        put16(out + 6 + 4 * k, audio_right(first_sample + k));
    }
}

/* ---- the delivery delay ---- */

void marvin_usbtest_delay_reset(marvin_usbtest_delay_t *d)
{
    memset(d, 0, sizeof(*d));
}

uint64_t marvin_usbtest_delay_add(marvin_usbtest_delay_t *d, uint32_t dev24, uint64_t now_ms)
{
    dev24 &= 0xFFFFFFu;
    if (!d->have) {
        d->have = 1;
        d->ticks = dev24;
    } else {
        /* of the steps the 24 bits allow, the one nearest the host's (187.5 ticks per ms) */
        int64_t est = now_ms > d->last_ms ? (int64_t)((now_ms - d->last_ms) * 375u / 2u) : 0;
        int64_t raw = (int64_t)((dev24 - d->last24) & 0xFFFFFFu);
        int64_t x = est - raw + (1 << 23);
        int64_t wraps = x >= 0 ? x >> 24 : -1;
        d->ticks += raw + wraps * (1 << 24);
    }
    d->last24 = dev24;
    d->last_ms = now_ms;

    int64_t delay = (int64_t)now_ms * 1000 - d->ticks * 16 / 3;     /* + an unknown constant */
    uint64_t sec = now_ms / 1000u;
    unsigned b = (unsigned)(sec % MARVIN_USBTEST_DELAY_BUCKETS);
    if (d->sec[b] != sec + 1 || delay < d->min[b]) {
        d->sec[b] = sec + 1;
        d->min[b] = delay;
    }
    int64_t min = delay;
    for (unsigned i = 0; i < MARVIN_USBTEST_DELAY_BUCKETS; i++)
        if (d->sec[i] && d->sec[i] + MARVIN_USBTEST_DELAY_BUCKETS > sec + 1 && d->min[i] < min)
            min = d->min[i];
    return (uint64_t)(delay - min);
}

/* ---- the verifier ---- */

void marvin_usbtest_init(marvin_usbtest_t *ctx, unsigned pattern, unsigned data_len)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->pattern = pattern & 3u;
    ctx->data_len = data_len;
    crc_table(ctx->table);
}

void marvin_usbtest_reset(marvin_usbtest_t *ctx)
{
    int expect = ctx->expect, burst = ctx->burst;
    unsigned period = ctx->audio_period;
    marvin_usbtest_init(ctx, ctx->pattern, ctx->data_len);
    if (expect)
        marvin_usbtest_expect(ctx, burst, period);
}

void marvin_usbtest_expect(marvin_usbtest_t *ctx, int burst, unsigned audio_period)
{
    ctx->expect = 1;
    ctx->burst = burst;
    ctx->audio_period = audio_period;
}

/* At or a little past the mark (the counters wrap; far behind is not past). */
#define PAST_MAX 0x100000u
static int reached(uint32_t pos, uint32_t mark)
{
    return (uint32_t)(pos - mark) < PAST_MAX;
}

void marvin_usbtest_set_mark(marvin_usbtest_t *ctx, uint32_t records, uint32_t samples)
{
    ctx->marked = 1;
    ctx->mark_records = records;
    ctx->mark_samples = samples;
    ctx->past_mark = (ctx->next_record != records && reached(ctx->next_record, records)) ||
                     (samples && ctx->next_sample != samples && reached(ctx->next_sample, samples));
}

int marvin_usbtest_passed(const marvin_usbtest_t *ctx, int audio)
{
    return ctx->marked && reached(ctx->next_record, ctx->mark_records) &&
           (!audio || reached(ctx->next_sample, ctx->mark_samples));
}

static void add_fault(marvin_usbtest_t *ctx, unsigned kind, unsigned audio, uint64_t now_ms, uint32_t pos,
                      uint64_t amount)
{
    if (ctx->stats.nfaults >= MARVIN_USBTEST_FAULTS)
        return;
    marvin_usbtest_fault_t *f = &ctx->stats.fault[ctx->stats.nfaults++];
    f->kind = (uint8_t)kind;
    f->audio = (uint8_t)audio;
    f->now_ms = now_ms;
    f->pos = pos;
    f->amount = amount > UINT32_MAX ? UINT32_MAX : (uint32_t)amount;
}

static void diff_byte(marvin_usbtest_diff_t *d, uint32_t off, unsigned got, unsigned want)
{
    unsigned x = got ^ want;
    if (!x)
        return;
    if (!d->bytes || off < d->first)
        d->first = off;
    d->bytes++;
    for (unsigned b = 0; b < 8; b++)
        d->bits[b] += x >> b & 1u;
}

static void diff_block(marvin_usbtest_diff_t *d, uint32_t base, const uint8_t *got, const uint8_t *want, size_t n)
{
    if (!n || !memcmp(got, want, n))
        return;
    for (size_t i = 0; i < n; i++)
        diff_byte(d, base + (uint32_t)i, got[i], want[i]);
}

static void diff_add(marvin_usbtest_diff_t *d, const marvin_usbtest_diff_t *o)
{
    if (!o->bytes)
        return;
    if (!d->bytes || o->first < d->first)
        d->first = o->first;
    d->bytes += o->bytes;
    for (unsigned b = 0; b < 8; b++)
        d->bits[b] += o->bits[b];
}

static void add_corrupt(marvin_usbtest_t *ctx, marvin_usbtest_counts_t *c, unsigned audio, uint32_t pos,
                        const marvin_usbtest_diff_t *d, uint64_t now_ms)
{
    c->corrupt++;
    c->corrupt_bytes += d->bytes;
    for (unsigned b = 0; b < 8; b++)
        c->bit_errors[b] += d->bits[b];
    if (!c->have_first_corrupt) {
        c->have_first_corrupt = 1;
        c->first_corrupt_pos = pos;
        c->first_corrupt_offset = d->first;
    }
    add_fault(ctx, MARVIN_USBTEST_F_CORRUPT, audio, now_ms, pos, d->bytes);
}

static void add_gap(marvin_usbtest_t *ctx, marvin_usbtest_counts_t *c, unsigned audio, unsigned kind, uint32_t pos,
                    uint32_t amount, uint64_t now_ms)
{
    c->missing += amount;
    c->gap_events++;
    if (amount > c->longest_gap)
        c->longest_gap = amount;
    add_fault(ctx, kind, audio, now_ms, pos, amount);
}

/* The record's device time and sample index after p: the offset of the field that does not fit, 0 if both
 * do (then *next is the state with this record). The index is held against all the time since the first
 * record, not since p: a stuck or slow index adds up. */
static unsigned clock_bad(const marvin_usbtest_t *ctx, const marvin_usbtest_clock_t *p, uint32_t counter,
                          uint32_t time24, uint16_t index, marvin_usbtest_clock_t *next)
{
    /* ticks of 256 clocks: 187,500 a second. 15 s covers a unit waiting out the longest forced stall */
    uint32_t dt = (time24 - p->time24) & 0xFFFFFFu;
    uint64_t limit = 15u * 187500u + (uint64_t)(counter - p->counter) * 188u;
    if (dt >= (1u << 23) || dt > limit)
        return 7;
    *next = (marvin_usbtest_clock_t){ 1, 1, counter, time24, index, p->ticks + dt, p->samples };
    if (!ctx->audio_period)
        return 0;
    int64_t want = (int64_t)(next->ticks * 256u / ctx->audio_period);
    /* the 16 bits' step, taken as the one nearest to what the time says */
    int64_t step = want - p->samples;
    step += (int16_t)(uint16_t)((uint16_t)(index - p->index) - (uint16_t)step);
    next->samples = p->samples + step;
    int64_t off = next->samples - want;
    int64_t tol = 512u / ctx->audio_period + 4;     /* the time's steps at both ends */
    return off > tol || off < -tol ? 5 : 0;
}

/* Checks the two header fields, and remembers them. While no record has agreed with the first one, a
 * record that does not fit it may fit the last one that did not (the first was the bad one). */
static unsigned check_clock(marvin_usbtest_t *ctx, uint32_t counter, uint32_t time24, uint16_t index)
{
    marvin_usbtest_clock_t here = { 1, 0, counter, time24, index, 0, 0 }, next, other;
    if (!ctx->audio_period && index)
        return 5;
    if (!ctx->clock.valid) {
        ctx->clock = here;
        return 0;
    }
    unsigned bad = clock_bad(ctx, &ctx->clock, counter, time24, index, &next);
    if (bad && !ctx->clock.confirmed && ctx->clock_cand.valid &&
        !clock_bad(ctx, &ctx->clock_cand, counter, time24, index, &other)) {
        next = other;
        bad = 0;
    }
    if (bad)
        ctx->clock_cand = here;
    else
        ctx->clock = next;
    return bad;
}

/* A position past the mark: only what is missing below the mark counts. */
static int past_the_mark(marvin_usbtest_t *ctx, uint32_t counter, uint64_t now_ms)
{
    if (!ctx->marked || !reached(counter, ctx->mark_records))
        return 0;
    if (!reached(ctx->next_record, ctx->mark_records))
        add_gap(ctx, &ctx->stats.video, MARVIN_USBTEST_VIDEO, MARVIN_USBTEST_F_MISSING, ctx->next_record,
                ctx->mark_records - ctx->next_record, now_ms);
    if ((int32_t)(counter - ctx->next_record) >= 0)
        ctx->next_record = counter + 1u;
    return 1;
}

/* The record at position counter is taken as it is: head = its header faults, data = its data against
 * that counter. */
static void commit(marvin_usbtest_t *ctx, uint32_t counter, int cut, const marvin_usbtest_diff_t *head,
                   const marvin_usbtest_diff_t *data, uint32_t time24, uint16_t index, uint64_t now_ms)
{
    marvin_usbtest_counts_t *c = &ctx->stats.video;
    if (past_the_mark(ctx, counter, now_ms))
        return;
    int32_t ahead = (int32_t)(counter - ctx->next_record);
    marvin_usbtest_diff_t d = *head;
    diff_add(&d, data);
    if (ahead > 0)
        add_gap(ctx, c, MARVIN_USBTEST_VIDEO, MARVIN_USBTEST_F_MISSING, ctx->next_record, (uint32_t)ahead, now_ms);
    if (ahead < 0) {
        c->duplicates++;
        add_fault(ctx, MARVIN_USBTEST_F_DUPLICATE, MARVIN_USBTEST_VIDEO, now_ms, counter, 1);
    } else {
        ctx->next_record = counter + 1u;
        if (cut) {
            c->cut++;
            add_fault(ctx, MARVIN_USBTEST_F_CUT, MARVIN_USBTEST_VIDEO, now_ms, counter, 1);
        }
    }
    if (ctx->expect && ahead >= 0 && !d.bytes) {
        unsigned at = check_clock(ctx, counter, time24, index);
        if (at) {
            d.bytes = 1;
            d.first = at;
        }
    }
    if (d.bytes)
        add_corrupt(ctx, c, MARVIN_USBTEST_VIDEO, counter, &d, now_ms);
    if (ahead >= 0 && !d.bytes) {
        if (!cut)
            c->good++;
        uint64_t j = marvin_usbtest_delay_add(&ctx->delay, time24, now_ms);
        ctx->stats.delay_n++;
        ctx->stats.delay_sum_us += j;
        if (j > ctx->stats.delay_peak_us)
            ctx->stats.delay_peak_us = j;
    }
}

/* The record's counter field is wrong: it is the record expected now. */
static void commit_bad_counter(marvin_usbtest_t *ctx, uint32_t counter, int cut, const marvin_usbtest_diff_t *head,
                               const marvin_usbtest_diff_t *data, uint32_t time24, uint16_t index,
                               uint64_t now_ms)
{
    uint8_t got[4], want[4];
    marvin_usbtest_diff_t h = *head;
    put32(got, counter);
    put32(want, ctx->next_record);
    diff_block(&h, 1, got, want, 4);
    commit(ctx, ctx->next_record, cut, &h, data, time24, index, now_ms);
}

/* The pending record, now that the next one's counter is known. */
static void resolve_pending(marvin_usbtest_t *ctx, uint32_t next)
{
    marvin_usbtest_pend_t *p = &ctx->pend;
    if (!p->valid)
        return;
    p->valid = 0;
    uint32_t e = ctx->next_record;
    if (next == e) {        /* the stream goes on where it was: the pending one was not part of it */
        ctx->stats.video.duplicates++;
        add_fault(ctx, MARVIN_USBTEST_F_DUPLICATE, MARVIN_USBTEST_VIDEO, p->now_ms, p->counter, 1);
        return;
    }
    int ahead = (int32_t)(p->counter - e) > 0;
    int follows = ahead ? (uint32_t)(next - p->counter - 1u) < CONFIRM_MAX : next == p->counter + 1u;
    if (next != e + 1u && follows)
        commit(ctx, p->counter, p->cut, &p->head, &p->own, p->time24, p->index, p->now_ms);
    else
        commit_bad_counter(ctx, p->counter, p->cut, &p->head, &p->exp, p->time24, p->index, p->now_ms);
}

/* A record of the wrong length. It takes its place when its counter is the expected one, the one that
 * settles a pending record, or proven by its data; else it counts as not received. */
static void malformed_record(marvin_usbtest_t *ctx, const uint8_t *payload, unsigned len, uint64_t now_ms)
{
    uint32_t counter = get32(payload + 1);
    size_t n = len - MARVIN_USBTEST_RECORD_HEADER;
    int proven = 0;
    if (ctx->pattern == MARVIN_USBTEST_PAT_PRBS && n >= 4) {
        fill(ctx->table, ctx->scratch, n, ctx->pattern, counter);
        proven = !memcmp(payload + MARVIN_USBTEST_RECORD_HEADER, ctx->scratch, n);
    }
    if (ctx->pend.valid && (proven || counter == ctx->pend.counter + 1u ||
                            (uint32_t)(counter - ctx->next_record) <= 1u))
        resolve_pending(ctx, counter);
    if (!proven && counter != ctx->next_record)
        return;
    if (past_the_mark(ctx, counter, now_ms))
        return;
    int32_t ahead = (int32_t)(counter - ctx->next_record);
    if (ahead < 0)
        return;
    if (ahead > 0)
        add_gap(ctx, &ctx->stats.video, MARVIN_USBTEST_VIDEO, MARVIN_USBTEST_F_MISSING, ctx->next_record,
                (uint32_t)ahead, now_ms);
    ctx->next_record = counter + 1u;
}

void marvin_usbtest_on_record(marvin_usbtest_t *ctx, unsigned stream, unsigned rtype, const uint8_t *payload,
                              unsigned len, uint64_t now_ms)
{
    marvin_usbtest_counts_t *c = &ctx->stats.video;
    (void)stream;
    c->received++;
    c->bytes += len;
    if (rtype != MARVIN_USBTEST_RTYPE || len < MARVIN_USBTEST_RECORD_HEADER || len > MARVIN_USBTEST_RECORD_MAX) {
        c->malformed++;
        add_fault(ctx, MARVIN_USBTEST_F_MALFORMED, MARVIN_USBTEST_VIDEO, now_ms, ctx->next_record, len);
        return;
    }
    size_t data_len = len - MARVIN_USBTEST_RECORD_HEADER;
    int true_cut = (payload[0] & MARVIN_USBTEST_REC_CUT) && !data_len;
    if (ctx->data_len && !true_cut && data_len != ctx->data_len) {
        c->malformed++;
        add_fault(ctx, MARVIN_USBTEST_F_MALFORMED, MARVIN_USBTEST_VIDEO, now_ms, ctx->next_record, len);
        malformed_record(ctx, payload, len, now_ms);
        return;
    }
    uint32_t counter = get32(payload + 1);
    uint32_t time24 = get16(payload + 7) | (uint32_t)payload[9] << 16;
    uint16_t index = (uint16_t)get16(payload + 5);
    size_t n = len - MARVIN_USBTEST_RECORD_HEADER;
    const uint8_t *data = payload + MARVIN_USBTEST_RECORD_HEADER;
    int cut = n == 0;
    marvin_usbtest_diff_t head = {0}, own = {0}, exp = {0};
    diff_byte(&head, 0, payload[0],
              (payload[0] & (ctx->expect && !ctx->burst ? 0u : MARVIN_USBTEST_REC_PHASE_B)) | (cut ? MARVIN_USBTEST_REC_CUT : 0u) | ctx->pattern << 4);

    resolve_pending(ctx, counter);

    fill(ctx->table, ctx->scratch, n, ctx->pattern, counter);
    diff_block(&own, MARVIN_USBTEST_RECORD_HEADER, data, ctx->scratch, n);
    if (counter == ctx->next_record) {
        commit(ctx, counter, cut, &head, &own, time24, index, now_ms);
        return;
    }
    fill(ctx->table, ctx->scratch, n, ctx->pattern, ctx->next_record);
    diff_block(&exp, MARVIN_USBTEST_RECORD_HEADER, data, ctx->scratch, n);

    /* only the PRBS carries all 32 bits of the counter (from 4 bytes on) */
    if (ctx->pattern == MARVIN_USBTEST_PAT_PRBS && n >= 4 && !own.bytes) {
        commit(ctx, counter, cut, &head, &own, time24, index, now_ms);
    } else if (n && own.bytes && !exp.bytes) {
        commit_bad_counter(ctx, counter, cut, &head, &exp, time24, index, now_ms);
    } else {
        marvin_usbtest_pend_t *p = &ctx->pend;
        p->valid = 1;
        p->cut = cut;
        p->counter = counter;
        p->time24 = time24;
        p->index = index;
        p->now_ms = now_ms;
        p->head = head;
        p->own = own;
        p->exp = exp;
    }
}

static void audio_packet(marvin_usbtest_t *ctx, const uint8_t *pkt, uint64_t now_ms)
{
    marvin_usbtest_counts_t *c = &ctx->stats.audio;
    c->received++;
    c->bytes += MARVIN_USBTEST_AUDIO_BYTES;

    /* the number each sample says the packet starts at */
    uint32_t cand[MARVIN_USBTEST_AUDIO_SAMPLES];
    for (unsigned k = 0; k < MARVIN_USBTEST_AUDIO_SAMPLES; k++) {
        uint32_t l = get16(pkt + 4 + 4 * k), r = get16(pkt + 6 + 4 * k);
        uint32_t hi = (r ^ audio_right(l)) & 0xFFFFu;
        cand[k] = (l | hi << 16) - k;
    }
    uint32_t best = cand[0];
    unsigned agree = 0;
    for (unsigned i = 0; i < MARVIN_USBTEST_AUDIO_SAMPLES && agree < AGREE_MIN; i++) {
        unsigned m = 0;
        for (unsigned k = 0; k < MARVIN_USBTEST_AUDIO_SAMPLES; k++)
            m += cand[k] == cand[i];
        if (m > agree) {
            agree = m;
            best = cand[i];
        }
    }

    unsigned status = pkt[1] & (MARVIN_USBTEST_AUD_CODEC | MARVIN_USBTEST_AUD_SLOT | MARVIN_USBTEST_AUD_LOST);
    c->flag_codec += !!(status & MARVIN_USBTEST_AUD_CODEC);
    c->flag_slot += !!(status & MARVIN_USBTEST_AUD_SLOT);
    c->flag_lost += !!(status & MARVIN_USBTEST_AUD_LOST);

    int known = agree >= AGREE_MIN && ((best & 0xFFFFu) == get16(pkt + 2) || best == ctx->next_sample);
    uint32_t ref = agree >= AGREE_MIN ? best : ctx->next_sample;
    /* a packet of unknown position is taken to be the expected one */
    uint32_t pos = known ? best : ctx->next_sample;
    int32_t ahead = (int32_t)(pos - ctx->next_sample);
    if (ctx->marked && reached(pos, ctx->mark_samples)) {
        if (!reached(ctx->next_sample, ctx->mark_samples))
            add_gap(ctx, c, MARVIN_USBTEST_AUDIO, MARVIN_USBTEST_F_MISSING, ctx->next_sample,
                    ctx->mark_samples - ctx->next_sample, now_ms);
        if (ahead >= 0)
            ctx->next_sample = pos + MARVIN_USBTEST_AUDIO_SAMPLES;
        return;
    }
    uint8_t want[MARVIN_USBTEST_AUDIO_BYTES];
    marvin_usbtest_diff_t d = {0};
    /* the image's codec is always ready and its slots valid; "lost" only says why samples are missing */
    marvin_usbtest_audio_build(want, ahead > 0 ? status & MARVIN_USBTEST_AUD_LOST : 0, ref);
    if (ahead < 0)
        want[1] = pkt[1];
    diff_block(&d, 0, pkt, want, MARVIN_USBTEST_AUDIO_BYTES);
    if (ahead > 0)
        add_gap(ctx, c, MARVIN_USBTEST_AUDIO, MARVIN_USBTEST_F_MISSING, ctx->next_sample, (uint32_t)ahead, now_ms);
    if (ahead < 0) {
        c->duplicates++;
        add_fault(ctx, MARVIN_USBTEST_F_DUPLICATE, MARVIN_USBTEST_AUDIO, now_ms, pos, 1);
    }
    if ((int32_t)(pos + MARVIN_USBTEST_AUDIO_SAMPLES - ctx->next_sample) > 0)
        ctx->next_sample = pos + MARVIN_USBTEST_AUDIO_SAMPLES;
    if (d.bytes)
        add_corrupt(ctx, c, MARVIN_USBTEST_AUDIO, pos, &d, now_ms);
    else if (ahead >= 0)
        c->good++;
}

void marvin_usbtest_on_audio(marvin_usbtest_t *ctx, const uint8_t *data, size_t len, uint64_t now_ms)
{
    size_t i;
    for (i = 0; i + MARVIN_USBTEST_AUDIO_BYTES <= len; i += MARVIN_USBTEST_AUDIO_BYTES)
        audio_packet(ctx, data + i, now_ms);
    if (i < len) {
        ctx->stats.audio.malformed++;
        add_fault(ctx, MARVIN_USBTEST_F_MALFORMED, MARVIN_USBTEST_AUDIO, now_ms, ctx->next_sample, len - i);
    }
}

static void tail(marvin_usbtest_t *ctx, marvin_usbtest_counts_t *c, unsigned audio, uint32_t *next, uint32_t generated,
                 uint64_t now_ms)
{
    if (reached(*next, generated))
        return;
    uint32_t n = generated - *next;
    add_gap(ctx, c, audio, MARVIN_USBTEST_F_TAIL, *next, n, now_ms);
    c->tail_missing += n;
    *next = generated;
}

void marvin_usbtest_finish(marvin_usbtest_t *ctx, uint32_t records_generated, uint32_t samples_generated,
                           uint64_t now_ms)
{
    marvin_usbtest_pend_t *p = &ctx->pend;
    if (p->valid && ctx->marked && reached(ctx->next_record, ctx->mark_records))
        p->valid = 0;       /* past the mark: not judged */
    if (p->valid) {
        p->valid = 0;
        if ((int32_t)(p->counter - ctx->next_record) > 0 &&
            ((int32_t)(records_generated - p->counter) > 0 || (ctx->marked && reached(p->counter, records_generated))))
            commit(ctx, p->counter, p->cut, &p->head, &p->own, p->time24, p->index, p->now_ms);
        else
            commit_bad_counter(ctx, p->counter, p->cut, &p->head, &p->exp, p->time24, p->index, p->now_ms);
    }
    tail(ctx, &ctx->stats.video, MARVIN_USBTEST_VIDEO, &ctx->next_record, records_generated, now_ms);
    tail(ctx, &ctx->stats.audio, MARVIN_USBTEST_AUDIO, &ctx->next_sample, samples_generated, now_ms);
}

/* ---- rates and registers ---- */

uint16_t marvin_usbtest_rate_word(double wire_mbs)
{
    /* wire = 48 MB/s x word / 65536 x 512 / 500 */
    double w = wire_mbs * 500.0 / 512.0 * 65536.0 / (MARVIN_USBTEST_CLOCK_HZ / 1e6) + 0.5;
    if (!(w >= 1.0))
        return 0;
    return w >= 65535.0 ? 65535u : (uint16_t)w;
}

double marvin_usbtest_wire_mbs(uint16_t rate_word)
{
    return (MARVIN_USBTEST_CLOCK_HZ / 1e6) * rate_word / 65536.0 * 512.0 / 500.0;
}

unsigned marvin_usbtest_record_len(double wire_mbs)
{
    /* MB/s x 64 us = bytes */
    double n = wire_mbs * 500.0 / 512.0 * 64.0 - MARVIN_USBTEST_OVERHEAD + 0.5;
    if (!(n >= MARVIN_USBTEST_DATA_MIN))
        return MARVIN_USBTEST_DATA_MIN;
    return n >= MARVIN_USBTEST_DATA_MAX ? MARVIN_USBTEST_DATA_MAX : (unsigned)n;
}

static unsigned clamp(unsigned v, unsigned lo, unsigned hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

void marvin_usbtest_regs(const marvin_usbtest_gen_cfg_t *c, uint8_t out[MARVIN_USBTEST_REGS])
{
    out[0] = (uint8_t)((c->pattern & 3u) | (c->audio ? 4u : 0u) | (c->flat_out ? 8u : 0u) | (c->burst ? 16u : 0u));
    put16(out + 1, clamp(c->data_len, MARVIN_USBTEST_DATA_MIN, MARVIN_USBTEST_DATA_MAX));
    put16(out + 3, c->rate_a);
    put16(out + 5, c->rate_b);
    out[7] = (uint8_t)(clamp(c->records_a, 1, 256) - 1u);
    out[8] = (uint8_t)(clamp(c->records_b, 1, 256) - 1u);
    put16(out + 9, clamp(c->audio_period, 1, 65536) - 1u);
}

/* ---- the rate meter ---- */

void marvin_usbtest_meter_reset(marvin_usbtest_meter_t *m)
{
    memset(m, 0, sizeof(*m));
}

void marvin_usbtest_meter_add(marvin_usbtest_meter_t *m, size_t bytes, uint64_t now_ms)
{
    if (!m->started) {
        m->started = 1;
        m->t0 = m->last_ms = now_ms;
        m->first_bytes = bytes;
    }
    if (now_ms > m->last_ms)
        m->last_ms = now_ms;
    uint64_t idx = (m->last_ms - m->t0) / 10u;
    if (idx - m->cur >= MARVIN_USBTEST_METER_BUCKETS) {
        memset(m->bucket, 0, sizeof(m->bucket));
        m->sum1s = m->sum100ms = 0;
        m->cur = idx;
    }
    while (m->cur < idx) {
        m->cur++;
        if (m->cur >= 10)
            m->sum100ms -= m->bucket[(m->cur - 10) % MARVIN_USBTEST_METER_BUCKETS];
        uint64_t *b = &m->bucket[m->cur % MARVIN_USBTEST_METER_BUCKETS];
        m->sum1s -= *b;
        *b = 0;
    }
    m->total += bytes;
    m->bucket[m->cur % MARVIN_USBTEST_METER_BUCKETS] += bytes;
    m->sum1s += bytes;
    m->sum100ms += bytes;
    if (m->sum1s > m->peak1s)
        m->peak1s = m->sum1s;
    if (m->sum100ms > m->peak100ms)
        m->peak100ms = m->sum100ms;
}

double marvin_usbtest_meter_avg(const marvin_usbtest_meter_t *m)
{
    if (m->last_ms <= m->t0)
        return 0;
    return (double)(m->total - m->first_bytes) / (double)(m->last_ms - m->t0) / 1000.0;
}

double marvin_usbtest_meter_peak_1s(const marvin_usbtest_meter_t *m)
{
    return (double)m->peak1s / 1e6;
}

double marvin_usbtest_meter_peak_100ms(const marvin_usbtest_meter_t *m)
{
    return (double)m->peak100ms / 1e5;
}

/* ---- steps and verdict ---- */

const marvin_usbtest_step_t *marvin_usbtest_steps(size_t *n)
{
    static const marvin_usbtest_step_t steps[] = {
        { 9, "acap coded, VHS" },
        { 13, "acap coded, clean source / DVD" },
        { 18, "acap coded, noisy" },
        { 23, "acap coded, worst noise" },
        { 28, "araw uncoded" },
        { 33, "headroom" },
        { 38, "headroom" },
        { 42, "headroom" },
        { 0, "flat out" },
    };
    if (n)
        *n = sizeof(steps) / sizeof(steps[0]);
    return steps;
}

void marvin_usbtest_result_init(marvin_usbtest_result_t *r)
{
    memset(r, 0, sizeof(*r));
    r->audio_ring_pct = r->host_ring_pct = -1;
}

static int no_data(const marvin_usbtest_result_t *r)
{
    return !r->v.video.received && !r->v.audio.received;
}

static int counts_corrupt(const marvin_usbtest_counts_t *c)
{
    return c->corrupt || c->duplicates || c->malformed;
}

static int corrupt(const marvin_usbtest_result_t *r)
{
    return counts_corrupt(&r->v.video) || counts_corrupt(&r->v.audio) || r->crc_errors || r->bad_headers ||
           r->framing_errors;
}

static const char *loss_name(const marvin_usbtest_result_t *r)
{
    if (r->host_dropped)
        return "loss on this computer (ring full)";
    if (r->v.video.missing || r->v.video.cut)
        return "video loss";
    if (r->v.audio.missing)
        return "audio loss";
    if (r->packets_lost)
        return "packet loss";
    return NULL;
}

static int paced_upto(const marvin_usbtest_result_t *r, double mbs)
{
    return r->wire_mbs > 0 && r->wire_mbs <= mbs + 1e-6;
}

static void rate_name(const marvin_usbtest_result_t *r, char *buf, size_t cap)
{
    if (r->wire_mbs > 0)
        snprintf(buf, cap, "%g MB/s", r->wire_mbs);
    else
        snprintf(buf, cap, "flat out");
}

/* A whole stream that never came. */
static const char *stream_gone(const marvin_usbtest_result_t *r)
{
    if (!r->v.video.received)
        return "no video";
    if (r->audio_period && !r->v.audio.received)
        return "no audio";
    return NULL;
}

/* The faults the step shows, and what was not made; why: what is wrong. */
static int fault_grade(const marvin_usbtest_result_t *r, const char **why);

/* The step's own grade: a step that was not judged over its window never passes. */
static int grade(const marvin_usbtest_result_t *r, const char **why)
{
    int g = fault_grade(r, why);
    if (!r->incomplete)
        return g;
    if (g == MARVIN_USBTEST_FAIL && !no_data(r) && (corrupt(r) || r->not_made[0]))
        return g;
    *why = "not judged over a whole window";
    return MARVIN_USBTEST_INCOMPLETE;
}

static int fault_grade(const marvin_usbtest_result_t *r, const char **why)
{
    const char *loss = loss_name(r);
    *why = NULL;
    if (no_data(r)) {
        *why = "no data";
        return MARVIN_USBTEST_FAIL;
    }
    if (corrupt(r)) {
        *why = "corrupt data";
        return MARVIN_USBTEST_FAIL;
    }
    if (r->not_made[0]) {
        *why = "the generator did not make what was asked";
        return MARVIN_USBTEST_FAIL;
    }
    if (stream_gone(r)) {
        *why = stream_gone(r);
        return MARVIN_USBTEST_FAIL;
    }
    if (loss && paced_upto(r, 23)) {
        *why = loss;
        return MARVIN_USBTEST_FAIL;
    }
    if (loss && (paced_upto(r, 28) || r->wire_mbs <= 0)) {   /* flat out nothing may be cut */
        *why = loss;
        return MARVIN_USBTEST_MARGINAL;
    }
    if (!paced_upto(r, 28))
        return MARVIN_USBTEST_PASS;
    if (r->fillq[3] || (r->fifo_bytes && (uint64_t)r->fifo_high_water * 4u > (uint64_t)r->fifo_bytes * 3u)) {
        *why = "FIFO above 75 %";
        return MARVIN_USBTEST_MARGINAL;
    }
    if (r->audio_ring_pct > 50) {
        *why = "audio ring above 50 %";
        return MARVIN_USBTEST_MARGINAL;
    }
    return MARVIN_USBTEST_PASS;
}

/* ---- text output: as snprintf ---- */

typedef struct {
    char *p;
    size_t cap, len;
} out_t;

static void out_init(out_t *o, char *buf, size_t cap)
{
    o->p = buf;
    o->cap = cap;
    o->len = 0;
    if (cap)
        buf[0] = 0;
}

#if defined(__GNUC__)
static void out_f(out_t *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#endif
static void out_f(out_t *o, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = o->len < o->cap ? vsnprintf(o->p + o->len, o->cap - o->len, fmt, ap) : vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n > 0)
        o->len += (size_t)n;
}

#define U(x) ((unsigned long long)(x))

static int rank(int g)
{
    return g == MARVIN_USBTEST_PASS ? 0 : g == MARVIN_USBTEST_MARGINAL ? 1 : g == MARVIN_USBTEST_INCOMPLETE ? 2 : 3;
}

int marvin_usbtest_verdict(const marvin_usbtest_result_t *r, size_t n, marvin_usbtest_verdict_t *out)
{
    memset(out, 0, sizeof(*out));
    out->step = -1;
    int verdict = MARVIN_USBTEST_PASS, data = 0, incomplete = 0;
    unsigned stall = 0;
    int i2c = 0;
    const char *why = NULL;
    double bad = 0;
    for (size_t i = 0; i < n; i++) {
        const char *w;
        int g = grade(&r[i], &w);
        data |= !no_data(&r[i]);
        incomplete |= r[i].incomplete;
        if (rank(g) > rank(verdict)) {
            verdict = g;
            out->step = (int)i;
            why = w;
        }
        if (r[i].wire_mbs > 0 && (g == MARVIN_USBTEST_FAIL || r[i].incomplete || loss_name(&r[i])) &&
            (bad == 0 || r[i].wire_mbs < bad))
            bad = r[i].wire_mbs;
        if (r[i].stall_ms > stall)
            stall = r[i].stall_ms;
        i2c |= r[i].i2c_load;
    }
    for (size_t i = 0; i < n; i++)
        if (r[i].wire_mbs > out->clean_up_to_mbs && (bad == 0 || r[i].wire_mbs < bad))
            out->clean_up_to_mbs = r[i].wire_mbs;

    out_t o;
    out_init(&o, out->reason, sizeof(out->reason));
    if (!data && !incomplete) {
        out->verdict = MARVIN_USBTEST_NODATA;
        out->step = -1;
        out->clean_up_to_mbs = 0;
        out_f(&o, "nothing received");
    } else {
        out->verdict = verdict;
        if (why) {
            char name[32];
            rate_name(&r[out->step], name, sizeof(name));
            out_f(&o, "%s at %s", why, name);
        } else {
            out_f(&o, "no fault that counts");
        }
        if (out->clean_up_to_mbs > 0)
            out_f(&o, "; clean up to %g MB/s", out->clean_up_to_mbs);
        else if (bad > 0)
            out_f(&o, "; no clean rate");
    }
    if (stall)
        out_f(&o, " (forced stall %u ms)", stall);
    if (i2c)
        out_f(&o, " (I2C load)");
    out->exit_code = marvin_usbtest_exit_code(out->verdict);
    return out->verdict;
}

int marvin_usbtest_exit_code(int verdict)
{
    switch (verdict) {
    case MARVIN_USBTEST_PASS:
        return 0;
    case MARVIN_USBTEST_MARGINAL:
        return 6;
    case MARVIN_USBTEST_FAIL:
        return 4;
    default:
        return 5;
    }
}

const char *marvin_usbtest_verdict_name(int verdict)
{
    switch (verdict) {
    case MARVIN_USBTEST_PASS:
        return "pass";
    case MARVIN_USBTEST_MARGINAL:
        return "marginal";
    case MARVIN_USBTEST_FAIL:
        return "fail";
    case MARVIN_USBTEST_INCOMPLETE:
        return "incomplete";
    default:
        return "no data";
    }
}

/* ---- reports ---- */

/* The longest gaps in ms: a record lasts (data + 12) bytes at the record rate, a sample its period. */
static double video_gap_ms(const marvin_usbtest_result_t *r)
{
    double wire = r->wire_mbs > 0 ? r->wire_mbs : r->avg_mbs;
    if (wire <= 0)
        return 0;
    return (double)r->v.video.longest_gap * (r->data_len + MARVIN_USBTEST_OVERHEAD) / (wire * 500.0 / 512.0 * 1000.0);
}

static double audio_gap_ms(const marvin_usbtest_result_t *r)
{
    return (double)r->v.audio.longest_gap * r->audio_period / (MARVIN_USBTEST_CLOCK_HZ / 1000.0);
}

/* Missing records the unit did not report as dropped. */
static uint64_t dropped_in_unit(const marvin_usbtest_result_t *r)
{
    return r->have_unit_dropped ? r->unit_dropped : r->header_dropped;
}

static uint64_t lost_on_usb(const marvin_usbtest_result_t *r)
{
    uint64_t d = dropped_in_unit(r);
    return r->v.video.missing > d ? r->v.video.missing - d : 0;
}

/* The unit says it dropped more than is missing. */
static int dropped_disagrees(const marvin_usbtest_result_t *r)
{
    return r->have_unit_dropped && r->unit_dropped > r->v.video.missing;
}

static double delay_avg_ms(const marvin_usbtest_stats_t *s)
{
    return s->delay_n ? (double)s->delay_sum_us / (double)s->delay_n / 1000.0 : 0;
}

static void step_line(out_t *o, const marvin_usbtest_result_t *r)
{
    char name[32];
    const char *why;
    int g = grade(r, &why);
    rate_name(r, name, sizeof(name));
    const char *word = g == MARVIN_USBTEST_PASS ? "ok" : marvin_usbtest_verdict_name(g);
    if (g == MARVIN_USBTEST_PASS && loss_name(r)) {  /* above 28 MB/s: no fail, but not "ok" */
        word = "loss";
        why = loss_name(r);
    }
    out_f(o, "%-9s avg %6.2f MB/s  peak %6.2f / %6.2f  video lost %llu cut %llu bad %llu  audio lost %llu bad %llu"
             "  delay %.1f ms  %s%s%s\n",
          name, r->avg_mbs, r->peak_1s_mbs, r->peak_100ms_mbs, U(r->v.video.missing), U(r->v.video.cut),
          U(r->v.video.corrupt), U(r->v.audio.missing), U(r->v.audio.corrupt),
          (double)r->v.delay_peak_us / 1000.0, word, why ? ": " : "", why ? why : "");
}

static void corrupt_lines(out_t *o, const char *what, const marvin_usbtest_counts_t *c)
{
    if (!c->corrupt)
        return;
    out_f(o, "  %s corrupt: %llu bytes, bits per lane 0-7:", what, U(c->corrupt_bytes));
    for (int b = 0; b < 8; b++)
        out_f(o, " %llu", U(c->bit_errors[b]));
    out_f(o, "; first at %lu byte %lu\n", (unsigned long)c->first_corrupt_pos,
          (unsigned long)c->first_corrupt_offset);
}

/* register 32 at 65535 units of 16 clocks */
#define WAIT_SATURATED_MS (65535.0 * 16.0 * 1000.0 / MARVIN_USBTEST_CLOCK_HZ - 0.001)

static const char *fault_name(unsigned kind)
{
    static const char *const names[] = { "?", "missing", "cut", "corrupt", "duplicate", "malformed", "tail" };
    return kind < sizeof(names) / sizeof(names[0]) ? names[kind] : "?";
}

size_t marvin_usbtest_report_step(const marvin_usbtest_result_t *r, char *buf, size_t cap)
{
    out_t o;
    out_init(&o, buf, cap);
    step_line(&o, r);
    const marvin_usbtest_counts_t *v = &r->v.video, *a = &r->v.audio;
    const char *about = r->have_unit_dropped ? "" : "about ";
    if (r->not_made[0])
        out_f(&o, "  the generator did not make what was asked: %.*s\n", (int)sizeof(r->not_made), r->not_made);
    out_f(&o, "  video: %llu records, %llu good, %llu missing (%s%llu %s, unit dropped %s%llu%s) in %llu gaps, "
              "longest %llu (%.1f ms), %llu at the end, %llu cut, %llu dup, %llu malformed\n",
          U(v->received), U(v->good), U(v->missing), about, U(lost_on_usb(r)),
          r->host_dropped ? "lost on the USB or by this computer" : "on USB", about, U(dropped_in_unit(r)),
          r->have_unit_dropped ? "" : " by the packet headers", U(v->gap_events), U(v->longest_gap),
          video_gap_ms(r), U(v->tail_missing), U(v->cut), U(v->duplicates), U(v->malformed));
    if (dropped_disagrees(r))
        out_f(&o, "  inconsistent: the unit reports %llu records dropped, but only %llu are missing\n",
              U(r->unit_dropped), U(v->missing));
    if (r->audio_period)
        out_f(&o, "  audio: %llu packets, %llu good, %llu samples missing in %llu gaps, longest %llu (%.1f ms), "
                  "%llu at the end, %llu dup, %llu malformed; flags: codec %llu slot %llu lost %llu\n",
              U(a->received), U(a->good), U(a->missing), U(a->gap_events), U(a->longest_gap), audio_gap_ms(r),
              U(a->tail_missing), U(a->duplicates), U(a->malformed), U(a->flag_codec), U(a->flag_slot),
              U(a->flag_lost));
    if (r->host_dropped)
        out_f(&o, "  this computer's ring was full: %llu transfer(s) thrown away here, not lost on the USB\n",
              U(r->host_dropped));
    if (r->cpu_route && r->ep_bytes[0] + r->ep_bytes[1] > 1000000u &&
        (r->ep_bytes[0] < r->ep_bytes[1] ? r->ep_bytes[0] : r->ep_bytes[1]) * 4u < r->ep_bytes[0] + r->ep_bytes[1])
        out_f(&o, "  warning: EP 0x%02x delivered only %.0f %% of the video\n",
              r->ep_bytes[0] < r->ep_bytes[1] ? 0x82 : 0x86,
              (double)(r->ep_bytes[0] < r->ep_bytes[1] ? r->ep_bytes[0] : r->ep_bytes[1]) * 100.0 /
                  (double)(r->ep_bytes[0] + r->ep_bytes[1]));
    corrupt_lines(&o, "video", v);
    corrupt_lines(&o, "audio", a);
    out_f(&o, "  transport: %llu packets lost, %llu CRC errors, %llu bad headers, %llu framing errors; "
              "EP2 %llu EP6 %llu bytes\n",
          U(r->packets_lost), U(r->crc_errors), U(r->bad_headers), U(r->framing_errors), U(r->ep_bytes[0]),
          U(r->ep_bytes[1]));
    out_f(&o, "  unit: FIFO quartiles %llu / %llu / %llu / %llu, high-water %u bytes, longest wait %s%.2f ms; "
              "generated %lu records, %lu cut, %lu samples\n",
          U(r->fillq[0]), U(r->fillq[1]), U(r->fillq[2]), U(r->fillq[3]), r->fifo_high_water,
          r->unit_wait_ms >= WAIT_SATURATED_MS ? ">= " : "", r->unit_wait_ms,
          (unsigned long)r->unit_records, (unsigned long)r->unit_cut, (unsigned long)r->unit_samples);
    out_f(&o, "  host: delay avg %.1f ms peak %.1f ms, read gap %.1f ms, queue empty %.1f ms, event gap %.1f ms",
          delay_avg_ms(&r->v), (double)r->v.delay_peak_us / 1000.0, r->read_gap_ms, r->queue_empty_ms,
          r->event_gap_ms);
    if (r->audio_ring_pct >= 0)
        out_f(&o, ", audio ring %d %%", r->audio_ring_pct);
    if (r->host_ring_pct >= 0)
        out_f(&o, ", host ring %d %%", r->host_ring_pct);
    out_f(&o, ", USB errors %u%s%.*s\n", r->usb_errors, r->usb_error[0] ? ": " : "",
          (int)sizeof(r->usb_error), r->usb_error);
    if (r->stall_ms)
        out_f(&o, "  forced stall %u ms every %u ms\n", r->stall_ms, r->stall_every_ms);
    for (unsigned i = 0; i < r->v.nfaults && i < MARVIN_USBTEST_FAULTS; i++) {
        const marvin_usbtest_fault_t *f = &r->v.fault[i];
        uint64_t t = f->now_ms > r->start_ms ? f->now_ms - r->start_ms : 0;
        out_f(&o, "  fault at %.*s%s+%.3f s: %s %s at %lu, %lu\n", (int)sizeof(r->start_wall), r->start_wall,
              r->start_wall[0] ? " " : "", (double)t / 1000.0, f->audio ? "audio" : "video", fault_name(f->kind),
              (unsigned long)f->pos, (unsigned long)f->amount);
    }
    return o.len;
}

size_t marvin_usbtest_report_summary(const marvin_usbtest_result_t *r, size_t n, const marvin_usbtest_verdict_t *v,
                                     char *buf, size_t cap)
{
    out_t o;
    out_init(&o, buf, cap);
    for (size_t i = 0; i < n; i++)
        step_line(&o, &r[i]);
    const char *name = marvin_usbtest_verdict_name(v->verdict);
    out_f(&o, "Result: ");
    for (const char *p = name; *p; p++)
        out_f(&o, "%c", *p >= 'a' && *p <= 'z' ? *p - 'a' + 'A' : *p);
    out_f(&o, ": %s\n", v->reason);
    return o.len;
}

/* ---- JSON ---- */

/* The length of the UTF-8 sequence at s (at most left bytes), 0 if it is none. */
static size_t utf8_len(const unsigned char *s, size_t left)
{
    size_t n = s[0] < 0x80 ? 1 : s[0] < 0xC2 ? 0 : s[0] < 0xE0 ? 2 : s[0] < 0xF0 ? 3 : s[0] < 0xF5 ? 4 : 0;
    if (n > left)
        return 0;
    for (size_t i = 1; i < n; i++)
        if ((s[i] & 0xC0) != 0x80)
            return 0;
    if (n > 2 && ((s[0] == 0xE0 && s[1] < 0xA0) || (s[0] == 0xED && s[1] > 0x9F) ||
                  (s[0] == 0xF0 && s[1] < 0x90) || (s[0] == 0xF4 && s[1] > 0x8F)))
        return 0;
    return n;
}

/* At most max bytes of s (a fixed field need not end with 0). UTF-8 passes, other bytes become '?'. */
static void json_str(out_t *o, const char *s, size_t max)
{
    if (!s) {
        out_f(o, "null");
        return;
    }
    out_f(o, "\"");
    for (size_t i = 0; i < max && s[i]; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\')
            out_f(o, "\\%c", c);
        else if (c == '\n')
            out_f(o, "\\n");
        else if (c == '\r')
            out_f(o, "\\r");
        else if (c == '\t')
            out_f(o, "\\t");
        else if (c < 0x20)
            out_f(o, "\\u%04x", c);
        else if (c < 0x80)
            out_f(o, "%c", c);
        else {
            size_t left = 1;
            while (left < 4 && i + left < max && s[i + left])
                left++;
            size_t n = utf8_len((const unsigned char *)s + i, left);
            if (n) {
                out_f(o, "%.*s", (int)n, s + i);
                i += n - 1;
            } else {
                out_f(o, "?");
            }
        }
    }
    out_f(o, "\"");
}

size_t marvin_usbtest_json_string(const char *s, char *buf, size_t cap)
{
    out_t o;
    out_init(&o, buf, cap);
    json_str(&o, s, (size_t)-1);
    return o.len;
}

/* A finite number (JSON has no infinity or NaN). */
static double num(double v)
{
    return v > -1e15 && v < 1e15 ? v : 0;
}

static void json_counts(out_t *o, const char *key, const marvin_usbtest_counts_t *c, int audio)
{
    out_f(o, "\"%s\":{\"received\":%llu,\"good\":%llu,\"cut\":%llu,\"missing\":%llu,\"gap_events\":%llu,"
             "\"longest_gap\":%llu,\"tail_missing\":%llu,\"corrupt\":%llu,\"corrupt_bytes\":%llu,\"bit_errors\":[",
          key, U(c->received), U(c->good), U(c->cut), U(c->missing), U(c->gap_events), U(c->longest_gap),
          U(c->tail_missing), U(c->corrupt), U(c->corrupt_bytes));
    for (int b = 0; b < 8; b++)
        out_f(o, "%s%llu", b ? "," : "", U(c->bit_errors[b]));
    out_f(o, "],\"first_corrupt\":");
    if (c->have_first_corrupt)
        out_f(o, "{\"pos\":%lu,\"offset\":%lu}", (unsigned long)c->first_corrupt_pos,
              (unsigned long)c->first_corrupt_offset);
    else
        out_f(o, "null");
    out_f(o, ",\"duplicates\":%llu,\"malformed\":%llu,\"bytes\":%llu", U(c->duplicates), U(c->malformed),
          U(c->bytes));
    if (audio)
        out_f(o, ",\"flag_codec\":%llu,\"flag_slot\":%llu,\"flag_lost\":%llu", U(c->flag_codec),
              U(c->flag_slot), U(c->flag_lost));
    out_f(o, "}");
}

static void json_step(out_t *o, const marvin_usbtest_result_t *r)
{
    const char *why;
    int g = grade(r, &why);
    out_f(o, "{\"rate_mbs\":%g,\"flat_out\":%s,\"data_len\":%u,\"pattern\":%u,\"burst\":%s,\"audio_period\":%u,"
             "\"duration_ms\":%u,\"stall_ms\":%u,\"stall_every_ms\":%u,\"i2c_load\":%s,\"started\":",
          num(r->wire_mbs), r->wire_mbs > 0 ? "false" : "true", r->data_len, r->pattern,
          r->burst ? "true" : "false", r->audio_period, r->duration_ms, r->stall_ms, r->stall_every_ms,
          r->i2c_load ? "true" : "false");
    json_str(o, r->start_wall, sizeof(r->start_wall));
    out_f(o, ",\"result\":\"%s\",\"reason\":", marvin_usbtest_verdict_name(g));
    json_str(o, why ? why : g == MARVIN_USBTEST_PASS ? loss_name(r) : NULL, (size_t)-1);
    out_f(o, ",\"incomplete\":%s,\"host_dropped_transfers\":%llu,\"not_made\":",
          r->incomplete ? "true" : "false", U(r->host_dropped));
    json_str(o, r->not_made[0] ? r->not_made : NULL, sizeof(r->not_made));
    out_f(o, ",\"avg_mbs\":%.3f,\"peak_1s_mbs\":%.3f,\"peak_100ms_mbs\":%.3f,", num(r->avg_mbs),
          num(r->peak_1s_mbs), num(r->peak_100ms_mbs));
    json_counts(o, "video", &r->v.video, 0);
    out_f(o, ",");
    json_counts(o, "audio", &r->v.audio, 1);
    out_f(o, ",\"video_lost_usb\":%llu,\"video_longest_gap_ms\":%.3f,\"audio_longest_gap_ms\":%.3f",
          U(lost_on_usb(r)), num(video_gap_ms(r)), num(audio_gap_ms(r)));
    out_f(o, ",\"packets_lost\":%llu,\"crc_errors\":%llu,\"bad_headers\":%llu,\"framing_errors\":%llu,"
             "\"unit_dropped\":%lu,\"unit_dropped_read\":%s,\"header_dropped\":%llu,"
             "\"video_lost_usb_approximate\":%s,\"unit_dropped_inconsistent\":%s",
          U(r->packets_lost), U(r->crc_errors), U(r->bad_headers), U(r->framing_errors),
          (unsigned long)r->unit_dropped, r->have_unit_dropped ? "true" : "false", U(r->header_dropped),
          r->have_unit_dropped ? "false" : "true", dropped_disagrees(r) ? "true" : "false");
    out_f(o, ",\"fifo_quartiles\":[%llu,%llu,%llu,%llu],\"fifo_high_water\":%u,\"fifo_bytes\":%u,"
             "\"unit_wait_ms\":%.3f,\"unit_cut\":%lu,\"unit_records\":%lu,\"unit_samples\":%lu",
          U(r->fillq[0]), U(r->fillq[1]), U(r->fillq[2]), U(r->fillq[3]), r->fifo_high_water, r->fifo_bytes,
          num(r->unit_wait_ms), (unsigned long)r->unit_cut, (unsigned long)r->unit_records,
          (unsigned long)r->unit_samples);
    out_f(o, ",\"delay_avg_ms\":%.3f,\"delay_peak_ms\":%.3f,\"audio_ring_pct\":%d,\"host_ring_pct\":%d,"
             "\"read_gap_ms\":%.3f,\"queue_empty_ms\":%.3f,\"event_gap_ms\":%.3f,\"ep_bytes\":[%llu,%llu],"
             "\"usb_errors\":%u,\"usb_error\":",
          delay_avg_ms(&r->v), (double)r->v.delay_peak_us / 1000.0, r->audio_ring_pct, r->host_ring_pct,
          num(r->read_gap_ms), num(r->queue_empty_ms), num(r->event_gap_ms), U(r->ep_bytes[0]),
          U(r->ep_bytes[1]), r->usb_errors);
    json_str(o, r->usb_error, sizeof(r->usb_error));
    out_f(o, ",\"faults\":[");
    for (unsigned i = 0; i < r->v.nfaults && i < MARVIN_USBTEST_FAULTS; i++) {
        const marvin_usbtest_fault_t *f = &r->v.fault[i];
        out_f(o, "%s{\"kind\":\"%s\",\"stream\":\"%s\",\"t_ms\":%llu,\"pos\":%lu,\"amount\":%lu}", i ? "," : "",
              fault_name(f->kind), f->audio ? "audio" : "video",
              U(f->now_ms > r->start_ms ? f->now_ms - r->start_ms : 0), (unsigned long)f->pos,
              (unsigned long)f->amount);
    }
    out_f(o, "]}");
}

size_t marvin_usbtest_json(const marvin_usbtest_info_t *info, const marvin_usbtest_result_t *r, size_t n,
                           const marvin_usbtest_verdict_t *v, char *buf, size_t cap)
{
    out_t o;
    out_init(&o, buf, cap);
    out_f(&o, "{\"schema\":1,\"tool\":\"MarvinUSBtest\",\"info\":");
    if (info) {
        const struct {
            const char *key, *value;
        } s[] = {
            { "version", info->version },       { "unit", info->unit },
            { "firmware", info->firmware },     { "image", info->image },
            { "os", info->os },                 { "libusb", info->libusb },
            { "controller", info->controller }, { "speed", info->speed },
            { "power_plan", info->power_plan }, { "thread_boost", info->thread_boost },
        };
        out_f(&o, "{");
        for (size_t i = 0; i < sizeof(s) / sizeof(s[0]); i++) {
            out_f(&o, "\"%s\":", s[i].key);
            json_str(&o, s[i].value, (size_t)-1);
            out_f(&o, ",");
        }
        out_f(&o, "\"hub_depth\":%d,\"other_devices\":%d}", info->hub_depth, info->other_devices);
    } else {
        out_f(&o, "null");
    }
    out_f(&o, ",\"verdict\":{\"result\":\"%s\",\"reason\":", marvin_usbtest_verdict_name(v->verdict));
    json_str(&o, v->reason, sizeof(v->reason));
    out_f(&o, ",\"step\":%d,\"clean_up_to_mbs\":%g,\"exit_code\":%d},\"steps\":[", v->step,
          num(v->clean_up_to_mbs), v->exit_code);
    for (size_t i = 0; i < n; i++) {
        if (i)
            out_f(&o, ",");
        json_step(&o, &r[i]);
    }
    out_f(&o, "]}");
    return o.len;
}
