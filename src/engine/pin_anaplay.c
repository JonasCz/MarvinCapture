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

#include "pin_anaplay.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

struct pin_anaplay {
    pin_anaplay_config_t c;
    pin_aplay_writer_t w;
    pin_anaplay_stats_t st;
    unsigned lpf;
    size_t fsize;
    uint8_t **q;               /* frame queue (ring) */
    unsigned qh, qn;
    uint8_t *cur, *black;
    int have_cur;
    int16_t *aq;               /* audio ring, stereo */
    size_t ah, an;
    uint64_t audio_debt;       /* samples to skip from the next pushes (silence was sent for them) */
    /* status extension */
    uint32_t r_tl, r_s, r_played, r_under, r_early, r_late, r_empty, r_fill;
};

static void fill_black(uint8_t *p, size_t n)
{
    for (size_t i = 0; i + 1 < n; i += 2) {
        p[i] = 0x80;
        p[i + 1] = 0x10;
    }
}

uint64_t pin_anaplay_frame_sample(int ntsc, uint64_t f)
{
    return ntsc ? f * 8008 / 5 : f * 1920;
}

void pin_anaplay_config_default(pin_anaplay_config_t *cfg, int ntsc)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->ntsc = ntsc ? 1 : 0;
    cfg->win = pin_aplay_default_window(ntsc);
    cfg->top_field = ntsc ? 1 : 0;
    cfg->width = 720;
    cfg->height = ntsc ? 480 : 576;
    cfg->frames_max = 8;
    cfg->audio_max = 96000;
    pin_aplay_config_default(&cfg->writer);
}

static void on_chunk(void *user, int ep, const uint8_t *data, size_t len)
{
    pin_anaplay_t *p = user;
    p->st.chunks++;
    p->c.writer.on_chunk(p->c.writer.user, ep, data, len);
}

pin_anaplay_t *pin_anaplay_new(const pin_anaplay_config_t *cfg)
{
    if (!cfg || !cfg->writer.on_chunk || !cfg->width || !cfg->height || !cfg->frames_max || !cfg->audio_max)
        return NULL;
    pin_anaplay_t *p = calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    p->c = *cfg;
    p->lpf = pin_aplay_lpf(cfg->ntsc);
    p->fsize = (size_t)cfg->width * 2 * cfg->height;
    pin_aplay_config_t wc = cfg->writer;
    wc.on_chunk = on_chunk;
    wc.user = p;
    p->q = calloc(cfg->frames_max, sizeof(*p->q));
    p->cur = malloc(p->fsize);
    p->black = malloc(p->fsize);
    p->aq = malloc((size_t)cfg->audio_max * 4);
    if (!p->q || !p->cur || !p->black || !p->aq || pin_aplay_init(&p->w, &wc) != 0) {
        pin_anaplay_free(p);
        return NULL;
    }
    for (unsigned i = 0; i < cfg->frames_max; i++)
        if (!(p->q[i] = malloc(p->fsize))) {
            pin_anaplay_free(p);
            return NULL;
        }
    fill_black(p->black, p->fsize);
    pin_anaplay_start(p);
    return p;
}

void pin_anaplay_free(pin_anaplay_t *p)
{
    if (!p)
        return;
    if (p->q)
        for (unsigned i = 0; i < p->c.frames_max; i++)
            free(p->q[i]);
    free(p->q);
    free(p->cur);
    free(p->black);
    free(p->aq);
    if (p->w.buf)
        pin_aplay_free(&p->w);
    free(p);
}

void pin_anaplay_start(pin_anaplay_t *p)
{
    pin_aplay_reset(&p->w);
    memset(&p->st, 0, sizeof(p->st));
    p->qh = p->qn = 0;
    p->ah = p->an = 0;
    p->audio_debt = 0;
    p->have_cur = 0;
}

int pin_anaplay_push_frame(pin_anaplay_t *p, const uint8_t *uyvy, unsigned stride)
{
    if (p->qn == p->c.frames_max) {
        p->st.frames_dropped++;
        return -1;
    }
    uint8_t *d = p->q[(p->qh + p->qn) % p->c.frames_max];
    size_t rowb = (size_t)p->c.width * 2;
    for (unsigned r = 0; r < p->c.height; r++)
        memcpy(d + r * rowb, uyvy + (size_t)r * stride, rowb);
    p->qn++;
    p->st.frames_pushed++;
    return 0;
}

