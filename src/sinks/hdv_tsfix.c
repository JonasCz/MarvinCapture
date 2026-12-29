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

/* See hdv_tsfix.h. Three stages, each handing packets to the next:
 *   1. the raw packets, their video passed on or replaced (tsfix_range())
 *   2. the audio (audio_packet()): packets held while a PES is incomplete or a hole is open
 *   3. the continuity counters (out_packet()), then the file */

#include "hdv_tsfix.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define TSP 188
#define NULL_PID 0x1FFF
#define CLOCK_MASK ((1LL << 33) - 1)
/* Audio away for longer than this is not a dropout: what is held goes out, the hole stays. */
#define HOLD_MAX_PACKETS (64u * 1024 * 1024 / TSP)
#define HOLE_MAX_S 20

typedef struct chunk {
    struct chunk *next;
    size_t n;                   /* packets */
    uint8_t d[];
} chunk_t;

/* A growing list of packets, each with where it is from. */
enum { RAW = 0, MADE = 1 };     /* as it came; made here: takes the next continuity counter */
typedef struct {
    uint8_t *d;                 /* TSP + 1 bytes each: the packet, RAW or MADE */
    size_t n, cap;
} plist_t;
#define PL(l, i) ((l)->d + (i) * (TSP + 1))

typedef struct {
    int known;                  /* packets written, up to 2 */
    int in, out;                /* the last counter with payload, as it came and as written */
    uint8_t prev[TSP];          /* that packet as it came, to tell a repeated one */
} pid_cc_t;

struct hdv_tsfix {
    hdv_tsfix_cb_t cb;
    pthread_mutex_t lock;       /* the queue below */
    chunk_t *head, *tail;
    size_t head_pos;            /* packets of head taken */
    size_t queued;              /* packets */

    int64_t pos;                /* packets taken */
    int failed;
    pid_cc_t *cc[8192];

    /* the audio */
    int vpid, apid;
    uint8_t *silence;
    size_t silence_len;
    plist_t held;               /* from the start of an incomplete PES, or of a hole */
    int hole;                   /* audio is missing at the start of held */
    size_t pes_at;              /* the PES being put together starts with this packet of held */
    int pes_on, pes_bad, pes_cc;
    uint8_t *pes;
    size_t pes_len, pes_cap;
    int end_known;              /* where the audio written so far ends */
    int64_t end;
    double end_frac;
    uint8_t *good;              /* whole frames in front of the damage, that follow `end` */
    size_t good_len;
    int good_n;
};

static int pid_of(const uint8_t *p)
{
    return ((p[1] & 0x1F) << 8) | p[2];
}

/* The offset of the payload, TSP when there is none. */
static size_t payload_at(const uint8_t *p)
{
    size_t off = 4;
    if (p[3] & 0x20)
        off += 1 + (size_t)p[4];
    return (p[3] & 0x10) && off < TSP ? off : TSP;
}

static int64_t clock_diff(int64_t a, int64_t b)
{
    int64_t d = (a - b) & CLOCK_MASK;
    return d >= (1LL << 32) ? d - (1LL << 33) : d;
}

static int plist_add(plist_t *l, const uint8_t *p, int made)
{
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 256;
        uint8_t *d = realloc(l->d, cap * (TSP + 1));
        if (!d)
            return -1;
        l->d = d;
        l->cap = cap;
    }
    memcpy(PL(l, l->n), p, TSP);
    PL(l, l->n)[TSP] = (uint8_t)made;
    l->n++;
    return 0;
}

static void null_packet(uint8_t *p)
{
    memset(p, 0xFF, TSP);
    p[0] = 0x47;
    p[1] = NULL_PID >> 8;
    p[2] = NULL_PID & 0xFF;
    p[3] = 0x10;
}

/* ---- 3: the continuity counters ---------------------------------------- */

