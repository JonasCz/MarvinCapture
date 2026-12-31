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

/* marvin_camstore: which cameras can be told apart, what comes back from the file, another one of the model, the limit;
 * and the deck model dropping saved values that are another deck's. */

#include "marvin_camstore.h"
#include "marvin_settings.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, what); failures++; } } while (0)
#define FILE_NAME "test_marvin_camstore.ini"

static marvin_camid_t cam(uint32_t hi, uint32_t lo, const char *vendor, const char *model)
{
    marvin_camid_t id = { hi, lo, "", "" };
    snprintf(id.vendor, sizeof(id.vendor), "%s", vendor);
    snprintf(id.model, sizeof(id.model), "%s", model);
    return id;
}

static marvin_dm_learned_t some(double v)
{
    marvin_dm_learned_t l;
    memset(&l, 0, sizeof(l));
    marvin_dm_way_t *w = &l.way[MARVIN_DM_REW];
    w->ok = 1;
    marvin_dm_learn(&w->v, v);
    marvin_dm_learn(&w->start, 3.5);
    marvin_dm_learn(&w->run_on, 15.1);
    marvin_dm_learn(&w->play, 5.3);
    w->pairs = 11;
    for (int i = 0; i < MARVIN_DM_PAIRS; i++) {
        w->pair_t[i] = 10 + i;
        w->pair_d[i] = v * (6 + i);
    }
    w->runs = 9;
    for (int i = 0; i < MARVIN_DM_PAIRS; i++) {
        w->run_v[i] = 10 + 12 * i;
        w->run_d[i] = 0.4 * w->run_v[i];
    }
    marvin_dm_learn(&l.profile[0].up[1], 0.4);
    marvin_dm_learn(&l.profile[0].ahead[7], 0.92);
    marvin_dm_learn(&l.profile[1].ahead[0], 0.06);
    l.way[MARVIN_DM_FWD].ok = -1;
    marvin_dm_learn(&l.slow_move, 0.4);
    l.other.slow_speed[0] = 0.5;
    l.other.slow_speed[6] = 0.067;
    l.other.slow_best = 1;
    l.other.slow_from_play = 1;
    l.lead = 0.62;
    l.lead_short = 0.41;
    l.other.stop_first = 2;
    l.other.probed = l.other.eject = 1;
    l.other.speed_missing = 0x80000100u;
    return l;
}

static void test_ids(void)
{
    char s[MARVIN_SETTINGS_SECTION_MAX];
    CHECK(marvin_camid_guid_ok(0x00008500, 0x12345678) && marvin_camid_guid_ok(0x0035730e, 0x00308d12), "a camera's, our playout's");
    CHECK(!marvin_camid_guid_ok(0, 0) && !marvin_camid_guid_ok(0xffffffff, 0xffffffff) && !marvin_camid_guid_ok(0x00008500, 0) &&
          !marvin_camid_guid_ok(0xffffff01, 5), "not a GUID");
    marvin_camid_t id = cam(0x00008500, 0x12345678, "Canon", "MV890");
    CHECK(marvin_camid_section(&id, s, sizeof(s)) && !strcmp(s, "0000850012345678"), "by its GUID");
    id = cam(0, 0, "Canon", "MV890");
    CHECK(marvin_camid_section(&id, s, sizeof(s)) && !strcmp(s, "model Canon MV890"), "by its model");
    id = cam(0, 0, "A]b\n", "[x]");
    CHECK(marvin_camid_section(&id, s, sizeof(s)) && !strcmp(s, "model A_b_ _x_"), "a name a header can hold");
    id = cam(0, 0, "A manufacturer with a very long name, more than a section can hold", "DV-1");
    CHECK(marvin_camid_section(&id, s, sizeof(s)) && !strcmp(s + strlen(s) - 5, " DV-1"), "a long vendor leaves the model in");
    id = cam(0, 0, "Sony", "");
    CHECK(!marvin_camid_section(&id, s, sizeof(s)) && !s[0], "a vendor alone is no camera");
    id = cam(0, 0, "Sony", "SONY");
    CHECK(!marvin_camid_section(&id, s, sizeof(s)), "nor twice");
}