unsigned pin_anaplay_push_audio(pin_anaplay_t *p, const int16_t *pcm, unsigned n)
{
    unsigned taken = 0;
    p->st.samples_pushed += n;
    /* samples silence was already sent for (an underrun): skipped, so the rest stays in place */
    if (p->audio_debt) {
        unsigned k = p->audio_debt < n ? (unsigned)p->audio_debt : n;
        p->audio_debt -= k;
        pcm += 2 * k;
        n -= k;
        taken += k;
        p->st.samples_dropped += k;
    }
    size_t cap = p->c.audio_max;
    for (unsigned i = 0; i < n; i++) {
        if (p->an == cap) {
            p->st.samples_dropped += n - i;
            break;
        }
        size_t at = (p->ah + p->an) % cap;
        p->aq[2 * at] = pcm[2 * i];
        p->aq[2 * at + 1] = pcm[2 * i + 1];
        p->an++;
        taken++;
    }
    return taken;
}

/* frame row of 1-based frame line L, or -1 */
static int line_row(const pin_anaplay_t *p, unsigned L)
{
    for (int fi = 0; fi < 2; fi++) {
        if (L >= p->c.win.first[fi] && L <= p->c.win.last[fi]) {
            unsigned idx = L - p->c.win.first[fi];
            unsigned row = (unsigned)fi == p->c.top_field ? 2 * idx : 2 * idx + 1;
            return row < p->c.height ? (int)row : -1;
        }
    }
    return -1;
}

unsigned pin_anaplay_produce(pin_anaplay_t *p, unsigned max_lines, int allow_underrun)
{
    pin_anaplay_stats_t *s = &p->st;
    int16_t lr[2 * PIN_APLAY_LINE_MAX_SAMPLES];
    unsigned made = 0;
    int ntsc = p->c.ntsc;
    while (made < max_lines) {
        uint64_t tl = s->tl;
        unsigned line = (unsigned)(tl % p->lpf);
        if (line == 0) {
            uint64_t f = tl / p->lpf;
            uint64_t need = pin_anaplay_frame_sample(ntsc, f + 1) - pin_anaplay_frame_sample(ntsc, f);
            int have_f = p->qn > 0, have_a = p->an >= need;
            if ((!have_f || !have_a) && !allow_underrun)
                break;
            if (have_f) {
                uint8_t *t = p->cur;
                p->cur = p->q[p->qh];
                p->q[p->qh] = t;
                p->qh = (p->qh + 1) % p->c.frames_max;
                p->qn--;
                p->have_cur = 1;
            } else if (p->c.black_on_underrun || !p->have_cur) {
                memcpy(p->cur, p->black, p->fsize);
                s->frames_black++;
            } else {
                s->frames_repeated++;
            }
            s->frames++;
        }
        uint64_t a0 = pin_aplay_sample_index(ntsc, tl);
        unsigned n = (unsigned)(pin_aplay_sample_index(ntsc, tl + 1) - a0);
        for (unsigned i = 0; i < n; i++) {
            if (p->an) {
                lr[2 * i] = p->aq[2 * p->ah];
                lr[2 * i + 1] = p->aq[2 * p->ah + 1];
                p->ah = (p->ah + 1) % p->c.audio_max;
                p->an--;
                s->samples_sent++;
            } else {
                lr[2 * i] = lr[2 * i + 1] = 0;
                s->samples_silence++;
                p->audio_debt++;
            }
        }
        int row = line_row(p, line + 1);
        const uint8_t *pix = NULL;
        size_t npix = 0;
        if (row >= 0) {
            pix = p->cur + (size_t)row * p->c.width * 2;
            npix = (size_t)p->c.width * 2;
            if (npix > PIN_APLAY_LINE_BYTES)
                npix = PIN_APLAY_LINE_BYTES;
        }
        pin_aplay_add_line(&p->w, (uint32_t)tl, lr, n, pix, npix);
        s->tl = tl + 1;
        s->lines++;
        made++;
    }
    s->lead_lines = s->have_status ? (int64_t)(s->tl - s->fpga_tl) : (int64_t)s->tl;
    s->video_bytes_raw = p->w.venc.bytes_video;
    s->video_bytes_sent = p->w.venc.bytes_coded;
    s->video_lines_raw = p->w.venc.lines_raw;
    s->video_lines_1d = p->w.venc.lines_1d;
    s->video_lines_2d = p->w.venc.lines_2d;
    return made;
}