static void out_packet(hdv_tsfix_t *t, const uint8_t *in, int made)
{
    if (t->failed)
        return;
    uint8_t p[TSP];
    memcpy(p, in, TSP);
    int pid = pid_of(p);
    if (pid != NULL_PID) {
        pid_cc_t *c = t->cc[pid];
        if (!c && !(c = t->cc[pid] = calloc(1, sizeof(*c)))) {
            t->failed = 1;
            return;
        }
        int cc = p[3] & 0x0F, out;
        int jumps = (p[3] & 0x20) && p[4] > 0 && (p[5] & 0x80);     /* discontinuity_indicator */
        if (!c->known) {
            out = made ? 0 : cc;
        } else if (!(p[3] & 0x10)) {
            /* no payload: the counter stays. As it came, while it is in step */
            out = made ? c->out : (cc - c->in + c->out) & 0x0F;
            if (!made && cc != c->in && !jumps)
                out = c->out;
        } else if (made) {
            out = (c->out + 1) & 0x0F;
        } else if (jumps) {
            out = cc;
        } else if (c->known == 1 && pid != t->vpid && pid != t->apid && c->in >= 0) {
            /* The session starts a file with the latest PAT and PMT it has seen, which are not always
             * the ones before those that follow: as it came */
            out = cc;
        } else if (cc == c->in && memcmp(c->prev + 4, p + 4, TSP - 4) == 0) {
            out = c->out;                                           /* sent twice */
        } else {
            out = (c->out + 1) & 0x0F;
        }
        p[3] = (uint8_t)((p[3] & 0xF0) | out);
        if (p[3] & 0x10 || !c->known) {
            c->known = c->known ? 2 : 1;
            c->out = out;
            if (!made) {
                c->in = cc;
                memcpy(c->prev, in, TSP);
            } else {
                c->in = -1;
            }
        }
    }
    if (t->cb.write(t->cb.user, p, TSP) != 0)
        t->failed = 1;
}

/* ---- PES packets into TS packets ---------------------------------------- */

static void put_time(uint8_t *p, int prefix, int64_t v)
{
    v &= CLOCK_MASK;
    p[0] = (uint8_t)(prefix << 4 | ((v >> 30) & 7) << 1 | 1);
    p[1] = (uint8_t)(v >> 22);
    p[2] = (uint8_t)(((v >> 15) & 0x7F) << 1 | 1);
    p[3] = (uint8_t)(v >> 7);
    p[4] = (uint8_t)((v & 0x7F) << 1 | 1);
}

/* One PES with this payload, as TS packets at the end of l. The length field: 0 for video (as
 * cameras send it), the length for audio. */
static int pes_packets(plist_t *l, int pid, int stream_id, int64_t pts, int64_t dts,
                       const uint8_t *data, size_t len)
{
    uint8_t h[19] = { 0, 0, 1, (uint8_t)stream_id, 0, 0, 0x84, 0x80, 5 };   /* data_alignment_indicator */
    size_t hl = 14;
    if (clock_diff(pts, dts) != 0) {
        h[7] = 0xC0;
        h[8] = 10;
        put_time(h + 9, 3, pts);
        put_time(h + 14, 1, dts);
        hl = 19;
    } else {
        put_time(h + 9, 2, pts);
    }
    if ((stream_id & 0xF0) != 0xE0) {
        size_t n = hl - 6 + len;
        h[4] = (uint8_t)(n >> 8);
        h[5] = (uint8_t)n;
    }
    size_t total = hl + len, at = 0;
    while (at < total) {
        uint8_t p[TSP];
        size_t left = total - at, room = TSP - 4, off = 4;
        p[0] = 0x47;
        p[1] = (uint8_t)((at == 0 ? 0x40 : 0) | pid >> 8);
        p[2] = (uint8_t)pid;
        p[3] = 0x10;
        if (left < room) {              /* the last one: stuffing in an adaptation field */
            size_t af = room - left;    /* bytes of it, its length byte included */
            p[3] = 0x30;
            p[4] = (uint8_t)(af - 1);
            if (af > 1) {
                p[5] = 0;
                memset(p + 6, 0xFF, af - 2);
            }
            off += af;
            room = left;
        }
        for (size_t i = 0; i < room; i++, at++)
            p[off + i] = at < hl ? h[at] : data[at - hl];
        if (plist_add(l, p, MADE) != 0)
            return -1;
    }
    return 0;
}

