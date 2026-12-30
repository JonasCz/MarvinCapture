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

#include "marvin_usbtest_opts.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_TIME_MS (24.0 * 86400.0 * 1000.0)

/* digits and a point only: no sign, hex, exponent, nan or inf (strtod takes them all) */
static int number(const char *s, double *v, const char **end)
{
    size_t n = s ? strspn(s, "0123456789.") : 0;
    if (!n || n >= 32)
        return -1;
    char digits[32], *e = NULL;
    memcpy(digits, s, n);
    digits[n] = 0;
    *v = strtod(digits, &e);
    if (e != digits + n)
        return -1;
    *end = s + n;
    return 0;
}

static int integer(const char *s, unsigned lo, unsigned hi, unsigned *v)
{
    if (!s || !*s)
        return -1;
    unsigned long long n = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || n > 0xffffffffull)
            return -1;
        n = n * 10u + (unsigned)(*s - '0');
    }
    if (n < lo || n > hi)
        return -1;
    *v = (unsigned)n;
    return 0;
}

int marvin_usbtest_parse_time(const char *s, unsigned *ms)
{
    double v;
    const char *e;
    if (number(s, &v, &e) != 0)
        return -1;
    double unit = 1000.0;
    if (*e == 's' || *e == 'm' || *e == 'h') {
        unit = *e == 's' ? 1000.0 : *e == 'm' ? 60000.0 : 3600000.0;
        e++;
    }
    double t = v * unit;
    if (*e || !(t >= 1.0) || t > MAX_TIME_MS)
        return -1;
    *ms = (unsigned)(t + 0.5);
    return 0;
}

int marvin_usbtest_parse_rates(const char *s, double *out, unsigned max)
{
    unsigned n = 0;
    if (!s)
        return -1;
    for (;;) {
        size_t len = strcspn(s, ",");
        double v = 0;
        if ((len == 3 && !strncmp(s, "max", 3)) || (len == 4 && !strncmp(s, "flat", 4)) || (len == 1 && *s == '0')) {
            v = 0;
        } else {
            const char *e;
            if (number(s, &v, &e) != 0 || e != s + len || !(v > 0) || v > 48)
                return -1;
        }
        if (n >= max)
            return -1;
        out[n++] = v;
        s += len;
        if (!*s)
            return (int)n;
        s++;
    }
}

static int fail(char *err, size_t cap, const char *fmt, const char *a)
{
    if (err && cap)
        snprintf(err, cap, fmt, a);
    return -1;
}

