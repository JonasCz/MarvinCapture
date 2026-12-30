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

#include "marvin_afit.h"

#include <math.h>
#include <pthread.h>
#include <string.h>

#define PHASES 512
#define AFIT_PI 3.14159265358979323846

/* ------------------------------------------------------------------ controller */

void marvin_afit_init(marvin_afit_t *f, double spf)
{
    memset(f, 0, sizeof(*f));
    f->spf = spf;
}

static double median(const double *v, unsigned n)
{
    double s[MARVIN_AFIT_HIST];
    for (unsigned i = 0; i < n; i++) {
        unsigned j = i;
        for (; j && s[j - 1] > v[i]; j--)
            s[j] = s[j - 1];
        s[j] = v[i];
    }
    return n & 1 ? s[n / 2] : 0.5 * (s[n / 2 - 1] + s[n / 2]);
}

static double clampd(double v, double lim)
{
    return v > lim ? lim : v < -lim ? -lim : v;
}

/* the source's own frame length, from the frame starts since the last jump */
static void drift_update(marvin_afit_t *f, uint64_t k, int64_t pos)
{
    if (f->nwin) {
        double want = (double)(k - f->win_k[f->nwin - 1]) * (f->spf + f->drift);
        if (fabs((double)(pos - f->win_pos[f->nwin - 1]) - want) > f->spf * MARVIN_AFIT_MAX_DRIFT)
            f->nwin = 0;   /* a jump: measure again (the rate so far stays until then) */
    }
    if (f->nwin == MARVIN_AFIT_WIN + 1) {
        memmove(f->win_pos, f->win_pos + 1, MARVIN_AFIT_WIN * sizeof(f->win_pos[0]));
        memmove(f->win_k, f->win_k + 1, MARVIN_AFIT_WIN * sizeof(f->win_k[0]));
        f->nwin--;
    }
    f->win_pos[f->nwin] = pos;
    f->win_k[f->nwin++] = k;
    if (f->nwin <= 8)
        return;
    double d = (double)(pos - f->win_pos[0]) / (double)(k - f->win_k[0]) - f->spf;
    if (f->nwin <= MARVIN_AFIT_WIN / 2 && fabs(d) < 8.0)
        return;   /* far off is clear after a few frames; little needs a longer look */
    /* under a sample a frame (0.05 %): the positions' own noise, or a start that moved by a few lines */
    f->drift = fabs(d) < 1.0 ? 0 : clampd(d, f->spf * MARVIN_AFIT_MAX_DRIFT);
}

int marvin_afit_next(marvin_afit_t *f, uint64_t k, int64_t frame_pos, int64_t audio_pos, unsigned n, int trusted,
                     int64_t *cut)
{
    double now = (double)(frame_pos - audio_pos);
    *cut = 0;
    if (trusted) {
        if (f->ne == MARVIN_AFIT_HIST)
            memmove(f->e, f->e + 1, --f->ne * sizeof(f->e[0]));
        f->e[f->ne++] = now;
        drift_update(f, k, frame_pos);
    } else if (fabs(now) > 2 * MARVIN_AFIT_CUT * f->spf) {
        /* an unlocked stretch: its positions are not followed, but audio and picture must not part */
        f->ne = 1;
        f->e[0] = now;
    }
    double e = f->ne ? median(f->e, f->ne) : 0;
    if (fabs(e) > MARVIN_AFIT_CUT * f->spf && (f->ne >= 3 || !trusted)) {
        *cut = (int64_t)llrint(e);
        for (unsigned i = 0; i < f->ne; i++)
            f->e[i] -= (double)*cut;
        e -= (double)*cut;
        f->cuts++;
        f->corr = f->acc = 0;
        f->active = 0;
    }
    f->off = e;
    if (fabs(e) > f->off_max)
        f->off_max = fabs(e);
    if (!f->active && f->ne >= 3 && fabs(e) > MARVIN_AFIT_DEADBAND)
        f->active = 1;
    if (f->active && fabs(e) <= 1.0) {
        f->active = 0;
        f->corr = f->acc = 0;
    }
    if (f->active) {
        /* at most 1 %, eased out over the last samples and in by a fifth of that per frame */
        double max = MARVIN_AFIT_MAX_RATE * f->spf, want = clampd(e / 5, max);
        if (fabs(want) < 1)
            want = e < 0 ? -1 : 1;
        f->corr += clampd(want - f->corr, max / 5);
    }
    if (!f->active && f->drift == 0) {
        f->acc = 0;
        return (int)n;
    }
    f->acc += f->drift + f->corr;
    int d = (int)lrint(f->acc);
    f->acc -= d;
    /* what the next frame's offset will be: this correction is on its way */
    for (unsigned i = 0; i < f->ne; i++)
        f->e[i] += f->drift - d;
    if (d)
        f->fitted++;
    return (int)n + d;
}