/* ---- 2: the audio -------------------------------------------------------- */

/* The length of the MPEG-1 Layer II frame at d, 0 if none begins there. */
static size_t mp2_frame(const uint8_t *d, size_t n, int *sr)
{
    static const int kbps[15] = { 0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384 };
    static const int rate[4] = { 44100, 48000, 32000, 0 };
    if (n < 4 || d[0] != 0xFF || (d[1] & 0xFE) != 0xFC)
        return 0;
    int b = d[2] >> 4, r = (d[2] >> 2) & 3;
    if (b == 0 || b == 15 || r == 3)
        return 0;
    *sr = rate[r];
    return (size_t)(144000 * kbps[b] / rate[r] + ((d[2] >> 1) & 1));
}

/* The payload of the audio PES put together: its PTS and offset, 0 if it has none. */
static size_t audio_head(const hdv_tsfix_t *t, int64_t *pts)
{
    const uint8_t *d = t->pes;
    if (t->pes_len < 14 || d[0] || d[1] || d[2] != 1 || !(d[7] & 0x80) || d[8] < 5 ||
        (size_t)9 + d[8] > t->pes_len)
        return 0;
    *pts = ((int64_t)(d[9] & 0x0E) << 29) | (d[10] << 22) | ((d[11] & 0xFE) << 14) | (d[12] << 7) | (d[13] >> 1);
    return 9 + (size_t)d[8];
}

/* The whole frames from off on: how many, their bytes; the rate. */
static int whole_frames(const uint8_t *d, size_t n, size_t *bytes, int *sr)
{
    int k = 0;
    size_t at = 0, fl;
    while ((fl = mp2_frame(d + at, n - at, sr)) != 0 && at + fl <= n) {
        at += fl;
        k++;
    }
    *bytes = at;
    return k;
}

static void release(hdv_tsfix_t *t)
{
    for (size_t i = 0; i < t->held.n; i++)
        out_packet(t, PL(&t->held, i), PL(&t->held, i)[TSP]);
    t->held.n = 0;
}

/* Takes the packets of the PES at pes_at out of held. */
static void take_pes_out(hdv_tsfix_t *t)
{
    size_t w = t->pes_at;
    for (size_t i = t->pes_at; i < t->held.n; i++) {
        const uint8_t *p = PL(&t->held, i);
        if (pid_of(p) == t->apid && !(p[TSP] & MADE))
            continue;
        if (w != i)
            memmove(PL(&t->held, w), p, TSP + 1);
        w++;
    }
    t->held.n = w;
}

static void hole_close(hdv_tsfix_t *t)
{
    t->hole = 0;
    free(t->good);
    t->good = NULL;
    t->good_len = 0;
    t->good_n = 0;
}

/* Fills the hole in front of the audio at pts (the packets of held before pes_at): the whole
 * frames kept, then silence, a PES per frame, spread over those packets. */