int pin_anaplay_flush(pin_anaplay_t *p)
{
    return pin_aplay_flush(&p->w);
}

static uint64_t ext(uint64_t cur, uint32_t *last, uint32_t v, uint32_t mask)
{
    uint64_t d = (uint64_t)((v - *last) & mask);
    *last = v;
    return cur + d;
}

void pin_anaplay_status(pin_anaplay_t *p, const pin_aplay_status_t *st)
{
    pin_anaplay_stats_t *s = &p->st;
    if (!s->have_status) {
        s->have_status = 1;
        s->fpga_tl = st->tl & 0xffffff;
        s->fpga_s = st->s & 0xffffff;
        s->fpga_played = st->lines_played & 0xffff;
        s->fpga_underrun = st->lines_underrun & 0xffff;
        s->fpga_early = st->lines_early & 0xffff;
        s->fpga_late = st->lines_late & 0xffff;
        s->fpga_audio_empty = st->audio_empty & 0xffff;
        s->fpga_silence = st->audio_filled & 0xffff;
        p->r_tl = st->tl;
        p->r_s = st->s;
        p->r_played = st->lines_played;
        p->r_under = st->lines_underrun;
        p->r_early = st->lines_early;
        p->r_late = st->lines_late;
        p->r_empty = st->audio_empty;
        p->r_fill = st->audio_filled;
    } else {
        s->fpga_tl = ext(s->fpga_tl, &p->r_tl, st->tl, 0xffffff);
        s->fpga_s = ext(s->fpga_s, &p->r_s, st->s, 0xffffff);
        s->fpga_played = ext(s->fpga_played, &p->r_played, st->lines_played, 0xffff);
        s->fpga_underrun = ext(s->fpga_underrun, &p->r_under, st->lines_underrun, 0xffff);
        s->fpga_early = ext(s->fpga_early, &p->r_early, st->lines_early, 0xffff);
        s->fpga_late = ext(s->fpga_late, &p->r_late, st->lines_late, 0xffff);
        s->fpga_audio_empty = ext(s->fpga_audio_empty, &p->r_empty, st->audio_empty, 0xffff);
        s->fpga_silence = ext(s->fpga_silence, &p->r_fill, st->audio_filled, 0xffff);
    }
    s->framing_error = st->framing_error;
    s->lead_lines = (int64_t)(s->tl - s->fpga_tl);
}

const pin_anaplay_stats_t *pin_anaplay_stats(const pin_anaplay_t *p)
{
    return &p->st;
}

/* ------------------------------------------------------------------ A/V sync clip */

void pin_avsync_gen_default(pin_avsync_gen_t *g, int ntsc)
{
    memset(g, 0, sizeof(*g));
    g->ntsc = ntsc ? 1 : 0;
    g->period = 50;
    g->first = 10;
    g->beep_frames = 1;
    g->amp = 8192;
    g->width = 720;
    g->height = ntsc ? 480 : 576;
}

int pin_avsync_is_flash(const pin_avsync_gen_t *g, uint64_t f)
{
    return f >= g->first && g->period && (f - g->first) % g->period == 0;
}

void pin_avsync_frame(const pin_avsync_gen_t *g, uint64_t f, uint8_t *uyvy, unsigned stride)
{
    uint8_t y = pin_avsync_is_flash(g, f) ? 235 : 16;
    for (unsigned r = 0; r < g->height; r++) {
        uint8_t *d = uyvy + (size_t)r * stride;
        for (unsigned i = 0; i < g->width; i++) {
            d[2 * i] = 0x80;
            d[2 * i + 1] = y;
        }
        /* a frame counter in the top-left corner (8 x 2-pixel cells, binary), not part of the
         * mean luma test in practice (16 pixels of 720 x 576) */
        if (r < 8)
            for (unsigned b = 0; b < 8 && 2 * b + 1 < g->width; b++) {
                uint8_t v = ((f >> b) & 1) ? 180 : 40;
                d[4 * b + 1] = v;
                d[4 * b + 3] = v;
            }
    }
}