/* ------------------------------------------------------------------ resampler */

/* h[p][i]: the weight of the source sample at i - (TAPS - 1) for a position p / PHASES past a sample */
static float g_h[PHASES + 1][2 * MARVIN_AFIT_TAPS];
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static double bessel_i0(double x)
{
    double s = 1, t = 1;
    for (int k = 1; k < 40; k++) {
        t *= (x / (2 * k)) * (x / (2 * k));
        s += t;
    }
    return s;
}

static void table_make(void)
{
    const double beta = 9.0;
    for (unsigned p = 0; p <= PHASES; p++) {
        double h[2 * MARVIN_AFIT_TAPS], sum = 0;
        for (unsigned i = 0; i < 2 * MARVIN_AFIT_TAPS; i++) {
            double x = (double)i - (MARVIN_AFIT_TAPS - 1) - (double)p / PHASES, r = x / MARVIN_AFIT_TAPS;
            double w = fabs(r) >= 1 ? 0 : bessel_i0(beta * sqrt(1 - r * r)) / bessel_i0(beta);
            h[i] = (fabs(x) < 1e-12 ? 1.0 : sin(AFIT_PI * x) / (AFIT_PI * x)) * w;
            sum += h[i];
        }
        for (unsigned i = 0; i < 2 * MARVIN_AFIT_TAPS; i++)
            g_h[p][i] = (float)(h[i] / sum);
    }
}

void marvin_afit_table(void)
{
    pthread_once(&g_once, table_make);
}

static int16_t clip16(double v)
{
    long r = lrint(v);
    return (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
}

static const int16_t *at_clamped(const int16_t *buf, size_t len, int64_t i)
{
    return buf + 2 * (i < 0 ? 0 : (size_t)i >= len ? len - 1 : (size_t)i);
}

void marvin_afit_resample(const int16_t *buf, size_t len, size_t at, unsigned c, int16_t *out, unsigned n)
{
    if (!len) {
        memset(out, 0, (size_t)n * 4);
        return;
    }
    if (c == n && at + n <= len) {
        memcpy(out, buf + 2 * at, (size_t)n * 4);
        return;
    }
    marvin_afit_table();
    for (unsigned k = 0; k < n; k++) {
        uint64_t num = (uint64_t)k * c;
        int64_t i0 = (int64_t)at + (int64_t)(num / n);
        double ph = (double)(num % n) / n * PHASES;
        unsigned p = (unsigned)ph;
        double t = ph - p, l = 0, r = 0;
        for (unsigned i = 0; i < 2 * MARVIN_AFIT_TAPS; i++) {
            const int16_t *s = at_clamped(buf, len, i0 + (int64_t)i - (MARVIN_AFIT_TAPS - 1));
            double w = g_h[p][i] + t * (g_h[p + 1][i] - g_h[p][i]);
            l += w * s[0];
            r += w * s[1];
        }
        out[2 * k] = clip16(l);
        out[2 * k + 1] = clip16(r);
    }
}

void marvin_afit_crossfade(const int16_t *buf, size_t len, size_t old_at, int16_t *out, unsigned n)
{
    unsigned x = n < MARVIN_AFIT_XFADE ? n : MARVIN_AFIT_XFADE;
    for (unsigned k = 0; len && k < x; k++) {
        double g = 0.5 * (1.0 - cos(AFIT_PI * (k + 1) / (x + 1)));
        const int16_t *o = at_clamped(buf, len, (int64_t)(old_at + k));
        out[2 * k] = clip16(o[0] + (out[2 * k] - o[0]) * g);
        out[2 * k + 1] = clip16(o[1] + (out[2 * k + 1] - o[1]) * g);
    }
}
