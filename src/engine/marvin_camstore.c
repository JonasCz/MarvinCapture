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

#include "marvin_camstore.h"

#include "marvin_settings.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VERSION "2"             /* of the ways' format */
#define KEYS (MARVIN_DM_WAYS + 14)

int marvin_camid_guid_ok(uint32_t hi, uint32_t lo)
{
    return hi != 0 && hi != 0xffffffffu && lo != 0 && lo != 0xffffffffu && hi >> 8 != 0xffffffu;
}

static int same_text(const char *a, const char *b)
{
    while (*a && tolower((unsigned char)*a) == tolower((unsigned char)*b))
        a++, b++;
    return !*a && !*b;
}

static int has_model(const marvin_camid_t *id)
{
    return id->model[0] && !same_text(id->model, id->vendor);
}

int marvin_camid_section(const marvin_camid_t *id, char *out, size_t cap)
{
    if (!out || !cap)
        return 0;
    out[0] = 0;
    if (!id)
        return 0;
    if (marvin_camid_guid_ok(id->guid_hi, id->guid_lo)) {
        snprintf(out, cap, "%08X%08X", (unsigned)id->guid_hi, (unsigned)id->guid_lo);
        return 1;
    }
    if (!has_model(id))
        return 0;
    /* cut so that a long vendor name leaves room for the model */
    snprintf(out, cap < MARVIN_SETTINGS_SECTION_MAX ? cap : MARVIN_SETTINGS_SECTION_MAX, "model %.24s%s%.32s", id->vendor, id->vendor[0] ? " " : "",
             id->model);
    for (char *p = out; *p; p++)        /* what a section's header can hold */
        if (!isalnum((unsigned char)*p) && !strchr(" ._-", *p))
            *p = '_';
    for (size_t n = strlen(out); n && out[n - 1] == ' '; n--)
        out[n - 1] = 0;
    return 1;
}

int marvin_camid_same(const marvin_camid_t *a, const marvin_camid_t *b)
{
    return a->guid_hi == b->guid_hi && a->guid_lo == b->guid_lo && !strcmp(a->vendor, b->vendor) && !strcmp(a->model, b->model);
}

/* ---- the values -------------------------------------------------------- */

static void way_key(int way, char *out, size_t cap)
{
    if (marvin_dm_is_cue(way))
        snprintf(out, cap, "cue_%s", way == MARVIN_DM_CUE_BACK ? "back" : "fwd");
    else if (way >= MARVIN_DM_REW)
        snprintf(out, cap, "%s", way == MARVIN_DM_REW ? "rew" : "ff");
    else        /* the operand of PLAY: 4f, 4e ... back, 3f ... forward */
        snprintf(out, cap, "search_%02x", way < MARVIN_DM_FWD ? 0x4f - way : 0x3f - (way - MARVIN_DM_FWD));
}

static const struct { size_t at; double lo, hi; } WAY_EST[] = {
    { offsetof(marvin_dm_way_t, v), 1, 400 },        { offsetof(marvin_dm_way_t, start), 0, 60 }, { offsetof(marvin_dm_way_t, run_on), -60, 600 },
    { offsetof(marvin_dm_way_t, play), 0, 60 },      { offsetof(marvin_dm_way_t, miss), -60, 60 },
};
#define WAY_ESTS ((int)(sizeof(WAY_EST) / sizeof(WAY_EST[0])))