int marvin_usbtest_opts_parse(int argc, char **argv, marvin_usbtest_opts_t *o, char *err, size_t cap)
{
    memset(o, 0, sizeof(*o));
    o->audio_hz = MARVIN_USBTEST_AUDIO_HZ;
    if (err && cap)
        err[0] = 0;
    int audio_rate = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            o->help = 1;
            return 0;
        }
        if (!strcmp(a, "--burst"))
            o->burst = 1;
        else if (!strcmp(a, "--no-audio"))
            o->no_audio = 1;
        else if (!strcmp(a, "--i2c-load"))
            o->i2c_load = 1;
        else if (!strcmp(a, "--stop-on-error"))
            o->stop_on_error = 1;
        else if (!strcmp(a, "--debug"))
            o->debug = 1;
        else {
            static const char *const with_value[] = { "-d", "--rate", "--time", "--soak", "--pattern", "--route",
                                                      "--audio-rate", "--stall", "--queue-ms", "--transfer-bytes",
                                                      "--json", "--save-bad" };
            int known = 0;
            for (size_t k = 0; k < sizeof(with_value) / sizeof(with_value[0]); k++)
                known |= !strcmp(a, with_value[k]);
            if (!known)
                return fail(err, cap, "unknown option %s", a);
            if (i + 1 >= argc)
                return fail(err, cap, "%s needs a value", a);
            const char *v = argv[++i];
            if (!strcmp(a, "-d")) {
                o->device = v;
            } else if (!strcmp(a, "--rate")) {
                int n = marvin_usbtest_parse_rates(v, o->rates, MARVIN_USBTEST_MAX_STEPS);
                if (n < 0)
                    return fail(err, cap, "--rate %s: MB/s above 0 up to 48, or max, separated by commas", v);
                o->nrates = (unsigned)n;
            } else if (!strcmp(a, "--time")) {
                if (marvin_usbtest_parse_time(v, &o->step_ms) != 0 || o->step_ms < 500)
                    return fail(err, cap, "--time %s: at least 0.5 s (e.g. 5s, 2m)", v);
            } else if (!strcmp(a, "--soak")) {
                if (marvin_usbtest_parse_time(v, &o->soak_ms) != 0 || o->soak_ms < 1000)
                    return fail(err, cap, "--soak %s: at least 1 s (e.g. 10m, 1h)", v);
            } else if (!strcmp(a, "--pattern")) {
                static const char *const names[] = { "prbs", "switch", "count", "zero" };
                int p = -1;
                for (int k = 0; k < 4; k++)
                    if (!strcmp(v, names[k]) || (v[0] == '0' + k && !v[1]))
                        p = k;
                if (p < 0)
                    return fail(err, cap, "--pattern %s: prbs, switch, count or zero", v);
                o->pattern = (unsigned)p;
            } else if (!strcmp(a, "--route")) {
                if (!strcmp(v, "auto"))
                    o->route = MARVIN_USBTEST_ROUTE_AUTO;
                else if (!strcmp(v, "cpu"))
                    o->route = MARVIN_USBTEST_ROUTE_CPU;
                else if (!strcmp(v, "direct"))
                    o->route = MARVIN_USBTEST_ROUTE_DIRECT;
                else
                    return fail(err, cap, "--route %s: auto, cpu or direct", v);
            } else if (!strcmp(a, "--audio-rate")) {
                if (integer(v, 1000, 192000, &o->audio_hz) != 0)
                    return fail(err, cap, "--audio-rate %s: 1000..192000 samples per second", v);
                audio_rate = 1;
            } else if (!strcmp(a, "--stall")) {
                char ms[16];
                const char *slash = strchr(v, '/');
                size_t len = slash ? (size_t)(slash - v) : strlen(v);
                if (len >= sizeof(ms))
                    len = sizeof(ms) - 1;
                memcpy(ms, v, len);
                ms[len] = 0;
                o->stall_every_ms = MARVIN_USBTEST_STALL_EVERY_MS;
                if (integer(ms, 1, 10000, &o->stall_ms) != 0 ||
                    (slash && integer(slash + 1, 2, 600000, &o->stall_every_ms) != 0) ||
                    o->stall_every_ms <= o->stall_ms)
                    return fail(err, cap, "--stall %s: MS or MS/EVERY, MS 1..10000 and below EVERY (1000)", v);
            } else if (!strcmp(a, "--queue-ms")) {
                if (integer(v, 10, 5000, &o->queue_ms) != 0)
                    return fail(err, cap, "--queue-ms %s: 10..5000", v);
            } else if (!strcmp(a, "--transfer-bytes")) {
                if (integer(v, 512, 65536, &o->transfer_bytes) != 0 || o->transfer_bytes % 512)
                    return fail(err, cap, "--transfer-bytes %s: a multiple of 512, 512..65536", v);
            } else if (!strcmp(a, "--json")) {
                o->json = v;
            } else {
                o->save_bad = v;
            }
        }
    }
    if (o->soak_ms && o->step_ms)
        return fail(err, cap, "%s", "--soak and --time exclude each other");
    if (o->soak_ms && o->nrates > 1)
        return fail(err, cap, "%s", "--soak runs one rate");
    if (o->no_audio && audio_rate)
        return fail(err, cap, "%s", "--no-audio and --audio-rate exclude each other");
    return 0;
}