unsigned pin_avsync_audio(const pin_avsync_gen_t *g, uint64_t f, int16_t *pcm, unsigned cap)
{
    uint64_t s0 = pin_anaplay_frame_sample(g->ntsc, f), s1 = pin_anaplay_frame_sample(g->ntsc, f + 1);
    unsigned n = (unsigned)(s1 - s0);
    if (n > cap)
        n = cap;
    /* the last flash frame at or before f */
    int64_t fl = -1;
    if (g->period && f >= g->first)
        fl = (int64_t)(f - (f - g->first) % g->period);
    uint64_t b0 = fl >= 0 ? pin_anaplay_frame_sample(g->ntsc, (uint64_t)fl) : 0;
    uint64_t b1 = fl >= 0 ? pin_anaplay_frame_sample(g->ntsc, (uint64_t)fl + g->beep_frames) : 0;
    for (unsigned i = 0; i < n; i++) {
        uint64_t s = s0 + i;
        int16_t v = 0;
        if (fl >= 0 && s >= b0 && s < b1)
            v = (int16_t)lrint(g->amp * sin(2.0 * 3.14159265358979323846 * (double)(s - b0) / 48.0));
        pcm[2 * i] = v;
        pcm[2 * i + 1] = v;
    }
    return n;
}

void pin_avsync_check_init(pin_avsync_check_t *c)
{
    memset(c, 0, sizeof(*c));
    c->luma_delta = 64;
    c->level_thr = 1000;
    c->quiet_len = 480;
    c->confirm_win = 4;
    c->max_pair = 12000;
    c->video_first = c->video_last = c->video_end = -1;
}

void pin_avsync_check_frame(pin_avsync_check_t *c, const uint8_t *uyvy, unsigned width, unsigned height,
                            unsigned stride, int64_t pos)
{
    if (!uyvy || pos < 0)
        return;
    uint64_t sum = 0, n = 0;
    for (unsigned r = 8; r < height; r += 4)
        for (unsigned x = 16; x < width; x += 8) {
            sum += uyvy[(size_t)r * stride + 2 * x + 1];
            n++;
        }
    if (!n)
        return;
    double mean = (double)sum / (double)n;
    int flash = c->have_dark && mean >= c->dark + (double)c->luma_delta;
    if (flash && !c->prev_flash && c->nflash < PIN_AVSYNC_MAX)
        c->flashes[c->nflash++] = pos;
    if (!flash) {
        c->dark = mean;
        c->have_dark = 1;
    }
    c->prev_flash = flash;
    /* the span of the video: first frame start .. last frame start + its length (the one before) */
    if (c->video_first < 0)
        c->video_first = pos;
    int64_t len = c->video_last >= 0 && pos > c->video_last && pos - c->video_last < 4000 ? pos - c->video_last : 1920;
    c->video_last = pos;
    c->video_end = pos + len;
}

static void avs_sample(const pin_avsync_check_t *c, pin_avsync_chan_t *h, int64_t s, int v)
{
    int thr = c->level_thr, half = c->level_thr / 2;
    if (h->cand) {
        if (v > h->cand_wpeak)
            h->cand_wpeak = v;
        if (v > h->cand_peak)
            h->cand_peak = v;
        if (++h->cand_n % 48 == 0) {
            if (h->cand_wpeak < half) {
                /* a spike or a click, not a tone: back to waiting, still armed */
                h->spikes++;
                h->cand = 0;
                h->armed = 1;
                h->quiet = c->quiet_len;
            } else if ((unsigned)++h->cand_ok >= c->confirm_win) {
                int level = h->cand_peak / 8 > 0 ? h->cand_peak / 8 : 1;
                int64_t on = h->cand_cross;
                for (int j = 47; j >= 0; j--) {
                    on--;
                    if (h->pre[j] <= level)
                        break;
                }
                if (h->nonset < PIN_AVSYNC_MAX) {
                    h->onsets[h->nonset] = on;
                    h->peaks[h->nonset] = h->cand_peak;
                    h->lens[h->nonset] = 0;
                    h->nonset++;
                }
                h->cand = 0;
                h->in_beep = 1;
                h->last_loud = s;
            }
            h->cand_wpeak = 0;
        }
    } else if (v >= half) {
        h->quiet = 0;
        if (h->in_beep) {
            h->last_loud = s;
            if (v > h->peaks[h->nonset - 1])
                h->peaks[h->nonset - 1] = v;
        }
        if (v > thr && h->armed) {
            for (unsigned j = 0; j < 48; j++)
                h->pre[j] = h->hist[(h->hpos + j) % 48];   /* oldest first */
            h->cand = 1;
            h->cand_cross = s;
            h->cand_n = 1;
            h->cand_wpeak = h->cand_peak = v;
            h->cand_ok = 0;
            h->armed = 0;
        }
    } else if (++h->quiet >= c->quiet_len) {
        h->armed = 1;
        if (h->in_beep) {
            h->lens[h->nonset - 1] = (unsigned)(h->last_loud - h->onsets[h->nonset - 1] + 1);
            h->in_beep = 0;
        }
    }
    h->hist[h->hpos] = v;
    h->hpos = (h->hpos + 1) % 48;
}