static size_t put_est(char *out, size_t cap, const marvin_dm_est_t *e)
{
    const int n = snprintf(out, cap, " %.3f %.3f %d", e->mean, e->spread, e->n < 1000 ? e->n : 1000);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

/* The next number of a line; 0 at its end or at anything else. */
static int number(const char **p, double *v)
{
    char *end;
    *v = strtod(*p, &end);
    if (end == *p || !isfinite(*v))
        return 0;
    *p = end;
    return 1;
}

static int get_est(const char **p, marvin_dm_est_t *e, double lo, double hi)
{
    double mean, spread, n;
    if (!number(p, &mean) || !number(p, &spread) || !number(p, &n) || n < 0 || n > 1e6 || spread < 0 || spread > 600)
        return 0;
    if (n >= 1 && (mean < lo || mean > hi))
        return 0;
    memset(e, 0, sizeof(*e));
    if (n >= 1) {
        e->mean = mean;
        e->spread = spread;
        e->n = (int)n;
    }
    return 1;
}

static int way_known(const marvin_dm_way_t *w)
{
    return w->ok || w->failed_before || w->v.n || w->start.n || w->run_on.n || w->play.n || w->miss.n || w->pairs;
}

static void put_way(char *out, size_t cap, const marvin_dm_way_t *w)
{
    /* the last MARVIN_DM_PAIRS of any number: it goes on in the right place */
    const int pairs = w->pairs > MARVIN_DM_PAIRS ? MARVIN_DM_PAIRS + w->pairs % MARVIN_DM_PAIRS : w->pairs;
    size_t at = (size_t)snprintf(out, cap, "%d", w->ok ? w->ok : w->failed_before ? -1 : 0);
    for (int i = 0; i < WAY_ESTS; i++)
        at += put_est(out + at, cap - at, (const marvin_dm_est_t *)((const char *)w + WAY_EST[i].at));
    at += (size_t)snprintf(out + at, cap - at, " %d", pairs);
    for (int i = 0; i < pairs && i < MARVIN_DM_PAIRS && at < cap; i++)
        at += (size_t)snprintf(out + at, cap - at, " %.2f %.2f", w->pair_t[i], w->pair_d[i]);
    const int runs = w->runs > MARVIN_DM_PAIRS ? MARVIN_DM_PAIRS + w->runs % MARVIN_DM_PAIRS : w->runs;
    if (at < cap)
        at += (size_t)snprintf(out + at, cap - at, " %d", runs);
    for (int i = 0; i < runs && i < MARVIN_DM_PAIRS && at < cap; i++)
        at += (size_t)snprintf(out + at, cap - at, " %.1f %.2f", w->run_v[i], w->run_d[i]);
}

/* REW's or FF's profile: the shares since the tape moved, then those by the distance to the end. */
static void put_profile(char *out, size_t cap, const marvin_dm_profile_t *p)
{
    size_t at = 0;
    for (int i = 0; i < MARVIN_DM_UPS + MARVIN_DM_NEARS; i++)
        at += put_est(out + at, cap - at, i < MARVIN_DM_UPS ? &p->up[i] : &p->ahead[i - MARVIN_DM_UPS]);
    memmove(out, out + 1, strlen(out));     /* its leading blank */
}

static int get_profile(const char *s, marvin_dm_profile_t *out)
{
    marvin_dm_profile_t p;
    memset(&p, 0, sizeof(p));
    for (int i = 0; i < MARVIN_DM_UPS + MARVIN_DM_NEARS; i++)
        if (!get_est(&s, i < MARVIN_DM_UPS ? &p.up[i] : &p.ahead[i - MARVIN_DM_UPS], 0.001, 1.5))
            return 0;
    *out = p;
    return 1;
}

/* All of a line, or nothing of it. */
static int get_way(const char *p, marvin_dm_way_t *out)
{
    marvin_dm_way_t w;
    double ok, pairs;
    memset(&w, 0, sizeof(w));
    if (!number(&p, &ok) || ok < -1 || ok > 1)
        return 0;
    for (int i = 0; i < WAY_ESTS; i++)
        if (!get_est(&p, (marvin_dm_est_t *)((char *)&w + WAY_EST[i].at), WAY_EST[i].lo, WAY_EST[i].hi))
            return 0;
    if (!number(&p, &pairs) || pairs < 0 || pairs >= 2 * MARVIN_DM_PAIRS)
        return 0;
    for (int i = 0; i < (int)pairs && i < MARVIN_DM_PAIRS; i++)
        if (!number(&p, &w.pair_t[i]) || !number(&p, &w.pair_d[i]) || w.pair_t[i] < 0 || w.pair_t[i] > 36000 || w.pair_d[i] < 0 || w.pair_d[i] > 360000)
            return 0;
    double runs;
    if (!number(&p, &runs) || runs < 0 || runs >= 2 * MARVIN_DM_PAIRS)
        return 0;
    for (int i = 0; i < (int)runs && i < MARVIN_DM_PAIRS; i++)
        if (!number(&p, &w.run_v[i]) || !number(&p, &w.run_d[i]) || w.run_v[i] <= 0 || w.run_v[i] > 600 || w.run_d[i] < -60 || w.run_d[i] > 600)
            return 0;
    w.ok = (int)ok;
    w.pairs = (int)pairs;
    w.runs = (int)runs;
    *out = w;
    return 1;
}

int marvin_camstore_any(const marvin_dm_learned_t *l)
{
    for (int i = 0; i < MARVIN_DM_WAYS; i++)
        if (way_known(&l->way[i]))
            return 1;
    for (int i = 0; i < MARVIN_DM_SLOW; i++)
        if (l->other.slow_speed[i] > 0)
            return 1;
    return l->tc_lag.n || l->slow_move.n || l->back_move.n;
}

/* ---- the file ---------------------------------------------------------- */

static void section_get(const marvin_settings_t *st, const char *section, marvin_dm_learned_t *out)
{
    memset(out, 0, sizeof(*out));
    if (strcmp(marvin_settings_get_string(st, section, "version", ""), VERSION) != 0)
        return;
    char key[16];
    for (int i = 0; i < MARVIN_DM_WAYS; i++) {
        way_key(i, key, sizeof(key));
        get_way(marvin_settings_get_string(st, section, key, ""), &out->way[i]);
    }
    get_profile(marvin_settings_get_string(st, section, "rew_profile", ""), &out->profile[0]);
    get_profile(marvin_settings_get_string(st, section, "ff_profile", ""), &out->profile[1]);
    const char *p = marvin_settings_get_string(st, section, "tc_lag", "");
    get_est(&p, &out->tc_lag, 0, 10);
    p = marvin_settings_get_string(st, section, "slow_move", "");
    get_est(&p, &out->slow_move, -10, 30);
    p = marvin_settings_get_string(st, section, "back_move", "");
    get_est(&p, &out->back_move, -10, 30);
    p = marvin_settings_get_string(st, section, "slow_speed", "");
    double v;
    for (int i = 0; i < MARVIN_DM_SLOW && number(&p, &v); i++)
        out->other.slow_speed[i] = v > 0.01 && v < 1 ? v : 0;
    marvin_dm_other_t *o = &out->other;
    double lead, too_short;
    if (sscanf(marvin_settings_get_string(st, section, "lead_in", ""), "%lf %lf", &lead, &too_short) == 2 && lead >= MARVIN_DM_LEAD_MIN_S &&
        lead <= 2 * MARVIN_DM_LEAD_S && too_short >= 0 && too_short <= lead) {
        out->lead = lead;
        out->lead_short = too_short;
    }
    int best, from_play, stop, eject, slow;
    unsigned missing;
    if (sscanf(marvin_settings_get_string(st, section, "slow_play", ""), "%d %d", &best, &from_play) == 2) {
        o->slow_best = best > 0 && best <= MARVIN_DM_SLOW && o->slow_speed[best - 1] > 0 ? best : 0;
        o->slow_from_play = from_play == 1;
    }
    if (sscanf(marvin_settings_get_string(st, section, "stop_first", ""), "%d", &stop) == 1)
        o->stop_first = stop == 1 || stop == 2 ? stop : 0;
    if (sscanf(marvin_settings_get_string(st, section, "supports", ""), "eject %d slow %d missing %x", &eject, &slow, &missing) == 3) {
        o->probed = 1;
        o->eject = eject == 1;
        o->slow_play = slow == 1;
        o->speed_missing = missing;
    }
}

int marvin_camstore_load(const char *path, const marvin_camid_t *id, marvin_dm_learned_t *out)
{
    char section[MARVIN_SETTINGS_SECTION_MAX];
    memset(out, 0, sizeof(*out));
    if (!path || !marvin_camid_section(id, section, sizeof(section)))
        return MARVIN_CAMSTORE_NONE;
    marvin_settings_t st;
    marvin_settings_init(&st);
    int found = MARVIN_CAMSTORE_NONE;
    if (marvin_settings_load(&st, path) == 0) {
        if (marvin_settings_get_string(&st, section, "version", NULL)) {
            section_get(&st, section, out);
            found = MARVIN_CAMSTORE_OWN;        /* (empty after a reset: then that is what is known) */
        } else if (has_model(id)) {
            const char *latest = "";
            for (size_t i = 0; i < st.count; i++) {
                const marvin_settings_entry_t *e = &st.entries[i];
                if (strcmp(e->key, "model") != 0 || strcmp(e->value, id->model) != 0 ||
                    strcmp(marvin_settings_get_string(&st, e->section, "vendor", ""), id->vendor) != 0)
                    continue;
                const char *used = marvin_settings_get_string(&st, e->section, "used", "");
                marvin_dm_learned_t l;
                section_get(&st, e->section, &l);
                if (!marvin_camstore_any(&l) || (found && strcmp(used, latest) <= 0))
                    continue;
                latest = used;
                *out = l;
                found = MARVIN_CAMSTORE_MODEL;
            }
        }
    }
    marvin_settings_free(&st);
    return found;
}

/* A ROM's text as a value that reads back the same: no line breaks, no blanks at its ends. */
static void clean(const char *in, char *out, size_t cap)
{
    snprintf(out, cap, "%s", in);
    for (char *p = out; *p; p++)
        if ((unsigned char)*p < 0x20)
            *p = ' ';
    size_t n = strlen(out);
    while (n && isspace((unsigned char)out[n - 1]))
        out[--n] = 0;
}

int marvin_camstore_save(const char *path, const marvin_camid_t *id, const marvin_dm_learned_t *l, const char *used)
{
    char section[MARVIN_SETTINGS_SECTION_MAX];
    if (!path || !marvin_camid_section(id, section, sizeof(section)))
        return -1;
    typedef struct { char key[16], value[512]; } line_t;
    line_t *line = calloc(KEYS, sizeof(*line));
    marvin_settings_kv_t kv[KEYS];
    int n = 0;
    if (!line)
        return -1;
#define LINE(k, ...) (snprintf(line[n].key, sizeof(line[n].key), "%s", k), snprintf(line[n].value, sizeof(line[n].value), __VA_ARGS__), n++)
    LINE("version", "%s", VERSION);
    LINE("guid", "%08X%08X", (unsigned)id->guid_hi, (unsigned)id->guid_lo);
    clean(id->vendor, line[n].value, sizeof(id->vendor));
    snprintf(line[n++].key, sizeof(line[0].key), "vendor");
    clean(id->model, line[n].value, sizeof(id->model));
    snprintf(line[n++].key, sizeof(line[0].key), "model");
    LINE("used", "%s", used ? used : "");
    for (int i = 0; l && i < MARVIN_DM_WAYS; i++) {
        if (!way_known(&l->way[i]))
            continue;
        way_key(i, line[n].key, sizeof(line[n].key));
        put_way(line[n].value, sizeof(line[n].value), &l->way[i]);
        n++;
    }
    for (int i = 0; l && i < 2; i++) {
        snprintf(line[n].key, sizeof(line[n].key), "%s", i ? "ff_profile" : "rew_profile");
        put_profile(line[n++].value, sizeof(line[0].value), &l->profile[i]);
    }
    const struct { const char *key; const marvin_dm_est_t *e; } rest[] = {
        { "tc_lag", l ? &l->tc_lag : NULL }, { "slow_move", l ? &l->slow_move : NULL }, { "back_move", l ? &l->back_move : NULL },
    };
    for (int i = 0; i < 3; i++)
        if (rest[i].e && rest[i].e->n) {
            snprintf(line[n].key, sizeof(line[n].key), "%s", rest[i].key);
            put_est(line[n].value, sizeof(line[n].value), rest[i].e);
            memmove(line[n].value, line[n].value + 1, strlen(line[n].value));   /* its leading blank */
            n++;
        }
    if (l) {
        const double *v = l->other.slow_speed;
        LINE("slow_speed", "%.3f %.3f %.3f %.3f %.3f %.3f %.3f", v[0], v[1], v[2], v[3], v[4], v[5], v[6]);
        LINE("slow_play", "%d %d", l->other.slow_best, l->other.slow_from_play);
        if (l->lead > 0)
            LINE("lead_in", "%.2f %.2f", l->lead, l->lead_short);
        if (l->other.stop_first)
            LINE("stop_first", "%d", l->other.stop_first);
        if (l->other.probed)
            LINE("supports", "eject %d slow %d missing %08x", l->other.eject, l->other.slow_play, l->other.speed_missing);
    }
#undef LINE
    for (int i = 0; i < n; i++)
        kv[i] = (marvin_settings_kv_t){ line[i].key, line[i].value };
    const int rc = marvin_settings_replace_section(path, section, kv, (size_t)n, "used", MARVIN_CAMSTORE_MAX);
    free(line);
    return rc == 0 ? 0 : -1;
}

void marvin_camstore_text(const marvin_dm_learned_t *l, char *out, size_t cap)
{
    static const struct { const char *name; int first, n; } kind[] = {
        { "Rewind", MARVIN_DM_REW, 1 }, { "Fast forward", MARVIN_DM_FF, 1 },
        { "Reverse search", MARVIN_DM_BACK, MARVIN_DM_OPS }, { "Forward search", MARVIN_DM_FWD, MARVIN_DM_OPS },
    };
    marvin_dm_t m;
    size_t at = 0;
    if (!out || !cap)
        return;
    out[0] = 0;
    marvin_dm_init(&m);
    m.l = *l;
    for (size_t k = 0; k < sizeof(kind) / sizeof(kind[0]); k++)
        for (int way = kind[k].first; way < kind[k].first + kind[k].n; way++) {
            const marvin_dm_way_t *w = &l->way[way];
            if (w->ok < 0 || (!w->v.n && !w->pairs))
                continue;
            char land[40] = "";
            if (w->miss.n)
                snprintf(land, sizeof(land), ", lands within %.1f s", w->miss.spread);
            const int len = snprintf(out + at, cap - at, "%s%s %.1fx%s", at ? "\n" : "", kind[k].name, marvin_dm_speed(&m, way, NULL), land);
            if (len < 0 || (size_t)len >= cap - at) {
                out[at] = 0;
                return;
            }
            at += (size_t)len;
            break;      /* the fastest that works is the one in use */
        }
    const int best = l->other.slow_best;
    if (best > 0 && best <= MARVIN_DM_SLOW && l->other.slow_speed[best - 1] > 0) {
        const int len = snprintf(out + at, cap - at, "%sSlow play %d read best last, %.2gx", at ? "\n" : "", best, l->other.slow_speed[best - 1]);
        if (len < 0 || (size_t)len >= cap - at)
            out[at] = 0;
    }
}