static void hole_fill(hdv_tsfix_t *t, int64_t pts, int sr)
{
    const double dur = 1152.0 * 90000 / sr;
    double gap = (double)clock_diff(pts, t->end) - t->end_frac;
    if (!t->end_known || !t->silence || gap < dur / 2 || gap > HOLE_MAX_S * 90000.0)
        return;
    int n = (int)(gap / dur + 0.5);
    plist_t made = { 0 }, all = { 0 };
    size_t *upto = calloc((size_t)n, sizeof(*upto));    /* made packets up to frame k */
    int ok = upto != NULL;
    size_t gat = 0;
    int kept = 0;
    for (int k = 0; k < n && ok; k++) {
        int64_t at = t->end + (int64_t)(t->end_frac + k * dur + 0.5);
        const uint8_t *f = t->silence;
        size_t fl = t->silence_len;
        int r;
        if (k < t->good_n) {
            f = t->good + gat;
            fl = mp2_frame(f, t->good_len - gat, &r);
            gat += fl;
            kept++;
        }
        ok = pes_packets(&made, t->apid, 0xC0, at, at, f, fl) == 0;
        upto[k] = made.n;
    }
    /* frame k goes in front of packet k / n of those held */
    size_t m = 0;
    int k = 0;
    for (size_t i = 0; i <= t->pes_at && ok; i++) {
        for (; k < n && (i == t->pes_at || (size_t)k * t->pes_at <= i * (size_t)n); k++)
            for (; m < upto[k] && ok; m++)
                ok = plist_add(&all, PL(&made, m), MADE) == 0;
        if (i < t->pes_at && ok)
            ok = plist_add(&all, PL(&t->held, i), PL(&t->held, i)[TSP]) == 0;
    }
    size_t at = all.n;
    for (size_t i = t->pes_at; i < t->held.n && ok; i++)
        ok = plist_add(&all, PL(&t->held, i), PL(&t->held, i)[TSP]) == 0;
    free(made.d);
    free(upto);
    if (!ok) {
        free(all.d);
        t->failed = 1;
        return;
    }
    free(t->held.d);
    t->held = all;
    t->pes_at = at;
    if (n > kept && t->cb.silenced)
        t->cb.silenced(t->cb.user, (t->end + (int64_t)(t->end_frac + kept * dur)) & CLOCK_MASK, n - kept, sr);
}

/* The audio PES put together is complete (or as complete as it gets). */
static void pes_done(hdv_tsfix_t *t, int whole)
{
    t->pes_on = 0;
    int64_t pts = 0;
    int sr = 0;
    size_t bytes = 0, off = audio_head(t, &pts);
    int n = off ? whole_frames(t->pes + off, t->pes_len - off, &bytes, &sr) : 0;
    if (whole) {
        if (t->hole && n)
            hole_fill(t, pts, sr);
        /* (audio cut into PES packets regardless of its frames has no known end: its holes stay) */
        t->end_known = n > 0 && off + bytes == t->pes_len;
        if (t->end_known) {
            double d = n * 1152.0 * 90000 / sr;
            t->end = pts + (int64_t)d;
            t->end_frac = d - (double)(int64_t)d;
        }
        hole_close(t);
        release(t);
        return;
    }
    take_pes_out(t);
    if (!t->hole && t->end_known && n && llabs(clock_diff(pts, t->end)) <= 90) {
        t->good = malloc(bytes);        /* what is whole in front of the damage */
        if (t->good) {
            memcpy(t->good, t->pes + off, bytes);
            t->good_len = bytes;
            t->good_n = n;
        }
    }
    t->hole = 1;
}

static void audio_packet(hdv_tsfix_t *t, const uint8_t *p, int made)
{
    int ours = !made && t->apid > 0 && pid_of(p) == t->apid;
    if (!ours) {
        if (!t->held.n && !t->hole && !t->pes_on) {
            out_packet(t, p, made);
            return;
        }
        if (plist_add(&t->held, p, made) != 0)
            t->failed = 1;
        if (t->held.n > HOLD_MAX_PACKETS) {     /* no audio any more */
            hole_close(t);
            t->end_known = 0;
            t->pes_on = 0;
            release(t);
        }
        return;
    }
    size_t off = payload_at(p);
    int bad = (p[1] & 0x80) != 0, start = (p[1] & 0x40) != 0, cc = p[3] & 0x0F;
    int gap = !bad && off < TSP && t->pes_cc >= 0 && cc != ((t->pes_cc + 1) & 0x0F) &&
              !((p[3] & 0x20) && p[4] > 0 && (p[5] & 0x80));
    if (off < TSP && !bad)
        t->pes_cc = cc;
    if (start && !bad) {
        if (t->pes_on)
            /* it never got all its bytes; or it has no length and ends here */
            pes_done(t, !t->pes_bad && !gap && t->pes_len >= 6 && !t->pes[4] && !t->pes[5]);
        if (gap)
            t->hole = 1;                /* a PES or more is missing in front (hole_fill() sees how much) */
        t->pes_on = 1;
        t->pes_bad = 0;
        t->pes_len = 0;
        t->pes_at = t->held.n;
    } else if (!t->pes_on) {
        /* the rest of a PES without its start: at the start of the stream as it came, else damage */
        if (t->end_known || t->hole || bad || gap)
            t->hole = 1;
        else
            out_packet(t, p, made);
        return;
    } else if (bad || gap) {
        t->pes_bad = 1;
    }
    if (plist_add(&t->held, p, made) != 0) {
        t->failed = 1;
        return;
    }
    if (t->pes_bad || off >= TSP)
        return;
    size_t n = TSP - off;
    if (t->pes_len + n > t->pes_cap) {
        size_t cap = t->pes_cap ? t->pes_cap * 2 : 8192;
        uint8_t *d = realloc(t->pes, cap);
        if (!d) {
            t->failed = 1;
            return;
        }
        t->pes = d;
        t->pes_cap = cap;
    }
    memcpy(t->pes + t->pes_len, p + off, n);
    t->pes_len += n;
    if (t->pes_len >= 6) {
        size_t len = ((size_t)t->pes[4] << 8 | t->pes[5]);
        if (len && t->pes_len >= 6 + len) {
            t->pes_len = 6 + len;
            pes_done(t, 1);
        }
    }
}