size_t marvin_usbtest_plan(const marvin_usbtest_opts_t *o, marvin_usbtest_plan_t *out)
{
    size_t ndef;
    const marvin_usbtest_step_t *def = marvin_usbtest_steps(&ndef);
    double soak = MARVIN_USBTEST_SOAK_MBS;
    const double *rates = o->rates;
    size_t n = o->nrates;
    if (o->soak_ms && !n) {
        rates = &soak;
        n = 1;
    }
    size_t count = n ? n : ndef;
    if (count > MARVIN_USBTEST_MAX_STEPS)
        count = MARVIN_USBTEST_MAX_STEPS;
    unsigned hz = o->audio_hz ? o->audio_hz : MARVIN_USBTEST_AUDIO_HZ;
    for (size_t i = 0; i < count; i++) {
        marvin_usbtest_plan_t *p = &out[i];
        memset(p, 0, sizeof(*p));
        p->wire_mbs = n ? rates[i] : def[i].wire_mbs;
        p->stands_for = "";
        for (size_t k = 0; k < ndef; k++)
            if (def[k].wire_mbs == p->wire_mbs)
                p->stands_for = def[k].stands_for;
        p->duration_ms = o->soak_ms ? o->soak_ms : o->step_ms ? o->step_ms : MARVIN_USBTEST_STEP_MS;
        marvin_usbtest_gen_cfg_t *g = &p->gen;
        g->pattern = o->pattern;
        g->audio = !o->no_audio;
        g->flat_out = p->wire_mbs <= 0;
        g->burst = o->burst && !g->flat_out;
        g->data_len = g->flat_out ? MARVIN_USBTEST_DATA_MAX : marvin_usbtest_record_len(p->wire_mbs);
        g->rate_a = g->rate_b = g->flat_out ? 65535u : marvin_usbtest_rate_word(p->wire_mbs);
        g->records_a = g->records_b = 256;
        if (g->burst) {
            /* 1.5 x for half the time, 0.5 x for the other half: the step's rate on average (3:1 records);
             * above 32 MB/s phase A is at the generator's limit and the average is lower */
            g->rate_a = marvin_usbtest_rate_word(p->wire_mbs * 1.5);
            g->rate_b = marvin_usbtest_rate_word(p->wire_mbs * 0.5);
            g->records_a = 192;
            g->records_b = 64;
        }
        g->audio_period = (MARVIN_USBTEST_CLOCK_HZ + hz / 2) / hz;
    }
    return count;
}

double marvin_usbtest_cover_ms(uint64_t video_bytes, double wire_mbs, double audio_reads_ms)
{
    double mbs = wire_mbs > 0 ? wire_mbs : MARVIN_USBTEST_FLAT_MBS;
    double ms = (double)video_bytes / (mbs * 1000.0);
    return audio_reads_ms > 0 && audio_reads_ms < ms ? audio_reads_ms : ms;
}

double marvin_usbtest_audio_reads_ms(int direct, unsigned transfers, unsigned hz)
{
    if (!hz)
        return 0;
    return (double)transfers * (direct ? 8.0 : 1.0) * MARVIN_USBTEST_AUDIO_SAMPLES * 1000.0 / hz;
}