void pin_avsync_check_audio(pin_avsync_check_t *c, uint64_t first, const int16_t *pcm, unsigned n)
{
    if (!c->have_audio) {
        c->have_audio = 1;
        c->audio_first = first;
    }
    for (unsigned i = 0; i < n; i++)
        for (unsigned k = 0; k < 2; k++)
            avs_sample(c, &c->ch[k], (int64_t)(first + i), abs(pcm[2 * i + k]));
    c->samples = first + n;
}

static int64_t avs_abs(int64_t d)
{
    return d < 0 ? -d : d;
}

void pin_avsync_check_result(const pin_avsync_check_t *c, pin_avsync_result_t *r)
{
    memset(r, 0, sizeof(*r));
    r->flashes = c->nflash;
    for (unsigned k = 0; k < 2; k++) {
        r->ch_onsets[k] = c->ch[k].nonset;
        r->ch_spikes[k] = c->ch[k].spikes;
    }
    r->channel = c->ch[1].nonset > c->ch[0].nonset ? 1 : 0;
    const pin_avsync_chan_t *h = &c->ch[r->channel];
    r->onsets = h->nonset;
    unsigned nlen = 0;
    double lsum = 0;
    for (unsigned i = 0; i < h->nonset; i++) {
        if (h->peaks[i] > r->beep_peak)
            r->beep_peak = h->peaks[i];
        if (h->lens[i]) {
            lsum += h->lens[i];
            nlen++;
        }
    }
    r->beep_len = nlen ? lsum / nlen : 0;

    /* each flash with the nearest unused beep within max_pair */
    unsigned char used[PIN_AVSYNC_MAX];
    memset(used, 0, sizeof(used));
    int64_t mp = (int64_t)c->max_pair;
    int64_t a0 = (int64_t)c->audio_first + c->quiet_len, a1 = (int64_t)c->samples;
    int64_t v0 = c->video_first, v1 = c->video_end;
    double sum = 0;
    for (unsigned j = 0; j < c->nflash; j++) {
        int64_t f = c->flashes[j];
        int best = -1;
        for (unsigned i = 0; i < h->nonset; i++) {
            int64_t d = h->onsets[i] - f;
            if (used[i] || avs_abs(d) > mp)
                continue;
            if (best < 0 || avs_abs(d) < avs_abs(h->onsets[best] - f))
                best = (int)i;
        }
        if (best < 0) {
            if (!c->have_audio || f - mp < a0 || f + mp + 48 * (int64_t)c->confirm_win > a1)
                r->edge_flashes++;
            else
                r->unpaired_flashes++;
            continue;
        }
        used[best] = 1;
        double d = (double)(h->onsets[best] - f);
        if (!r->pairs || d < r->min)
            r->min = d;
        if (!r->pairs || d > r->max)
            r->max = d;
        sum += d;
        r->pairs++;
    }
    for (unsigned i = 0; i < h->nonset; i++) {
        if (used[i])
            continue;
        int64_t on = h->onsets[i];
        if (v0 < 0 || on - mp < v0 || on + mp > v1)
            r->edge_onsets++;
        else
            r->unpaired_onsets++;
    }
    if (r->pairs) {
        r->mean = sum / r->pairs;
        r->spread = r->max - r->min;
        r->mean_ms = r->mean / 48.0;
    }
}