/* ---- 1: the video --------------------------------------------------------- */

/* The next raw packet, or 0. */
static int raw_next(hdv_tsfix_t *t, uint8_t out[TSP])
{
    chunk_t *done = NULL;
    pthread_mutex_lock(&t->lock);
    chunk_t *c = t->head;
    if (c) {
        memcpy(out, c->d + t->head_pos * TSP, TSP);
        t->queued--;
        if (++t->head_pos == c->n) {
            t->head = c->next;
            if (!t->head)
                t->tail = NULL;
            t->head_pos = 0;
            done = c;
        }
    }
    pthread_mutex_unlock(&t->lock);
    free(done);
    if (c)
        t->pos++;
    return c != NULL;
}

/* Only the clock (PCR) of a video packet whose picture is replaced: 0 if it has none. */
static int pcr_only(uint8_t *p)
{
    if ((p[1] & 0x80) || !(p[3] & 0x20) || p[4] < 7 || !(p[5] & 0x10))
        return 0;
    p[1] &= 0x1F;
    p[3] = 0x20;                        /* no payload */
    p[4] = TSP - 5;
    p[5] &= 0x90;                       /* the discontinuity indicator and the PCR */
    memset(p + 12, 0xFF, TSP - 12);
    return 1;
}

static int pass(hdv_tsfix_t *t, int64_t end, int vpid, int apid, int video)
{
    if (vpid >= 0)
        t->vpid = vpid;
    t->apid = apid;
    uint8_t p[TSP];
    while (t->pos < end && !t->failed && raw_next(t, p)) {
        if (p[0] != 0x47)
            continue;
        int made = 0;
        if (!video && pid_of(p) == vpid) {
            made = 1;
            if (!pcr_only(p))
                null_packet(p);
        } else if ((p[1] & 0x80) && pid_of(p) != apid) {
            null_packet(p);             /* a damaged one of the other streams */
        }
        audio_packet(t, p, made ? MADE : RAW);
    }
    return t->failed ? -1 : 0;
}

int hdv_tsfix_pass(hdv_tsfix_t *t, int64_t end, int vpid, int apid)
{
    return pass(t, end, vpid, apid, 1);
}

int hdv_tsfix_skip(hdv_tsfix_t *t, int64_t end, int vpid, int apid)
{
    return pass(t, end, vpid, apid, 0);
}