static void test_file(void)
{
    marvin_dm_learned_t l = some(48.5), got;
    marvin_camid_t a = cam(0x00008500, 1, "Canon", "MV890"), b = cam(0x00008500, 2, "Canon", "MV890"), none = cam(0, 0, "Canon", "");
    char v[600];
    remove(FILE_NAME);
    CHECK(marvin_camstore_load(FILE_NAME, &a, &got) == MARVIN_CAMSTORE_NONE && !marvin_camstore_any(&got), "no file");
    CHECK(marvin_camstore_save(FILE_NAME, &a, &l, "2026-12-30 10:00:00") == 0, "saved");
    CHECK(marvin_camstore_load(FILE_NAME, &a, &got) == MARVIN_CAMSTORE_OWN, "found");
    const marvin_dm_way_t *w = &got.way[MARVIN_DM_REW];
    CHECK(w->ok == 1 && fabs(w->v.mean - 48.5) < 0.01 && w->v.n == 1 && fabs(w->run_on.mean - 15.1) < 0.01 && !w->miss.n, "the same values");
    CHECK(w->pairs == 11 && fabs(w->pair_t[7] - 17) < 0.01 && fabs(w->pair_d[2] - 48.5 * 8) < 0.01, "the same winds");
    CHECK(w->runs == 9 && fabs(w->run_v[7] - 94) < 0.1 && fabs(w->run_d[7] - 37.6) < 0.01, "how it runs on from each speed");
    CHECK(fabs(got.profile[0].up[1].mean - 0.4) < 0.001 && !got.profile[0].up[0].n && fabs(got.profile[0].ahead[7].mean - 0.92) < 0.001 &&
          fabs(got.profile[1].ahead[0].mean - 0.06) < 0.001 && got.profile[1].ahead[0].n == 1 && !got.profile[1].ahead[1].n, "the profiles");
    CHECK(got.way[MARVIN_DM_FWD].ok == -1 && fabs(got.slow_move.mean - 0.4) < 0.01 && !got.tc_lag.n, "the rest");
    CHECK(fabs(got.other.slow_speed[0] - 0.5) < 1e-3 && got.other.slow_speed[1] == 0 && fabs(got.other.slow_speed[6] - 0.067) < 1e-3, "slow play speeds");
    CHECK(got.other.slow_best == 1 && got.other.slow_from_play && got.other.stop_first == 2, "how it takes slow play and stops");
    CHECK(fabs(got.lead - 0.62) < 0.01 && fabs(got.lead_short - 0.41) < 0.01, "the lead-in");
    CHECK(got.other.probed && got.other.eject && !got.other.slow_play && got.other.speed_missing == 0x80000100u, "what it can do");
    CHECK(!got.way[MARVIN_DM_FF].v.n && !got.way[MARVIN_DM_FF].ok, "what was not measured is still not");
    CHECK(marvin_camstore_load(FILE_NAME, &b, &got) == MARVIN_CAMSTORE_MODEL && got.way[MARVIN_DM_REW].v.n, "another one of the model");
    CHECK(marvin_camstore_load(FILE_NAME, &none, &got) == MARVIN_CAMSTORE_NONE && marvin_camstore_save(FILE_NAME, &none, &l, "x") != 0, "no name, no entry");
    CHECK(marvin_camstore_save(FILE_NAME, &b, NULL, "2026-12-30 11:00:00") == 0, "reset");
    CHECK(marvin_camstore_load(FILE_NAME, &b, &got) == MARVIN_CAMSTORE_OWN && !marvin_camstore_any(&got), "stays reset");
    /* a bad GUID is written down all the same */
    marvin_camid_t m = cam(0, 0, "JVC", "BR-DV3000");
    CHECK(marvin_camstore_save(FILE_NAME, &m, &l, "2026-12-30 12:00:00") == 0 &&
          marvin_settings_read(FILE_NAME, "model JVC BR-DV3000.guid", v, sizeof(v)) == 0 && !strcmp(v, "0000000000000000"), "by model, with its GUID");
    /* a damaged line is left out, the others are read */
    const marvin_settings_kv_t bad = { "0000850000000001.rew", "1 9999 0 1 rubbish" };
    CHECK(marvin_settings_update(FILE_NAME, &bad, 1) == 0 && marvin_camstore_load(FILE_NAME, &a, &got) == MARVIN_CAMSTORE_OWN &&
          !got.way[MARVIN_DM_REW].v.n && got.way[MARVIN_DM_FWD].ok == -1, "a damaged line");
    remove(FILE_NAME);
}

static void test_limit(void)
{
    const marvin_dm_learned_t l = some(20);
    marvin_dm_learned_t got;
    char used[32];
    remove(FILE_NAME);
    for (int i = 0; i < MARVIN_CAMSTORE_MAX + 5; i++) {
        /* another GUID at every power-up; the first one is used again and again */
        const marvin_camid_t id = cam(0x00008500, 100 + (uint32_t)i, "Canon", "X"), first = cam(0x00008500, 100, "Canon", "X");
        snprintf(used, sizeof(used), "2026-12-30 %02d:%02d:00", i / 60, i % 60);
        CHECK(marvin_camstore_save(FILE_NAME, &id, &l, used) == 0 && marvin_camstore_save(FILE_NAME, &first, &l, used) == 0, "saved");
    }
    int have = 0;
    for (int i = 0; i < MARVIN_CAMSTORE_MAX + 5; i++) {
        const marvin_camid_t id = cam(0x00008500, 100 + (uint32_t)i, "Canon", "X");
        const int own = marvin_camstore_load(FILE_NAME, &id, &got) == MARVIN_CAMSTORE_OWN;
        have += own;
        if (i == 0 || i == MARVIN_CAMSTORE_MAX + 4)
            CHECK(own, "the ones used last stay");
        if (i == 1)
            CHECK(!own, "the oldest go");
    }
    CHECK(have == MARVIN_CAMSTORE_MAX, "not more than that");
    remove(FILE_NAME);
}