int marvin_usbtest_stall_text(unsigned stall_ms, double cover_ms, char *buf, size_t cap)
{
    if (cover_ms >= stall_ms)
        return snprintf(buf, cap, "warning: forced stall %u ms: the queue covers %.0f ms, all of it, so the stall "
                                  "does not reach the unit", stall_ms, cover_ms);
    return snprintf(buf, cap, "forced stall %u ms: the queue covers %.0f ms (%.0f %%)", stall_ms, cover_ms,
                    stall_ms ? cover_ms * 100.0 / stall_ms : 0.0);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

void marvin_usbtest_unit_peaks(marvin_usbtest_unit_t *u, const uint8_t r30[4])
{
    unsigned hw = r30[0] | (unsigned)r30[1] << 8, wait = r30[2] | (unsigned)r30[3] << 8;
    if (hw > u->fifo_high_water)
        u->fifo_high_water = hw;
    if (wait > u->wait_ticks)
        u->wait_ticks = wait;
}

void marvin_usbtest_unit_counters(const uint8_t r34[12], uint32_t *cut, uint32_t *records, uint32_t *samples)
{
    *cut = le32(r34);
    *records = le32(r34 + 4);
    *samples = le32(r34 + 8);
}

unsigned marvin_usbtest_packet_timeout_ms(unsigned stall_ms)
{
    return stall_ms ? stall_ms + 1000u : 1000u;
}

double marvin_usbtest_expected_records(const marvin_usbtest_gen_cfg_t *g, double ms)
{
    if (g->flat_out || !g->rate_a || (g->burst && !g->rate_b))
        return 0;
    double len = (double)g->data_len + MARVIN_USBTEST_OVERHEAD;
    double a = (double)MARVIN_USBTEST_CLOCK_HZ * g->rate_a / 65536.0;  /* record bytes per second */
    if (!g->burst)
        return a * ms / 1000.0 / len;
    double b = (double)MARVIN_USBTEST_CLOCK_HZ * g->rate_b / 65536.0;
    double cycle = g->records_a * len / a + g->records_b * len / b;
    return (double)(g->records_a + g->records_b) * ms / 1000.0 / cycle;
}

double marvin_usbtest_expected_samples(const marvin_usbtest_gen_cfg_t *g, double ms)
{
    unsigned period = g->audio_period < 16 ? 16 : g->audio_period;
    return g->audio ? (double)MARVIN_USBTEST_CLOCK_HZ / period * ms / 1000.0 : 0;
}

/* |got - want| within share of want plus slack */
static int near_(double got, double want, double share, double slack)
{
    double off = got > want ? got - want : want - got;
    return off <= want * share + slack;
}

int marvin_usbtest_made(const marvin_usbtest_made_t *m, char *why, size_t cap)
{
    const marvin_usbtest_gen_cfg_t *g = m->gen;
    const marvin_usbtest_counts_t *v = &m->got->video;
    double records = marvin_usbtest_expected_records(g, m->ms);
    double samples = marvin_usbtest_expected_samples(g, m->ms);
    if (why && cap)
        why[0] = 0;
    if (!m->records && (g->flat_out || records >= 2))
        return fail(why, cap, "%s", "no records");
    if (g->audio && !m->samples && samples >= 240)
        return fail(why, cap, "%s", "no audio samples");
    if (m->past_mark)
        return fail(why, cap, "%s", "the unit's counters are below what arrived");
    if (v->cut > m->cut_max || (uint64_t)m->cut > v->cut + v->missing + v->corrupt + 1u)
        return fail(why, cap, "%s", "the CUT records that arrived do not agree with register 34");
    char text[96];
    if (!g->flat_out && !near_(m->records, records, 0.02, marvin_usbtest_expected_records(g, 20 + m->slack_ms) + 2 +
                                                              (g->burst ? g->records_a / 2.0 : 0))) {
        snprintf(text, sizeof(text), "%lu records, about %.0f at the rate set", (unsigned long)m->records, records);
        return fail(why, cap, "%s", text);
    }
    if (g->audio && !near_(m->samples, samples, 0.01, marvin_usbtest_expected_samples(g, 20 + m->slack_ms) + 120)) {
        snprintf(text, sizeof(text), "%lu audio samples, about %.0f at the rate set", (unsigned long)m->samples,
                 samples);
        return fail(why, cap, "%s", text);
    }
    return 0;
}

int marvin_usbtest_drain(int passed, uint64_t quiet_ms, uint64_t elapsed_ms, unsigned stall_ms)
{
    if (passed)
        return MARVIN_USBTEST_DRAIN_DONE;
    /* a forced stall is quiet too: longer than one */
    if (quiet_ms >= (stall_ms + 300u > 500u ? stall_ms + 300u : 500u))
        return MARVIN_USBTEST_DRAIN_QUIET;
    if (elapsed_ms >= 5000u + 2u * (uint64_t)stall_ms)
        return MARVIN_USBTEST_DRAIN_TIMEOUT;
    return MARVIN_USBTEST_DRAIN_WAIT;
}

void marvin_usbtest_account(marvin_usbtest_result_t *r, const marvin_usbtest_stats_t *v, const marvin_fpkt_stats_t *f,
                            const marvin_usbtest_unit_t *u)
{
    r->v = *v;
    r->packets_lost = r->framing_errors = r->header_dropped = 0;
    for (int s = 0; s < MARVIN_FPKT_STREAMS; s++) {
        r->packets_lost += f->stream[s].lost;
        r->framing_errors += f->stream[s].framing_errors;
        r->header_dropped += f->stream[s].dropped;
    }
    r->crc_errors = f->crc_errors[0] + f->crc_errors[1];
    r->bad_headers = f->bad_headers;
    r->framing_errors += f->short_bytes ? 1 : 0;
    memcpy(r->fillq, f->stream[MARVIN_FPKT_ST_VIDEO].fillq, sizeof(r->fillq));
    r->fifo_bytes = MARVIN_USBTEST_FIFO_BYTES;
    r->fifo_high_water = u->fifo_high_water;
    r->unit_wait_ms = (double)u->wait_ticks * 16.0 * 1000.0 / MARVIN_USBTEST_CLOCK_HZ;
    r->have_unit_dropped = u->have_start && u->have_end;
    r->unit_dropped = r->have_unit_dropped ? u->dropped_end - u->dropped_start : 0;
    if (u->have_end) {
        r->unit_cut = u->cut;
        r->unit_records = u->records;
        r->unit_samples = u->samples;
    }
    r->audio_ring_pct = u->have_ring && u->ring_size ? (int)(u->ring_max * 100u / u->ring_size) : -1;
}

void marvin_usbtest_usb_error(marvin_usbtest_result_t *r, const char *text)
{
    r->usb_errors++;
    if (!r->usb_error[0])
        snprintf(r->usb_error, sizeof(r->usb_error), "%s", text);
}