int hdv_tsfix_replace(hdv_tsfix_t *t, int64_t end, int vpid, int apid, const hdv_tsfix_au_t *au, int n)
{
    t->vpid = vpid;
    t->apid = apid;
    plist_t made = { 0 }, raw = { 0 };
    for (int i = 0; i < n && !t->failed; i++)
        if (pes_packets(&made, vpid, 0xE0, au[i].pts, au[i].dts, au[i].data, au[i].len) != 0)
            t->failed = 1;
    uint8_t p[TSP];
    while (t->pos < end && !t->failed && raw_next(t, p))
        if (plist_add(&raw, p, RAW) != 0)
            t->failed = 1;
    /* the new packets go evenly over the places of the old ones and of null packets; what is left of
     * those becomes null packets, so the stream keeps its rate */
    size_t places = 0, place = 0, done = 0;
    for (size_t i = 0; i < raw.n; i++) {
        uint8_t *q = PL(&raw, i);
        int pid = pid_of(q);
        if (q[0] != 0x47 || pid == vpid || pid == NULL_PID || ((q[1] & 0x80) && pid != apid)) {
            if (q[0] == 0x47 && pid == vpid && pcr_only(q))
                q[TSP] = MADE;          /* (its counter is the one before it) */
            else {
                q[0] = 0;               /* a place */
                places++;
            }
        }
    }
    for (size_t i = 0; i < raw.n && !t->failed; i++) {
        uint8_t *q = PL(&raw, i);
        if (q[0]) {
            audio_packet(t, q, q[TSP]);
            continue;
        }
        size_t upto = made.n * ++place / places;
        if (upto == done) {
            null_packet(p);
            audio_packet(t, p, MADE);
        }
        for (; done < upto; done++)
            audio_packet(t, PL(&made, done), MADE);
    }
    for (; done < made.n && !t->failed; done++)     /* (nothing arrived at all) */
        audio_packet(t, PL(&made, done), MADE);
    free(made.d);
    free(raw.d);
    return t->failed ? -1 : 0;
}

void hdv_tsfix_jump(hdv_tsfix_t *t)
{
    if (t->hole && !t->pes_on) {
        hole_close(t);
        release(t);
    }
    t->end_known = 0;
}

int hdv_tsfix_finish(hdv_tsfix_t *t)
{
    hdv_tsfix_pass(t, INT64_MAX, -1, t->apid);
    if (t->pes_on && t->pes_bad)
        pes_done(t, 0);                 /* (one the end of the capture cut stays, as it came) */
    hole_close(t);
    release(t);
    return t->failed ? -1 : 0;
}

/* ---- the queue ------------------------------------------------------------- */

hdv_tsfix_t *hdv_tsfix_create(const hdv_tsfix_cb_t *cb)
{
    hdv_tsfix_t *t = calloc(1, sizeof(*t));
    if (!t)
        return NULL;
    t->cb = *cb;
    t->vpid = t->apid = -1;
    t->pes_cc = -1;
    pthread_mutex_init(&t->lock, NULL);
    return t;
}

void hdv_tsfix_free(hdv_tsfix_t *t)
{
    if (!t)
        return;
    while (t->head) {
        chunk_t *c = t->head;
        t->head = c->next;
        free(c);
    }
    for (int i = 0; i < 8192; i++)
        free(t->cc[i]);
    free(t->held.d);
    free(t->pes);
    free(t->good);
    free(t->silence);
    pthread_mutex_destroy(&t->lock);
    free(t);
}

int hdv_tsfix_push(hdv_tsfix_t *t, const uint8_t *ts, size_t len)
{
    size_t n = len / TSP;
    if (!n)
        return 0;
    chunk_t *c = malloc(sizeof(*c) + n * TSP);
    if (!c)
        return -1;
    c->next = NULL;
    c->n = n;
    memcpy(c->d, ts, n * TSP);
    pthread_mutex_lock(&t->lock);
    if (t->tail)
        t->tail->next = c;
    else
        t->head = c;
    t->tail = c;
    t->queued += n;
    pthread_mutex_unlock(&t->lock);
    return 0;
}

size_t hdv_tsfix_queued(hdv_tsfix_t *t)
{
    pthread_mutex_lock(&t->lock);
    size_t n = t->queued * TSP;
    pthread_mutex_unlock(&t->lock);
    return n;
}

int hdv_tsfix_silence(hdv_tsfix_t *t, const uint8_t *frame, size_t len)
{
    uint8_t *d = malloc(len);
    if (!d)
        return -1;
    memcpy(d, frame, len);
    free(t->silence);
    t->silence = d;
    t->silence_len = len;
    return 0;
}