static void test_text(void)
{
    char t[256];
    marvin_dm_learned_t l;
    memset(&l, 0, sizeof(l));
    marvin_camstore_text(&l, t, sizeof(t));
    CHECK(!t[0], "nothing known");
    marvin_dm_way_t *w = &l.way[MARVIN_DM_BACK + 1];
    l.way[MARVIN_DM_BACK].ok = -1;
    marvin_dm_learn(&w->v, 11.9);
    w->miss = (marvin_dm_est_t){ 0, 0.7, 3 };
    marvin_dm_learn(&l.way[MARVIN_DM_REW].v, 48.5);
    marvin_camstore_text(&l, t, sizeof(t));
    CHECK(!strcmp(t, "Rewind 48.5x\nReverse search 11.9x, lands within 0.7 s"), t);
    l.other.slow_best = 1;
    l.other.slow_speed[0] = 1.0 / 3;
    marvin_camstore_text(&l, t, sizeof(t));
    CHECK(!strcmp(t, "Rewind 48.5x\nReverse search 11.9x, lands within 0.7 s\nSlow play 1 read best last, 0.33x"), t);
    marvin_camstore_text(&l, t, 20);
    CHECK(!strcmp(t, "Rewind 48.5x"), "whole lines only");
}

/* A reverse search from 1000 s, seen every 0.2 s, with PLAY after T s: winds at v and runs on for run s of tape. */
static void wind(marvin_dm_t *m, double v, double run, double T)
{
    marvin_dm_wind(m, 100, MARVIN_DM_BACK, 1000);
    for (int k = 5; k * 0.2 <= T; k++)
        marvin_dm_seen(m, 100 + k * 0.2, 100 + k * 0.2, 1000 - (k * 0.2 - 0.8) * v, MARVIN_DM_BY_PICTURE);
    marvin_dm_play(m, 100 + T);
    marvin_dm_landed(m, 101 + T, 1000 - (T - 0.8) * v - run, 1);
}

static void test_other_deck(void)
{
    marvin_dm_t m;
    marvin_dm_init(&m);
    for (int i = 0; i < 4; i++)
        wind(&m, 12, 4.6, 6);
    m.l.way[MARVIN_DM_REW] = some(48.5).way[MARVIN_DM_REW];
    const marvin_dm_learned_t saved = m.l;

    marvin_dm_init(&m);
    m.l = saved;
    m.unproven = MARVIN_DM_UNPROVEN;
    wind(&m, 12.5, 5, 6);
    CHECK(!m.discarded && m.unproven == MARVIN_DM_UNPROVEN - 1 && m.l.way[MARVIN_DM_REW].v.n, "the same deck: kept");
    wind(&m, 11.5, 4, 6);
    CHECK(!m.discarded && !m.unproven, "and proven");
    wind(&m, 12, 30, 6);
    CHECK(!m.discarded && m.l.way[MARVIN_DM_REW].v.n, "then one bad landing drops nothing");

    marvin_dm_init(&m);
    m.l = saved;
    m.unproven = MARVIN_DM_UNPROVEN;
    m.l.way[MARVIN_DM_FWD].ok = -1;
    wind(&m, 4, 1, 6);
    CHECK(m.discarded && !m.unproven && m.l.way[MARVIN_DM_BACK].runs <= 1, "a slower deck: its searches are measured afresh");
    CHECK(m.l.way[MARVIN_DM_REW].v.n, "REW, which this said nothing about, is not");
    CHECK(fabs(m.l.way[MARVIN_DM_BACK].v.mean - 4) < 0.5 && fabs(m.l.way[MARVIN_DM_BACK].run_on.mean - 1) < 1, "and begun with this wind");
    CHECK(m.l.way[MARVIN_DM_FWD].ok == -1, "what this deck refused stays refused");

    marvin_dm_init(&m);
    m.l = saved;
    m.unproven = MARVIN_DM_UNPROVEN;
    wind(&m, 12, 40, 6);
    CHECK(m.discarded, "lands somewhere else: dropped");
}

int main(void)
{
    test_ids();
    test_file();
    test_limit();
    test_text();
    test_other_deck();
    if (!failures)
        printf("ok: camstore\n");
    return failures ? 1 : 0;
}
