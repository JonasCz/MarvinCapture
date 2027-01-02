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

/* marvin_retry against a simulated tape and deck: a tape of numbered DV frames / HDV pictures
 * with damage that goes away on a re-read (dirt) or stays (a crease), frames lost in transit,
 * a deck that winds at some speed and may or may not tell its timecode while winding. The
 * output must hold every frame of the tape exactly once, in order, as clean as the reads allow. */

#include "retry_sim.h"
#include "retry_play.h"

#include <time.h>

static tape_t *mode_tape(int n);

static void test_clean(void)
{
    tape_t *t = tape_new(400, 0);
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "clean") == 0, "clean tape: no damage");
    CHECK(st.rewinds == 0, "clean tape: no rewind");
    tape_free(t);
}

/* Damage in the first ignore_s seconds is kept as read, damage after it is retried. */
static void test_ignore_start(void)
{
    tape_t *t = tape_new(600, 0);
    for (int k = 60; k < 65; k++) t->trans[k] = 1;     /* 2.4 s: inside the ignored start */
    for (int k = 300; k < 305; k++) t->trans[k] = 1;   /* 12 s: after it */
    marvin_retry_cfg_t c; cfg_def(&c);
    c.ignore_s = 5;
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    int bad = check_complete(t, &g_out, "ignore start");
    int early = 0;
    for (int i = 60; i < 65 && i < g_out.n; i++) early += g_out.bad[i];
    CHECK(bad == 5 && early == 5, "ignore start: the damage at the start is left as read");
    CHECK(st.sections == 1 && st.sections_fixed == 1 && st.rewinds == 1,
          "ignore start: only the later damage is retried");
    tape_free(t);

    /* the same tape without the setting: both spots retried */
    t = tape_new(600, 0);
    for (int k = 60; k < 65; k++) t->trans[k] = 1;
    for (int k = 300; k < 305; k++) t->trans[k] = 1;
    cfg_def(&c);
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "ignore start off") == 0 && st.sections == 2,
          "ignore start off: both spots retried");
    tape_free(t);
}

/* The end of a recording: partial frames after the last one, damaged, a few more on every read
 * of the end (the deck gets a little further into them). Each re-read past a section there
 * brought new damaged frames after it, which opened a new section with attempts of its own: the
 * end was retried over and over. */
static int check_with_junk(const tape_t *t, const out_t *o, const char *what)
{
    int ok = o->n >= t->n;
    for (int i = 0; ok && i < o->n; i++)
        if (i < t->n ? o->idx[i] != i : o->idx[i] <= o->idx[i - 1]) ok = 0;
    if (!ok) {
        printf("FAIL %s: output not the tape in order (%d units, tape %d)\n", what, o->n, t->n);
        g_failures++;
    }
    int bad = 0;
    for (int i = 0; i < o->n && i < t->n; i++)
        bad += o->bad[i];
    return bad;
}

static void test_end_junk(void)
{
    /* on (the API default): the end is kept as read, no section at all */
    tape_t *t = tape_new(600, 0);
    t->grow = 3;
    for (int k = 590; k < 600; k++) t->perm[k] = 1;    /* the last frames of the recording */
    for (int k = 300; k < 305; k++) t->trans[k] = 1;   /* real dirt in the middle */
    marvin_retry_cfg_t c; cfg_def(&c);
    c.ignore_s = 5;
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_with_junk(t, &g_out, "end junk") == 10, "end junk: the end kept as read");
    CHECK(st.sections == 1 && st.sections_fixed == 1 && st.rewinds == 1,
          "end junk: only the dirt in the middle is retried");
    tape_free(t);

    /* off: the end is retried with its attempts, once */
    t = tape_new(600, 0);
    t->grow = 3;
    for (int k = 590; k < 600; k++) t->perm[k] = 1;
    cfg_def(&c);
    run(t, &c, &g_out, &st);
    check_with_junk(t, &g_out, "end junk, ignore off");
    CHECK(st.sections == 1, "end junk, ignore off: one section at the end, not a new one per read");
    CHECK(st.rewinds <= (uint64_t)c.attempts + 3, "end junk, ignore off: rewinds bounded by the attempts");
    tape_free(t);
}

/* A scene change (the timecode jumps, or only the DV recording clock): damage around it is kept
 * as read; damage away from it is retried; a single garbled timecode is no scene change. */
static void test_scene_change(void)
{
    marvin_retry_cfg_t c; cfg_def(&c);
    c.ignore_s = 3;
    marvin_retry_stats_t st;
    for (int pass = 0; pass < 2; pass++) {
        tape_t *t = tape_new(900, 0);
        if (pass == 0) {
            t->key_jump_at = 400;
            t->key_jump = 5000;
        } else {
            t->clock_jump_at = 400;
        }
        for (int k = 396; k < 403; k++) t->trans[k] = 1;   /* around the change */
        for (int k = 700; k < 704; k++) t->trans[k] = 1;   /* 12 s after it */
        run(t, &c, &g_out, &st);
        int bad = check_complete(t, &g_out, pass ? "scene change (clock)" : "scene change (timecode)");
        int near = 0;
        for (int i = 396; i < 403 && i < g_out.n; i++) near += g_out.bad[i];
        CHECK(bad == 7 && near == 7, "scene change: the damage around it is kept as read");
        CHECK(st.sections == 1 && st.sections_fixed == 1, "scene change: the damage after it is retried");
        tape_free(t);
    }

    /* a garbled timecode on one frame right before damage: not a scene change, the damage is
     * retried */
    tape_t *t = tape_new(900, 0);
    t->garble_at = 400;
    for (int k = 401; k < 405; k++) t->trans[k] = 1;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "garbled timecode") == 0 && st.sections == 1 &&
          st.sections_fixed == 1, "garbled timecode: no scene change, the damage mended");
    tape_free(t);
}

/* A deck with reverse search: the operands it refuses are tried once, the one it takes winds
 * back every time, its speed is learned, and REW is never sent. */
static void test_search(void)
{
    tape_t *t = tape_new(1500, 0);
    for (int k = 300; k < 305; k++) t->trans[k] = 1;
    for (int k = 700; k < 705; k++) t->trans[k] = 1;
    for (int k = 1100; k < 1104; k++) t->trans[k] = 2;
    t->search_rate = 8;
    t->search_from = 2;
    t->search_pics = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    c.join_s = 1;       /* a section for each spot */
    marvin_retry_stats_t st;
    g_learned_in = NULL;
    run(t, &c, &g_out, &st);
    printf("search: %llu sections, %llu winds (%llu searches), op %02x at %.1fx\n",
           (unsigned long long)st.sections, (unsigned long long)st.rewinds,
           (unsigned long long)st.searches, st.search_op, st.search_rate);
    CHECK(check_complete(t, &g_out, "search") == 0, "search: every spot mended");
    CHECK(st.sections == 3 && st.searches == st.rewinds && st.rewinds >= 4,
          "search: every wind back is a search");
    CHECK(st.search_op == marvin_retry_search_op(2), "search: the operand the deck takes");
    CHECK(st.search_rate > 6 && st.search_rate < 10, "search: its speed learned");
    CHECK(g_learned.search_ok[0] < 0 && g_learned.search_ok[1] < 0 && g_learned.search_ok[2] > 0 &&
          g_learned.search_ok[3] == 0, "search: refused ones marked, the next ones not tried");
    tape_free(t);

    /* the next capture starts with what was learned: no refused operand is sent again */
    marvin_retry_learned_t keep = g_learned;
    t = tape_new(800, 0);
    for (int k = 400; k < 405; k++) t->trans[k] = 1;
    t->search_rate = 8;
    t->search_from = 2;
    t->search_pics = 1;
    g_learned_in = &keep;
    run(t, &c, &g_out, &st);
    g_learned_in = NULL;
    CHECK(check_complete(t, &g_out, "search learned") == 0 && st.searches == 1 && st.rewinds == 1,
          "search learned: one search, straight away");
    tape_free(t);
}

/* PLAY during a search not answered (the deck searches on): STOP, then PLAY once the STOP was
 * answered and STOP_SETTLE_S (0.25 s) later, not straight after it */
/* The deck stops by itself just before the end of what is held while a section is read again: that is not the tape's end, it is
 * told to play again. */
static void test_stops_in_reread(void)
{
    for (int no_state = 0; no_state < 2; no_state++) {
        tape_t *t = tape_new(1500, 0);
        for (int k = 600; k < 604; k++) t->trans[k] = 1;
        t->quit_at = 615;
        t->no_state = no_state;
        marvin_retry_cfg_t c; cfg_def(&c);
        marvin_retry_stats_t st;
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "stops in re-read") == 0, "stops by itself in a re-read: brought back, nothing lost");
        CHECK(t->quit_at == 0, "stops in a re-read: it did stop");
        tape_free(t);
    }
}

/* A forward wind refused in a slow re-read of two places far apart: the good tape between is still read at normal speed, and the
 * wind that never was teaches the deck model nothing. */
static void test_forward_refused_slow(void)
{
    tape_t *t = mode_tape(25 * 200);
    t->mode_known = 1;
    t->mode_rate[0] = t->slow_rate = 0.1;
    for (int k = 500; k < 505; k++) t->trans[k] = 1;
    for (int k = 25 * 150; k < 25 * 150 + 5; k++) t->trans[k] = 1;
    t->search_rate = 8;
    t->search_pics = 1;
    t->no_fwd = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    c.slow = 1;
    c.join_s = 170;
    c.window_s = 600;
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "forward refused, slow") == 0 && st.sections == 1, "forward refused, slow: mended");
    CHECK(logged("forward ") && !logged("0.0 s wound in 0.0 s"), "forward refused: nothing learned about landings");
    CHECK(g_total_s < 500 && !logged("on one spot"), "forward refused, slow: the good tape between at normal speed");
    tape_free(t);
}

/* A blind REW that runs much further than guessed lands far before the section: the way there is wound, not played. */
static void test_far_too_early(void)
{
    double took[2];
    for (int ff = 1; ff >= 0; ff--) {
        tape_t *t = tape_new(25 * 500, 0);
        for (int k = 25 * 420; k < 25 * 420 + 4; k++) t->trans[k] = 1;
        t->rate = 400;          /* (the start of the tape before PLAY is due) */
        t->ff_rate = 30;
        t->tc_wind = 0;
        t->no_ff = !ff;
        marvin_retry_cfg_t c; cfg_def(&c);
        c.wind = MARVIN_RETRY_WIND_REW;  /* no searches: FF, or the way there is played */
        marvin_retry_stats_t st;
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "far too early") == 0, "far too early: mended");
        CHECK(logged("landed far too early") == 1, "far too early: seen");
        CHECK(!ff || st.forwards == 1, "far too early: wound forward, once");
        took[ff] = g_total_s;
        tape_free(t);
    }
    printf("far too early: %.0f s with FF, %.0f s playing\n", took[1], took[0]);
    CHECK(took[1] < took[0] - 30, "far too early: winding is quicker than playing");
}

/* A crease in slow play: no spot is read slowly for over a minute, nor more often than the attempts set and four more. */
static void test_spot_limits(void)
{
    for (int slow = 0; slow < 2; slow++) {
        tape_t *t = mode_tape(1500);
        t->mode_known = 1;
        t->mode_rate[0] = t->slow_rate = 0.1;
        for (int i = 1; i < MARVIN_RETRY_SLOW_MODES; i++) t->mode_rate[i] = -1;
        for (int k = 500; k < 600; k++) t->perm[k] = 1;
        marvin_retry_cfg_t c; cfg_def(&c);
        c.slow = slow;
        c.attempts = 10;
        marvin_retry_stats_t st;
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "spot limits") == 100, "spot limits: the crease stays");
        CHECK(!slow || logged("on one spot: this section goes on at normal speed"), "spot limits: a minute of slow play at most");
        int most = 0;
        for (int k = 500; k < 600; k++) most = t->reads[k] > most ? t->reads[k] : most;
        printf("spot limits%s: a frame read %d times, %.0f s\n", slow ? ", slow" : "", most, g_total_s);
        CHECK(most <= 1 + c.attempts + 4, "spot limits: read so often at most");
        tape_free(t);
    }
    /* speeds that all differ: they would take more reads than allowed */
    tape_t *t = mode_tape(1500);
    t->mode_known = 1;
    for (int i = 0; i < MARVIN_RETRY_SLOW_MODES; i++)
        t->mode_rate[i] = 0.4 / (1 << i / 2) / (i % 2 ? 1.4 : 1);
    t->slow_rate = t->mode_rate[0];
    for (int k = 500; k < 505; k++) t->perm[k] = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    c.slow = 1;
    c.attempts = 1;
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "spot limits, modes") == 5 && t->reads[502] <= 1 + c.attempts + 4 && st.rewinds <= 5,
          "spot limits: no more reads than the attempts and four, whatever speeds are left");
    tape_free(t);
}

/* Speeds that are the same are found out once: later sections wind for one of each only. */
static void test_equal_modes_once(void)
{
    marvin_retry_cfg_t c; cfg_def(&c);
    c.slow = 1;
    c.join_s = 2.5;     /* a section for each spot */
    marvin_retry_stats_t st;
    tape_t *t = mode_tape(4000);
    for (int k = 0; k < 5; k++)
        t->perm[500 + k] = t->perm[1500 + k] = t->perm[2500 + k] = t->perm[3500 + k] = 1;
    run(t, &c, &g_out, &st);
    const char *second = strstr(g_log, "retry: section 2: ");
    CHECK(second && logged("as fast as one before") && !strstr(second, "as fast as one before"), "equal modes: measured in the first section only");
    CHECK(st.sections == 4 && st.rewinds == 4 * 3, "equal modes: one wind for each speed, and one more");
    tape_free(t);
}

/* Every section given up is counted by one function; so many in a row and no more are tried. */
static void test_pause_count(void)
{
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_t *r = marvin_retry_new(&c, play_release, NULL);
    for (int i = 1; i <= MARVIN_RETRY_PAUSE_AFTER; i++) {
        rt_count_given_up(r);
        CHECK(r->st.paused == (i == MARVIN_RETRY_PAUSE_AFTER), "pause: after so many in a row, not before");
    }
    marvin_retry_free(r);
}

/* A window that was set is honoured, past what automatic holds. */
static void test_long_window(void)
{
    tape_t *t = tape_new(25 * 1700, 1);
    t->max_s = 5000;
    for (int k = 250; k < 25 * 1650; k += 25 * 60) t->trans[k] = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    c.window_s = 1500;
    c.join_s = 600;
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "long window") == 0, "long window: mended");
    const char *s = strstr(g_log, "retry: section 1: ");
    double from = 0, to = 0;
    CHECK(s && sscanf(s, "retry: section 1: %lf-%lf", &from, &to) == 2 && to - from > 1490 && logged("the window is full"),
          "long window: 1500 s held, as set");
    tape_free(t);
}

/* The flight recorder's dumps of a run in which the deck surprised the engine, played back into a fresh one: it sends the same commands.
 * Once from the capture's start (DV, HDV), once where the record begins in mid-capture. */
static void test_playback(void)
{
    for (int kind = 0; kind < 3; kind++) {
        const int mid = kind == 2, hdv = kind == 1;
        const int at = mid ? 25 * 200 : 300, again = mid ? 25 * 225 : 900;
        tape_t *t = tape_new(again + 600, hdv);
        for (int k = at; k < at + 4; k++) t->trans[k] = 1;
        for (int k = again; k < again + 4; k++) t->trans[k] = 1;
        t->search_rate = 8;
        t->search_pics = !hdv;
        t->search_plays = 1;        /* the fastest search is taken and plays on: a surprise */
        t->quit_at = again + 2;     /* and it stops by itself while the second section is read again (past its damage the deck may wind on) */
        marvin_retry_cfg_t c; cfg_def(&c);
        marvin_retry_stats_t st;
        run(t, &c, &g_out, &st);
        CHECK(st.surprises >= 2 && logged("retry: fr "), "playback: surprises, and dumps of them");
        char *dump = malloc(g_log_n + 1);
        memcpy(dump, g_log, g_log_n + 1);
        play_result_t res;
        const int rc = retry_play(dump, &res);
        printf("playback%s%s: %d command(s) recorded, %d sent: %s\n", hdv ? ", HDV" : "", mid ? ", mid-capture" : "", res.recorded,
               res.sent, rc ? res.why : "the same");
        CHECK(!rc && res.recorded >= (mid ? 2 : 4), "playback: the same commands");
        CHECK(res.mid == mid, "playback: whether the record begins at the capture's start");
        free(dump);
        tape_free(t);
    }
}

static void test_search_play_unanswered(void)
{
    tape_t *t = tape_new(1200, 0);
    for (int k = 600; k < 604; k++) t->trans[k] = 1;
    t->search_rate = 8;
    t->search_from = 2;
    t->search_pics = 1;
    t->ignore_search_play = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    g_learned_in = NULL;
    run(t, &c, &g_out, &st);
    printf("search, PLAY unanswered: %d stop(s), PLAY %.2f s after the STOP\n", g_stops,
           g_stop_play_gap);
    CHECK(check_complete(t, &g_out, "search play unanswered") == 0, "PLAY unanswered: spot mended");
    CHECK(g_stops == 1, "PLAY unanswered: one STOP");
    CHECK(g_stop_play_gap >= 0.25 && g_stop_play_gap < 1.0, "PLAY unanswered: PLAY waits 0.25 s after the STOP");
    tape_free(t);
}

/* ---- the return to the end of what is held ---- */

/* A spot, then clean tape up to a wait of `wait` s, and a deck that searches both ways. */
static tape_t *return_tape(int hdv, double wait, marvin_retry_cfg_t *c)
{
    tape_t *t = tape_new((int)(FPS * (60 + 2 * wait)), hdv);
    for (int k = 500; k < 504; k++) t->trans[k] = 1;
    t->search_rate = 8;
    t->fwd_rate = 8;
    t->search_pics = !hdv;
    cfg_def(c);
    c->join_s = wait;
    g_learned_in = NULL;
    return t;
}

/* Once the damage is mended, the tape held after it is not played again where a search over it is cheaper. */
static void test_return(void)
{
    for (int hdv = 0; hdv < 2; hdv++) {
        marvin_retry_cfg_t c;
        marvin_retry_stats_t st;
        double took[2];
        for (int fwd = 0; fwd < 2; fwd++) {
            tape_t *t = return_tape(hdv, 60, &c);
            t->no_fwd = t->no_ff = !fwd;
            run(t, &c, &g_out, &st);
            CHECK(check_complete(t, &g_out, "return") == 0, "return: mended");
            CHECK(st.sections == 1 && st.sections_fixed == 1 && st.rewinds == 1, "return: one wind back");
            CHECK(fwd ? st.forwards >= 1 && logged(" to the end of what is held at ") : st.forwards == 0,
                  "return: by search, or played by a deck that has none");
            CHECK((g_phases >> MARVIN_RETRY_REWINDING & 1) && (!fwd || (g_phases >> MARVIN_RETRY_FORWARDING & 1)),
                  "return: says that it winds forward, and back");
            const char *l = strstr(g_log, "retry: at the end of what is held, ");
            double end = 0, from = 0, s = 0;
            CHECK(l && sscanf(l, "retry: at the end of what is held, %lf s of tape, from %lf s in %lf s", &end, &from, &s) == 3 && from > 19 &&
                      from < 25 && end > from + 50 && (fwd ? s < 40 : s > 50), "return: logged, with its time");
            CHECK(l && (fwd ? strstr(l, " wind(s), by search 3") : strstr(l, " s: played\n")), "return: logged, with its way");
            CHECK(!logged("retry: bad place at"), "return: a wait that was set is not explained");
            took[fwd] = g_total_s - t->n / FPS;
            tape_free(t);
        }
        printf("return%s: %.0f s, played %.0f s\n", hdv ? ", HDV" : "", took[1], took[0]);
        CHECK(took[1] < took[0] - 20, "return: quicker than playing");

        /* a few seconds: no wind forward is worth it */
        tape_t *t = return_tape(hdv, 5, &c);
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "return, short") == 0 && st.rewinds == 1 && st.forwards == 0, "return, short: played");
        tape_free(t);
    }
}

/* Damage that is left, and attempts too: back from where the read is, not from the end of what is held. */
static void test_return_with_damage_left(void)
{
    marvin_retry_cfg_t c;
    marvin_retry_stats_t st;
    tape_t *t = return_tape(0, 60, &c);
    for (int k = 500; k < 504; k++) t->trans[k] = 2;
    c.attempts = 2;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "return, damage left") == 0 && st.rewinds == 2, "return, damage left: mended by the second read");
    const char *s = strstr(g_log, "attempt 2/2: wind back ");
    double back = 0, at = 0;
    CHECK(s && sscanf(s, "attempt 2/2: wind back %lf s (deck at %lf", &back, &at) == 2 && at < 25 && back < 15,
          "return, damage left: the second wind begins just after the damage");
    CHECK(st.forwards >= 1, "return, damage left: over the tape held only once");
    tape_free(t);
}

/* A slow re-read goes on at normal speed after the wind (the simulated deck checks that it is not told to leave slow play then). Frames the deck
 * damaged itself as it left PLAY are at the end of what is held: they are read, not wound over. */
static void test_return_slow(void)
{
    marvin_retry_cfg_t c;
    marvin_retry_stats_t st;
    for (int tail = 0; tail < 2; tail++) {
        tape_t *t = return_tape(0, 60, &c);
        for (int k = 500; k < 504; k++) {
            t->trans[k] = 0;
            t->slow_only[k] = 1;
        }
        t->slow_rate = 1.0 / 3;
        c.slow = 1;
        if (tail) {
            t->search_plays = 1;    /* (the first search, either way, only makes it stumble and play on: those frames are of the tape) */
            t->conceal = 4;
        }
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "return, slow") == 0 && st.sections == 1 && st.sections_fixed == 1, "return, slow: mended, the end too");
        CHECK(st.forwards >= 1, "return, slow: by a wind");
        CHECK(!logged("PLAY on at the tape's speed"), "return, slow: no change of speed on the way");
        tape_free(t);
    }
}

/* A deck that runs on far after PLAY, forward too, and one that searches much faster than decks do: a landing after the end of what is held loses
 * nothing. */
static void test_return_too_far(void)
{
    marvin_retry_cfg_t c;
    marvin_retry_stats_t st;
    int past = 0;
    for (int i = 0; i < 6; i++) {
        tape_t *t = return_tape(i & 1, 60, &c);
        t->run_on = t->run_on_young = i < 2 ? 9 : i < 4 ? 40 : 0;
        t->fwd_rate = i < 4 ? 8 : 60;
        t->no_tc = i >= 4;
        t->search_pics = 0;
        t->max_s = 3000;
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "return, too far") == 0, "return, too far: every frame once");
        CHECK(st.sections_fixed == 1 && !st.missing && st.forwards >= 1, "return, too far: mended, nothing missing");
        past += logged("past the end of what is held") || logged("no picture");
        tape_free(t);
    }
    CHECK(past >= 1, "return, too far: it was, at least once");
}

/* The deck pauses by itself while its slow mode is looked for past the section, and then is only told to go on at normal speed: it is not left there. */
static void test_stands_still(void)
{
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    c.slow = 1;
    c.preroll_s = 15;
    for (int i = 0; i < 4; i++) {
        tape_t *t = tape_new(2500, 0);
        for (int k = 800; k < 804; k++) t->slow_only[k] = 1;
        t->search_rate = 8;
        t->slow_rate = 0.5;
        t->trial_s = 50;                    /* (the half that reads badly is over before the damage: the section is mended) */
        t->slow_pause_s = 38 + 3.3 * i;     /* (the read is past what was held then, and the search still on) */
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "stands still") == 0, "stands still: the tape after it is not lost");
        CHECK(logged("the deck stands still"), "stands still: noticed");
        tape_free(t);
    }
}

/* A deck that says that it is stopped while it plays: it is not wound back after its sections. */
static void test_says_stopped(void)
{
    marvin_retry_stats_t st;
    for (int i = 0; i < 4; i++) {
        marvin_retry_cfg_t c; cfg_def(&c);
        tape_t *t = tape_new(3000, i & 1);
        for (int k = 600; k < 604; k++) t->trans[k] = t->trans[k + 1200] = 1;
        t->search_rate = i & 2 ? 8 : 0;
        t->says_stopped = 1;
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "says stopped") == 0 && st.sections_fixed == st.sections, "says stopped: every frame once, mended");
        CHECK(!logged("the deck stands still"), "says stopped: it plays");
        tape_free(t);
    }
}

/* A re-read that runs past the end of what is held into a recording that begins in the middle of a GOP: its first pictures are tape too. */
static void test_hdv_recording_mid_gop(void)
{
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    c.ignore_s = 0;
    for (int i = 0; i < 24; i++) {  /* (the wind has to begin near the end of the recording, so that what is held ends there) */
        const int gap = i & 1;
        tape_t *t = tape_new(1500, 1);
        for (int k = 850; k < 854; k++) t->trans[k] = 1;
        t->nrec = 2;
        t->rec_at[1] = 878 + 7 * (i / 2);
        t->rec_dts[0] = DTS_BASE;
        t->rec_dts[1] = DTS_BASE / 3;
        t->strict = 1;              /* (the DTS of the recordings) */
        if (gap)
            memset(t->blank + t->rec_at[1] - 15, 1, 15);
        t->search_rate = 8;
        t->no_tc = 1;               /* (its 00:00:00:00 at the new recording would be a place at the capture's start) */
        run(t, &c, &g_out, &st);
        int missing = 0, at = 0;
        for (int k = 0; k < t->n; k++) {
            if (t->blank[k])
                continue;
            missing += !(at < g_out.n && g_out.idx[at] == k);
            at += at < g_out.n && g_out.idx[at] == k;
        }
        if (missing || at != g_out.n)
            printf("HDV, recording from picture %d%s: %d missing, %d of %d in order\n", t->rec_at[1], gap ? " after a gap" : "", missing, at, g_out.n);
        CHECK(!missing && at == g_out.n && st.rewinds >= 1, "HDV, a recording that begins inside a GOP: every picture once, in order");
        tape_free(t);
    }
}

/* Damage that hides the DTS of some pictures in a row, in the GOP that the wind cuts short: the re-read has to take that GOP for one stretch of tape. */
static void test_hdv_no_dts_in_cut_gop(void)
{
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    for (int at = 516; at < 588; at += 3) {
        tape_t *t = tape_new(1200, 1);
        for (int k = 500; k < 503; k++) t->trans[k] = 1;
        for (int k = at; k < at + 4; k++) t->perm[k] = t->notc[k] = 1;
        t->search_rate = 8;
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "hdv, no DTS in the cut GOP") == 4, "HDV, damage without a DTS where the wind began: kept, nothing lost");
        tape_free(t);
    }
}

/* A deck that takes 3 s to go from play to searching back (the Canon ZR85): PLAY waits until it is
 * seen moving, so it does not land after the section and the preroll stays small. */
static void test_search_slow_start(void)
{
    tape_t *t = tape_new(2000, 0);
    for (int s = 0; s < 3; s++)
        for (int k = 400 + 500 * s; k < 403 + 500 * s; k++) t->trans[k] = 2;   /* two attempts each */
    t->search_rate = 7;
    t->search_pics = 1;
    t->search_delay_s = 3.0;
    marvin_retry_cfg_t c; cfg_def(&c);
    c.join_s = 1;       /* a section for each spot */
    marvin_retry_stats_t st;
    g_learned_in = NULL;
    run(t, &c, &g_out, &st);
    printf("search slow start: %llu winds, preroll %.2f s, scatter %.2f s\n",
           (unsigned long long)st.rewinds, st.preroll_s, g_learned.search_spread_s[0]);
    CHECK(check_complete(t, &g_out, "search slow start") == 0, "search slow start: every spot mended");
    CHECK(st.rewinds == 6, "search slow start: no wind lands after the section");
    CHECK(g_learned.search_ok[0] > 0, "search slow start: the search is kept");
    CHECK(st.preroll_s < 4.0, "search slow start: the preroll stays small");
    tape_free(t);
}

/* The preroll is learned: generous at first, then about twice the landing scatter plus a second. */
static void test_preroll_learned(void)
{
    tape_t *t = tape_new(3200, 0);
    for (int s = 0; s < 6; s++)
        for (int k = 400 + 450 * s; k < 403 + 450 * s; k++) t->trans[k] = 1;
    t->search_rate = 8;
    t->search_from = 0;
    t->search_pics = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    c.join_s = 1;   /* a wind for each spot (the plan by cost would pass forward from one to the next) */
    marvin_retry_stats_t st;
    g_learned_in = NULL;
    run(t, &c, &g_out, &st);
    printf("preroll learned: %llu winds, preroll %.2f s, scatter %.2f s\n",
           (unsigned long long)st.rewinds, st.preroll_s, g_learned.search_spread_s[0]);
    CHECK(check_complete(t, &g_out, "preroll learned") == 0, "preroll learned: every spot mended");
    CHECK(st.rewinds == 6, "preroll learned: one wind per spot");
    CHECK(g_learned.search_spread_s[0] > 0, "preroll learned: landing scatter measured");
    CHECK(st.preroll_s >= 1.0 && st.preroll_s < 3.0, "preroll learned: below the first guess");
    tape_free(t);

    /* REW: the first guess is wider */
    t = tape_new(800, 0);
    for (int k = 400; k < 403; k++) t->trans[k] = 1;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "preroll rew") == 0 && st.preroll_s == 6.0,
          "preroll learned: REW starts at 6 s");
    tape_free(t);

    /* a preroll set by hand is used as it is */
    t = tape_new(800, 0);
    for (int k = 400; k < 403; k++) t->trans[k] = 1;
    c.preroll_s = 4;
    run(t, &c, &g_out, &st);
    CHECK(st.preroll_s == 4.0, "preroll set: used as it is");
    tape_free(t);
}

/* A deck that searches on for a while after PLAY (5 s of tape): learned for the search (speed and
 * stop lead together), so after the first wind it lands where it should, a preroll before the
 * section, not 5 s further back. */
static void test_search_coast(void)
{
    tape_t *t = tape_new(2500, 0);
    for (int s = 0; s < 6; s++)
        for (int k = 0; k < 3; k++) t->trans[300 + s * 350 + k] = 1;
    t->search_rate = 10;
    t->search_pics = 1;
    t->coast_s = 0.5;    /* 5 s of tape */
    marvin_retry_cfg_t c; cfg_def(&c);
    c.join_s = 1;   /* a wind for each spot */
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    int reads = 0;
    for (int k = 0; k < t->n; k++) reads += t->reads[k];
    double extra = (reads - t->n) / FPS;
    printf("search coast: %llu winds, runs on %.2f s, %.1f s of tape read again\n",
           (unsigned long long)st.rewinds, g_learned.search_coast_s[0], extra);
    CHECK(check_complete(t, &g_out, "search coast") == 0 && st.rewinds == 6, "search coast: one wind per spot");
    /* landing right costs about 7 s per section (preroll, anchor, the spot, running past it);
     * 2 s more for a search is not left before it moved for 0.4 s;
     * 5 s more each when the coast were not learned; runs on further than the section is back, so no wind can be shorter than
     * the run-on and 0.4 s of search */
    CHECK(extra < 66, "search coast: lands a preroll before the section");
    tape_free(t);
}

/* Search without pictures (as HDV, or a deck that sends none): the TIME CODE answers place it. */
static void test_search_no_pictures(void)
{
    tape_t *t = tape_new(1000, 0);
    for (int k = 500; k < 505; k++) t->trans[k] = 1;
    t->search_rate = 12;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "search no pictures") == 0 && st.searches >= 1 &&
          st.searches == st.rewinds, "search without pictures: mended by search");
    tape_free(t);

    t = tape_new(1200, 1);
    for (int k = 400; k < 410; k++) t->trans[k] = 1;
    t->search_rate = 12;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "hdv search") == 0 && st.searches >= 1 && g_out.cc_breaks == 0,
          "HDV search: GOPs replaced, continuity counters re-phased");
    tape_free(t);
}

/* A frame lost in transit after the wind command to a deck that plays on: what came is the tape, and that frame is found or said to be missing. */
static void test_lost_aside(void)
{
    for (int lost = 0; lost < 2; lost++) {
        tape_t *t = tape_new(1500, 0);
        for (int k = 300; k < 304; k++) t->trans[k] = 1;
        t->search_rate = 8;
        t->search_ignored = 1;
        t->ignore_rew = 1;
        if (lost) t->lost1[400] = 1;
        marvin_retry_cfg_t c; cfg_def(&c);
        marvin_retry_stats_t st;
        run(t, &c, &g_out, &st);
        int gone = 0;
        for (int i = 1; i < g_out.n; i++)
            gone += g_out.idx[i] - g_out.idx[i - 1] - 1;
        gone += t->n - 1 - g_out.idx[g_out.n - 1];
        printf("no wind works, %d lost: %d frame(s) missing, the engine says %llu\n", lost, gone, (unsigned long long)st.missing);
        CHECK(gone == lost, "no wind works: all that came is in the file");
        CHECK((int)st.missing >= gone && (int)st.missing <= gone + 1, "no wind works: what is missing is said");  /* (+ 1: the tape ended unseen) */
        tape_free(t);
    }
}

/* The number of recorded frames (not blank ones) that are not in the file; *dbl: how many are there again, or out of order. */
static int tape_missing(const tape_t *t, const out_t *o, int *dbl)
{
    int gone = 0, next = 0;
    *dbl = 0;
    for (int i = 0; i <= o->n; i++) {
        const int at = i < o->n ? o->idx[i] : t->n;
        if (at < next) {
            (*dbl)++;
            continue;
        }
        for (int k = next; k < at; k++) gone += !t->blank[k];
        next = at + 1;
    }
    return gone;
}

/* A search that is accepted but does nothing, just before the recording ends: the deck plays on over blank tape into the next recording, whose
 * timecode starts at 0 like that of the tape held. All of it is new tape. */
static void test_ignored_into_next_recording(void)
{
    for (int k0 = 944; k0 < 1000; k0 += 12) {
        tape_t *t = tape_new(2500, 0);
        for (int k = k0; k < k0 + 3; k++) t->trans[k] = 1;
        for (int k = 1000; k < 1060; k++) t->blank[k] = 1;
        t->nrec = 2;
        t->rec_at[1] = 1060;
        t->search_rate = 8;
        t->search_ignored = 1;
        t->no_state = k0 / 12 & 1;
        marvin_retry_cfg_t c; cfg_def(&c);
        marvin_retry_stats_t st;
        run(t, &c, &g_out, &st);
        int dbl;
        const int gone = tape_missing(t, &g_out, &dbl);
        if (gone || dbl)
            printf("  search ignored, damage at %d: %d frame(s) missing, %d doubled\n", k0, gone, dbl);
        CHECK(!gone && !dbl, "search ignored, the next recording begins: all the tape is in the file, once");
        tape_free(t);
    }
}

/* A source that re-encodes: no picture says what is another recording. A wind that ends before the capture's start, in recordings with the timecodes of the
 * one with the damage: only the recording date and time tell them apart. */
static void test_reencoded_same_timecodes(void)
{
    for (int v = 0; v < 12; v++) {
        tape_t *t = tape_new(5000, 0);
        t->strict = 1;
        t->reenc = 1;
        t->nrec = 4;
        for (int i = 1; i < 4; i++) t->rec_at[i] = 1000 * i;
        t->start = 1400;        /* (the first recording is not read, nor the start of the second) */
        const int k0 = 2850 + 5 * v;
        if (v & 1) t->lost1[k0] = 1;
        else for (int k = k0; k < k0 + 3; k++) t->trans[k] = 1;
        t->rate = 16;
        t->run_on = t->run_on_young = 76 + v / 2;       /* it winds on that far after PLAY: up to 26 s before the start (after 36 s the place is given up) */
        marvin_retry_cfg_t c; cfg_def(&c);
        c.ignore_s = 0;
        marvin_retry_stats_t st;
        run(t, &c, &g_out, &st);
        int wrong = g_out.n != t->n - t->start, bad = 0;
        for (int i = 0; i < g_out.n; i++) {
            wrong += g_out.idx[i] != t->start + i;
            bad += g_out.bad[i];
        }
        if (wrong || bad)
            printf("  re-encoded, same timecodes, damage at %d: %d of %d frames, %d not in their place, %d damaged\n", k0, g_out.n, t->n - t->start,
                   wrong, bad);
        CHECK(!wrong, "re-encoded, same timecodes: the tape from the start on, once, in order");
        CHECK(!bad && !g_foreign, "... and mended with its own frames");
        tape_free(t);
    }
}

/* A deck that sends the time of day as the recording clock: the pictures are the tape's, so its re-reads count. */
static void test_clock_not_tapes(void)
{
    for (int i = 0; i < 4; i++) {
        marvin_retry_cfg_t c; cfg_def(&c);
        marvin_retry_stats_t st;
        tape_t *t = tape_new(3000, 0);
        for (int k = 600; k < 604; k++) t->trans[k] = t->trans[k + 1200] = 1;
        t->search_rate = i & 1 ? 8 : 0;
        t->clock = CLOCK_NOW;
        c.slow = i >> 1;
        t->slow_rate = 0.5;
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "clock not the tape's") == 0 && !st.missing, "clock not the tape's: every frame once");
        CHECK(st.sections && st.sections_fixed == st.sections, "clock not the tape's: mended");
        tape_free(t);
    }
}

/* A camera whose clock starts again whenever it is switched on (its battery is empty): it starts again within the tape while the timecode goes on, and the
 * damage is right there. The date says nothing then, and does no harm. */
static void test_clock_resets(void)
{
    for (int i = 0; i < 6; i++) {
        marvin_retry_cfg_t c; cfg_def(&c);
        marvin_retry_stats_t st;
        tape_t *t = tape_new(3000, 0);
        t->reenc = i & 1;
        t->search_rate = i & 2 ? 8 : 0;
        t->clock_reset_at = 1500;
        const int from = i % 3 == 0 ? 1490 : i % 3 == 1 ? 1500 : 1480;  /* (on both sides, only after it, and right up to it) */
        for (int k = from; k < from + 20; k++) t->trans[k] = 1;
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "clock starts again") == 0 && !st.missing, "clock starts again: every frame once");
        CHECK(st.sections && st.sections_fixed == st.sections, "clock starts again: mended");
        CHECK(!g_foreign, "clock starts again: with its own frames");
        tape_free(t);
    }
}

/* Recordings that all start at timecode 0, and a date that says nothing (none, always the same one, or from the same one on whenever the camera is switched
 * on). The deck winds back from around the change to the next recording: it plays on into that one before it winds, and is not to be taken for being at the
 * start of the one held. On a source that re-encodes no picture tells either. */
static void test_same_timecodes_no_date(void)
{
    static const struct {
        int reenc, search, gap, start, off;     /* off: the damage, so many frames after the place where the wait for the next ends just at the change */
        double starts, run_on, tc_lag;
    } CASE[] = {
        { 1, 0, 0, 0, -15, 0, 0, 0 },           /* TIME CODE jumps to 0 just before it winds, and back */
        { 1, 0, 0, 0, -12, 0, 0, 0 },           /* ... just as it is told to */
        { 1, 0, 0, 0, 1, 0, 0, 0 },             /* the next recording has begun already */
        { 1, 0, 0, 0, -45, 1.2, 0, 0 },         /* it takes long to begin */
        { 1, 0, 60, 0, -10, 1.2, 0, 0 },        /* told so in blank tape, it plays on into the next recording */
        { 1, 1, 60, 0, -30, 2.5, 6, 1.5 },
        { 1, 0, 0, 1400, 30, 0, 3, 0 },         /* the capture began within a recording */
        { 0, 0, 0, 1400, -45, 1.2, 0, 0 },
    };
    for (int i = 0; i < 12; i++) {
        const int n = i < 8 ? i : 2 * (i - 8);  /* (some with another date again) */
        marvin_retry_cfg_t c; cfg_def(&c);
        marvin_retry_stats_t st;
        tape_t *t = tape_new(4300, 0);
        t->strict = 1;
        t->clock = i % 3 == 0 ? CLOCK_NONE : i % 3 == 1 ? CLOCK_STUCK : CLOCK_RESETS;
        t->reenc = CASE[n].reenc;
        t->nrec = 4;
        for (int k = 1; k < 4; k++) {
            t->rec_at[k] = 1000 * k;
            memset(t->blank + 1000 * k - CASE[n].gap, 1, (size_t)CASE[n].gap);
        }
        t->start = CASE[n].start;
        for (int k = 0; k < 3; k++) t->trans[3000 - CASE[n].gap - 72 + CASE[n].off + k] = 1;
        t->rate = 16;
        t->search_rate = t->fwd_rate = CASE[n].search ? 8 : 0;
        t->search_delay_s = CASE[n].search ? CASE[n].starts : 0;
        t->plays_on = 1;
        for (int m = 0; m < DECK_MODES; m++) t->tdelay[m][DECK_REW] = CASE[n].starts;
        t->run_on = t->run_on_young = CASE[n].run_on;
        t->tc_lag = CASE[n].tc_lag;
        c.ignore_s = 0;
        run(t, &c, &g_out, &st);
        int wrong = 0, bad = 0, at = 0;
        for (int k = t->start; k < t->n; k++)
            if (!t->blank[k]) {
                wrong += at >= g_out.n || g_out.idx[at] != k;
                bad += at < g_out.n && g_out.bad[at];
                at++;
            }
        wrong += g_out.n != at;
        if (wrong || bad || g_foreign)
            printf("  same timecodes %d, clock %d: %d of %d frames, %d not in their place, %d damaged, %d of others\n", n, i % 3, g_out.n, at, wrong, bad,
                   g_foreign);
        CHECK(!wrong && !st.missing, "same timecodes, no date: every frame once, in order");
        CHECK(!bad && !g_foreign, "same timecodes, no date: mended with its own frames");
        tape_free(t);
    }
}

/* A tape that plays at a tenth of its speed, on a deck that winds much too far: minutes for every section. No more of them after two. */
static void test_costly(void)
{
    tape_t *t = tape_new(3000, 0);
    for (int s = 0; s < 5; s++)
        for (int k = 800 + 300 * s; k < 803 + 300 * s; k++) t->perm[k] = 1;
    t->rate = 60;
    t->no_fwd = t->no_ff = t->no_tc = 1;
    t->tc_wind = 0;
    t->slow_tape = 1;
    t->slow_rate = 0.1;
    t->max_s = 20000;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(st.paused && st.sections == 2, "sections that take many times what was planned: no more after two");
    CHECK(check_complete(t, &g_out, "costly") == 15 && !g_unfinished, "... and the rest of the tape is captured");
    tape_free(t);
}

/* A deck that never goes silent: after the recording, on blank tape and stopped it sends one picture for ever, and says that it plays (the Sony DSR of
 * 2026-12-29 does it stopped and in tape it cannot read; on blank tape it is a worse case than any seen). The retries near such a place have to end, and the next recording is new tape. */
static void test_frozen_picture(void)
{
    for (int v = 0; v < 12; v++) {
        const int gap = v & 1, wind = v / 6 & 1;
        tape_t *t = tape_new(2500, 0);
        const int end = gap ? 1000 : 2500, k0 = end - 8 - 25 * (v / 2 % 3);
        t->freeze = 1 + v / 2 % 2;
        for (int k = k0; k < k0 + 3; k++) t->trans[k] = 1;
        if (gap) {
            for (int k = 1000; k < 1200; k++) t->blank[k] = 1;
            t->nrec = 2;
            t->rec_at[1] = 1200;
        }
        t->search_rate = wind ? 8 : 0;
        marvin_retry_cfg_t c; cfg_def(&c);
        c.ignore_s = 0;
        marvin_retry_stats_t st;
        run(t, &c, &g_out, &st);
        int dbl;
        const int gone = tape_missing(t, &g_out, &dbl) - (gap ? 2 : 0);     /* (marvin_playdir wants to see three frames go forward) */
        if (gone > 0 || dbl > 60 || g_unfinished)
            printf("  frozen picture %d, %s, damage at %d of %d: %d frame(s) missing, %d again, %.0f s%s\n", t->freeze, gap ? "blank gap" : "tape end", k0,
                   end, gone, dbl, g_end_s, g_unfinished ? ", no end" : "");
        CHECK(gone <= 0 && dbl <= 60 && !g_unfinished, "a deck that never goes silent: all the tape, and an end");
        CHECK(st.missing == 0, "... and nothing is said to be missing");
        tape_free(t);
    }
}

/* The seam of a re-read, and then a stretch of frames without a timecode: they are there, nothing is missing. */
static void test_no_timecode_after_seam(void)
{
    for (int k0 = 504; k0 < 570; k0 += 6) {
        tape_t *t = tape_new(1500, 0);
        for (int k = 500; k < 504; k++) t->trans[k] = 1;
        for (int k = k0; k < k0 + 500; k++) t->perm[k] = t->notc[k] = 1;
        t->search_rate = 8;
        marvin_retry_cfg_t c; cfg_def(&c);
        c.window_s = 10;    /* (the section ends in it) */
        marvin_retry_stats_t st;
        run(t, &c, &g_out, &st);
        int dbl;
        const int gone = tape_missing(t, &g_out, &dbl);
        if (gone || dbl || st.missing)
            printf("  no timecode from %d on: %d gone, %d doubled, says %llu\n", k0, gone, dbl, (unsigned long long)st.missing);
        CHECK(!gone && !dbl, "no timecode after a seam: all the tape");
        CHECK(st.missing == 0, "no timecode after a seam: nothing is said to be missing");
        tape_free(t);
    }
}

/* A stretch the deck cannot read at all (HDV on a DV deck, 2026-12-29): no two frames follow each other there. It costs a section or two, not the
 * tape after it, and nothing gets lost. */
static void test_unreadable_stretch(void)
{
    for (int v = 0; v < 6; v++) {
        tape_t *t = tape_new(4000, 0);
        t->mess_at = 700 + 40 * v;
        t->mess_n = 1500;
        for (int k = 3000; k < 3004; k++) t->trans[k] = 1;
        t->search_rate = 5;
        t->says_winding = 1;
        marvin_retry_cfg_t c; cfg_def(&c);
        c.window_s = v & 1 ? 12 : 0;
        marvin_retry_stats_t st;
        run(t, &c, &g_out, &st);
        int dbl, late = 0;
        const int gone = tape_missing(t, &g_out, &dbl);
        for (int i = 0; i < g_out.n; i++) late += g_out.idx[i] >= 3000 && g_out.idx[i] < 3004 && g_out.bad[i];
        if (gone > 10 || dbl > 10 || st.sections > 4 || late)
            printf("  unreadable from %d: %d frame(s) missing (says %llu), %d again, %u section(s), %u wind(s), %.0f s, %d bad after it\n", t->mess_at, gone,
                   (unsigned long long)st.missing, dbl, (unsigned)st.sections, (unsigned)st.rewinds, g_end_s, late);
        CHECK(gone <= 10 && dbl <= 10, "unreadable stretch: all the tape");     /* (its timecodes are up to 9 frames old: no seam in it can be exact) */
        CHECK(st.sections <= 4 && !g_unfinished, "unreadable stretch: not retried again and again");
        CHECK(!late, "after the unreadable stretch: damage is mended again");
        tape_free(t);
    }
}

/* Every wind refused, at the end of a recording: the deck just plays on, over blank tape into the next one. Nothing is lost. */
static void test_all_refused(void)
{
    tape_t *t = tape_new(3000, 0);
    for (int k = 988; k < 992; k++) t->trans[k] = 1;
    for (int k = 1000; k < 1100; k++) t->blank[k] = 1;
    t->ignore_rew = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    int gone = 0;
    for (int i = 1; i < g_out.n; i++)
        gone += g_out.idx[i] != g_out.idx[i - 1] + 1 && !(g_out.idx[i - 1] == 999 && g_out.idx[i] == 1100);
    CHECK(gone == 0 && g_out.idx[g_out.n - 1] == t->n - 1, "every wind refused: all the tape is in the file");
    tape_free(t);
}

/* PLAY works but is never answered: the deck is left alone, no STOP. */
static void test_play_unanswered(void)
{
    tape_t *t = tape_new(3000, 0);
    for (int k = 500; k < 504; k++) t->trans[k] = 1;
    for (int k = 1500; k < 1504; k++) t->trans[k] = 1;
    t->search_rate = 8;
    t->play_unanswered = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "play unanswered") == 0, "PLAY not answered: mended");
    CHECK(g_stops == 0, "PLAY not answered, but the tape plays: no STOP");
    tape_free(t);
}

/* Drop-frame timecode leaves out two numbers at each minute but every tenth, and nowhere else. */
static void test_drop_frame(void)
{
    marvin_retry_t r;
    memset(&r, 0, sizeof(r));
    r.fps = 30000.0 / 1001;
    CHECK(rt_key_next(&r, 1799, 1802) && !rt_key_next(&r, 1000, 1003), "NTSC: two numbers left out at the minute only");
    CHECK(!rt_key_next(&r, 17999, 18002) && rt_key_next(&r, 17999, 18000), "NTSC: none at the tenth minute");
    CHECK(rt_key_skips(&r, 0, 18000) == 18, "NTSC: 18 in ten minutes");
    r.fps = 25;
    CHECK(!rt_key_next(&r, 1799, 1802) && rt_key_skips(&r, 0, 18000) == 0, "PAL: none");
}

/* A deck that accepts every search and plays on forward: each tried once, then REW. */
static void test_search_ignored(void)
{
    tape_t *t = tape_new(1500, 0);
    for (int k = 300; k < 305; k++) t->trans[k] = 1;
    for (int k = 900; k < 905; k++) t->trans[k] = 1;
    t->search_rate = 8;
    t->search_ignored = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    printf("search ignored: %llu winds, %llu searches\n", (unsigned long long)st.rewinds,
           (unsigned long long)st.searches);
    CHECK(check_complete(t, &g_out, "search ignored") == 0, "search ignored: mended by REW");
    CHECK(st.searches == MARVIN_RETRY_SEARCH_OPS && st.search_op == 0,
          "search ignored: each operand tried once, none kept");
    CHECK(logged("retry: tries: place found after") && logged("retry: tries: 1. search 4f, ") &&
          logged("wind(s), ") && logged("accepted but the deck plays on"), "search ignored: the log has the tries and why");
    tape_free(t);
}

/* Winding set to REW: no search is sent, even to a deck that has one. */
static void test_search_off(void)
{
    tape_t *t = tape_new(800, 0);
    for (int k = 400; k < 405; k++) t->trans[k] = 1;
    t->search_rate = 8;
    marvin_retry_cfg_t c; cfg_def(&c);
    c.wind = MARVIN_RETRY_WIND_REW;
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "search off") == 0 && st.searches == 0 && st.rewinds == 1,
          "wind = REW: REW only");
    tape_free(t);
}

static void test_cluster(void)
{
    /* nothing is known of the tape at first, and on a deck with REW only going back is dear: the wait is long enough for the spots 1.5 s apart to
     * come together, and grows with each */
    tape_t *t = tape_new(900, 0);
    for (int k = 200; k < 203; k++) t->trans[k] = 1;
    for (int k = 240; k < 243; k++) t->trans[k] = 1;
    for (int k = 280; k < 282; k++) t->trans[k] = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "cluster") == 0, "cluster: mended");
    printf("cluster: %llu sections, %llu rewinds, join %.1f s\n", (unsigned long long)st.sections,
           (unsigned long long)st.rewinds, st.join_s);
    CHECK(st.sections == 1 && st.rewinds == 1, "cluster: all three together");
    CHECK(st.join_s > 1.6 && st.join_s < 60, "cluster: the wait is longer than the distances seen, but not without end");
    tape_free(t);
}

static void test_lone_spot_quick(void)
{
    /* one bad spot: re-read soon, a short section (what a wait of some seconds could save of the next way back, as long as nothing is known of the tape) */
    tape_t *t = tape_new(900, 0);
    for (int k = 300; k < 302; k++) t->trans[k] = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "lone") == 0, "lone spot: mended");
    CHECK(st.rewinds == 1 && st.join_s >= 1 && st.join_s < 10, "lone spot: one rewind, short join gap");
    CHECK(logged("retry: bad place at ") && logged("; no distance known yet\n"), "lone spot: the wait is logged, with why");
    tape_free(t);
}

static void test_dense_then_sparse(void)
{
    /* a badly damaged minute (a spot every 2 s), then clean tape with two lone spots far apart:
     * the dense stretch is one sweep, and is not held until the first of the lone spots */
    tape_t *t = tape_new(25 * 180, 0);
    int spots = 0;
    for (int k = 500; k < 500 + 25 * 60; k += 50) { t->trans[k] = 1; spots++; }
    t->trans[25 * 110] = 1;
    t->trans[25 * 165] = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    c.mode = MARVIN_RETRY_MODE_SECTIONS;
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "dense") == 0, "dense then sparse: mended");
    printf("dense: %d spots, %llu sections, %llu rewinds, join at the end %.1f s\n", spots + 2,
           (unsigned long long)st.sections, (unsigned long long)st.rewinds, st.join_s);
    CHECK(st.rewinds < (uint64_t)spots / 2, "dense: many spots per rewind");
    /* (the lone spots, 55 s apart, may come together: on this deck, REW only, a way back costs more than holding so long) */
    const char *s = strstr(g_log, "retry: section 1: ");
    double from = 0, to = 0;
    CHECK(s && sscanf(s, "retry: section 1: %lf-%lf", &from, &to) == 2 && to < 110 && st.sections >= 2,
          "sparse again: the dense stretch does not wait for the lone spots");
    tape_free(t);
}

static void test_whole_tape(void)
{
    /* WHOLE: one pass to the end, then a re-read from the first bad frame; a temporary file */
    tape_t *t = tape_new(25 * 60, 0);
    for (int k = 300; k < 303; k++) t->trans[k] = 1;
    for (int k = 800; k < 802; k++) t->trans[k] = 1;
    for (int k = 1300; k < 1301; k++) t->trans[k] = 2;
    marvin_retry_cfg_t c; cfg_def(&c);
    c.mode = MARVIN_RETRY_MODE_WHOLE;
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "whole") == 0, "whole tape: mended");
    printf("whole: %llu sections, %llu rewinds, whole %d, spool failed %d\n",
           (unsigned long long)st.sections, (unsigned long long)st.rewinds, st.whole, st.spool_failed);
    CHECK(st.whole && !st.spool_failed, "whole tape: held in the temporary file");
    CHECK(st.sections == 1 && st.rewinds == 2, "whole tape: one section, a pass per attempt");
    tape_free(t);
}

static void test_file_storage(void)
{
    /* two attempts (reads 1 and 2 damaged) with the section kept in the temporary file: the same result as in RAM */
    tape_t *t = tape_new(900, 0);
    for (int k = 300; k < 306; k++) t->trans[k] = k < 303 ? 1 : 2;
    marvin_retry_cfg_t c; cfg_def(&c);
    c.storage = MARVIN_RETRY_STORE_FILE;
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "file storage") == 0, "file storage: mended");
    CHECK(!st.spool_failed && st.rewinds == 2 && st.sections_fixed == 1, "file storage: works like RAM");
    tape_free(t);
    /* a folder that cannot be written: in memory, nothing lost */
    t = tape_new(900, 0);
    for (int k = 300; k < 306; k++) t->trans[k] = k < 303 ? 1 : 2;
    snprintf(c.spool_dir, sizeof(c.spool_dir), "no/such/folder");
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "no temporary file") == 0 && st.sections_fixed == 1, "no temporary file: mended all the same");
    tape_free(t);
}

static void test_auto_turns_whole(void)
{
    /* AUTO on a very poor tape, damage every second for minutes: far fewer winds than spots, everything mended (the plan by cost
     * sweeps over many places; it no longer turns to the whole tape) */
    tape_t *t = tape_new(25 * 130, 0);
    int spots = 0;
    for (int k = 250; k < 25 * 110; k += 25) { t->trans[k] = 1; spots++; }
    marvin_retry_cfg_t c; cfg_def(&c);
    c.window_s = 0;
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "auto whole") == 0, "auto: mended");
    printf("auto: %d spots, %llu sections, %llu rewinds, %.0f s\n", spots, (unsigned long long)st.sections,
           (unsigned long long)st.rewinds, g_total_s);
    CHECK(st.rewinds < (uint64_t)spots / 5, "auto: far fewer winds than spots");
    CHECK(g_total_s < 270, "auto: no longer than the tape held and read again");
    tape_free(t);
}

/* AUTO: a bad stretch, then a lone bad frame every 40 s or so: not a very poor tape, the rest of it is not held (DV, Canon MV890
 * 2026-12-28: 24 minutes held for 27 bad frames). A bad stretch long enough for it ends with a long clean one. */
static void test_auto_lone_spots(void)
{
    tape_t *t = tape_new(25 * 700, 0);
    for (int k = 500; k < 25 * 160; k += 60) t->trans[k] = 1;
    for (int k = 25 * 195; k < 25 * 640; k += 25 * 38) t->trans[k] = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "auto sections") == 0, "auto, lone spots: mended");
    CHECK(!logged("holding the rest"), "auto, lone spots: section by section");
    tape_free(t);
}

static void test_auto_bad_stretch(void)
{
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    tape_t *t = tape_new(25 * 450, 0);
    for (int k = 250; k < 25 * 110; k += 25) t->trans[k] = 1;
    t->trans[25 * 300] = 1;
    c.window_s = 10;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "auto whole, over") == 0, "auto, a bad stretch: mended");
    CHECK(!logged("holding the rest") && !st.whole && st.sections >= 2, "auto: section by section, the lone spot on its own");
    tape_free(t);
}

static void test_auto_stays_sections(void)
{
    test_auto_lone_spots();
    test_auto_bad_stretch();
}

/* Slow re-reads: damage that only slow play reads clean. The deck goes back to normal speed after the
 * section; frames it skips there are read once more, at normal speed. */
static void test_slow_reread(void)
{
    marvin_retry_cfg_t c;
    marvin_retry_stats_t st;
    for (int skip = 0; skip <= 3; skip += 3) {
        tape_t *t = tape_new(1000, 0);
        for (int k = 400; k < 405; k++) t->slow_only[k] = 1;
        t->slow_rate = 1.0 / 3;
        t->slow_skip = skip;
        cfg_def(&c);
        c.slow = 1;
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "slow re-read") == 0, "slow re-read: mended");
        CHECK(st.sections == 1 && st.sections_fixed == 1, "slow re-read: one section");
        CHECK(st.rewinds == 1, "slow re-read: one wind, frames the deck skips on its way back were read before");
        tape_free(t);
    }

    /* the same damage without it stays */
    tape_t *t = tape_new(1000, 0);
    for (int k = 400; k < 405; k++) t->slow_only[k] = 1;
    cfg_def(&c);
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "normal re-read") == 5 && st.sections_failed == 1, "normal re-read: not mended");
    tape_free(t);
}

/* A deck that slows the sound down sends it late: it is lined up by the undamaged sound around the damage, and
 * what cannot be is left as it was read. No frame comes out with sound that is not its own. */
static void test_slow_sound(void)
{
    marvin_retry_cfg_t c;
    marvin_retry_stats_t st;
    tape_t *t = tape_new(1000, 0);
    for (int k = 400; k < 405; k++) t->slow_only[k] = 1;
    t->slow_only[410] = 1;
    t->slow_rate = 0.5;
    t->sound = 1;
    t->late[0] = 2881;
    t->late[1] = 1921;
    cfg_def(&c);
    c.slow = 1;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "slow sound") == 0, "slow sound: mended");
    CHECK(g_sound_wrong == 0, "slow sound: every frame has its own sound");
    CHECK(st.sections == 1 && st.sections_fixed == 1, "slow sound: one section");
    CHECK(st.rewinds == 1, "slow sound: one re-read, no other for the seam");
    tape_free(t);

    /* silence tells no delay: but where the slow read is all silent it needs none */
    t = tape_new(1000, 0);
    for (int k = 400; k < 405; k++) t->slow_only[k] = 1;
    t->slow_rate = 0.5;
    t->sound = 2;
    t->late[0] = t->late[1] = 1921;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "slow silence") == 0 && g_sound_wrong == 0, "slow silence: mended");
    tape_free(t);

    /* later than any deck: not found, the first read's sound stays, and no more attempts are spent on it */
    t = tape_new(1000, 0);
    for (int k = 400; k < 405; k++) t->slow_only[k] = 1;
    t->slow_rate = 0.5;
    t->sound = 1;
    t->late[0] = t->late[1] = 30000;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "slow sound, no delay") == 5 && g_sound_wrong == 0,
          "slow sound, no delay: kept as first read");
    CHECK(st.rewinds == 1, "slow sound, no delay: one attempt");
    tape_free(t);

    /* the search for the slow mode plays on past the section: that tape has late sound only */
    t = tape_new(1500, 0);
    for (int k = 400; k < 405; k++) t->slow_only[k] = 1;
    t->slow_rate = 0.5;
    t->sound = 1;
    t->late[0] = 2881;
    t->late[1] = 1921;
    t->trial_s = 30;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "slow sound, trial") == 0 && g_sound_wrong == 0, "slow sound, trial: mended");
    tape_free(t);
}

/* Muted sound (marvin_mute.h) asks for a re-read: the player's goes away, the camera's is found to be on the tape at once. */
static void test_mute(void)
{
    marvin_retry_cfg_t c;
    marvin_retry_stats_t st;
    for (int hdv = 0; hdv < 2; hdv++) {
        cfg_def(&c);
        for (int n = 1; n <= 120; n += n < 30 ? 29 : 30) {     /* 0.04 to 4.8 s */
            tape_t *t = tape_new(1500, hdv);
            t->sound = !hdv;
            t->mute_at = 600;
            t->mute_n = n;
            t->mute_reads = 1;
            run(t, &c, &g_out, &st);
            CHECK(check_complete(t, &g_out, "mute") == 0, "mute: the tape is complete");
            CHECK(g_sound_wrong == 0 && g_mute_out == 0, "mute: the re-read's sound");
            CHECK(st.sections == 1 && st.sections_fixed == 1 && st.rewinds == 1, "mute: one re-read");
            t->mute_reads = 99;
            memset(t->reads, 0, 1500 * sizeof(*t->reads));
            run(t, &c, &g_out, &st);
            CHECK(check_complete(t, &g_out, "mute on the tape") == 0, "mute on the tape: complete");
            CHECK(g_sound_wrong + g_mute_out == n, "mute on the tape: kept");
            CHECK(st.sections == 1 && st.sections_failed == 1 && st.rewinds == 1, "mute on the tape: no second attempt");
            tape_free(t);
        }
        /* longer: silence */
        tape_t *t = tape_new(1500, hdv);
        t->sound = !hdv;
        t->mute_at = 600;
        t->mute_n = 150;
        t->mute_reads = 99;
        run(t, &c, &g_out, &st);
        CHECK(st.sections == 0 && check_complete(t, &g_out, "silence") == 0, "6 s of silence are no mute");
        tape_free(t);
        /* next to damage, before and after it: one section, all of it mended */
        for (int at = 585; at <= 625; at += 40) {
            t = tape_new(1500, hdv);
            t->sound = !hdv;
            t->mute_at = 600;
            t->mute_n = 20;
            t->mute_reads = 1;
            t->trans[at] = 1;
            run(t, &c, &g_out, &st);
            CHECK(check_complete(t, &g_out, "mute and damage") == 0 && g_sound_wrong == 0 && g_mute_out == 0, "mute and damage: both mended");
            CHECK(st.sections == 1 && st.sections_fixed == 1, "mute and damage: one section");
            tape_free(t);
        }
        /* the setting for errors nobody concealed leaves it */
        t = tape_new(1500, hdv);
        t->sound = !hdv;
        t->mute_at = 600;
        t->mute_n = 30;
        t->mute_reads = 1;
        c.trigger = MARVIN_RETRY_TRIGGER_UNCORRECTED;
        run(t, &c, &g_out, &st);
        CHECK(st.sections == 0, "mute: concealed, not retried with \"uncorrected only\"");
        tape_free(t);
    }
    /* DV: a camera's mute where a recording starts */
    cfg_def(&c);
    tape_t *t = tape_new(1500, 0);
    t->sound = 1;
    t->clock_jump_at = t->mute_at = 600;
    t->mute_n = 17;
    t->mute_reads = 99;
    c.ignore_s = 0;
    run(t, &c, &g_out, &st);
    CHECK(st.sections == 0, "a recording's start is no mute");
    tape_free(t);
}

/* The slow mode is looked for in the first slow re-read: it plays on past the section until it is found, and
 * the damage left by it gets one attempt more than set. */
static void test_slow_trial(void)
{
    marvin_retry_cfg_t c;
    marvin_retry_stats_t st;
    tape_t *t = tape_new(1500, 0);
    for (int k = 400; k < 405; k++) t->slow_only[k] = 1;
    for (int k = 1100; k < 1105; k++) t->slow_only[k] = 1;
    t->slow_rate = 1.0 / 3;
    t->trial_s = 60;        /* 20 s of tape: well past the section */
    cfg_def(&c);
    c.slow = 1;
    c.attempts = 1;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "slow trial") == 0, "slow trial: all mended, the tape after the section too");
    CHECK(st.sections == 2 && st.sections_fixed == 2, "slow trial: two sections");
    CHECK(st.rewinds == 3, "slow trial: one attempt more, in the first section only");
    tape_free(t);
}

static tape_t *mode_tape(int n)
{
    static const double rate[MARVIN_RETRY_SLOW_MODES] = { 0.33, 0.33, 0.33, 0.1, 0.1, 0.1, 0.1 };
    tape_t *t = tape_new(n, 0);
    t->modes = 1;
    memcpy(t->mode_rate, rate, sizeof(rate));
    t->slow_rate = rate[0];
    return t;
}

/* A section the slow mode found does not mend is read in the others, whatever number of attempts is set; the one that
 * did it is the first for the next section. */
static void test_slow_modes(void)
{
    marvin_retry_cfg_t c;
    marvin_retry_stats_t st;
    cfg_def(&c);
    c.slow = 1;
    c.join_s = 2.5;     /* a section for each spot */
    c.attempts = 1;
    for (int sound = 0; sound < 2; sound++) {
        tape_t *t = mode_tape(3000);
        t->mode_known = 1;
        t->sound = sound;
        t->late[0] = 2881;
        t->late[1] = 1921;
        for (int k = 0; k < 5; k++) {
            t->slow_only[500 + k] = 1;
            t->needs[1500 + k] = t->needs[2400 + k] = 3;
        }
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "slow modes") == 0 && g_sound_wrong == 0, "slow modes: all mended");
        CHECK(st.sections == 3 && st.sections_fixed == 3, "slow modes: three sections");
        CHECK(st.rewinds == 4, "slow modes: the second section in two modes, the third at once in the better one");
        CHECK(g_found == 3, "slow modes: the better one is kept");
        if (!sound) {
            CHECK(logged("section 2 attempt 1/") && logged("(slow-fwd-1): 0 mended, 5 bad left; damaged blocks: video") &&
                  logged("(slow-fwd-4): 5 mended, 0 bad left"), "slow modes, log: each attempt with its mode");
            CHECK(logged("section 2: all mended after 2 attempt(s), 0 of 5 bad left") && logged("; 2 wind(s) back, "),
                  "slow modes, log: the section");
            CHECK(logged("in all: 3 section(s): 3 mended, 0 partly, 0 unchanged; 15 bad frame(s) at first, 0 left; mended by "
                         "attempt 1: 10, 2: 5, 3: 0, later: 0"), "slow modes, log: the totals");
            CHECK(logged("in all: slow-fwd-1: 2 re-read(s)") && logged("in all: slow-fwd-4: 2 re-read(s)") &&
                  !logged("in all: normal speed"), "slow modes, log: by mode");
        }
        CHECK(logged("back at the tape's speed"), "slow modes, log: the way back to normal speed");
        tape_free(t);
    }

    /* a crease: every mode once, later only one of each speed; none is better */
    tape_t *t = mode_tape(2500);
    for (int k = 0; k < 5; k++) t->perm[500 + k] = t->perm[1500 + k] = 1;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "slow modes, crease") == 10, "slow modes, crease: stays");
    CHECK(st.sections_failed == 2 && st.rewinds == 3 + 3, "slow modes, crease: each speed once, then one again");
    CHECK(g_found == 0, "slow modes, crease: the mode found stays");
    CHECK(logged("nothing mended") && logged("still bad: 01:00:20:00-01:00:20:04 (5)"), "slow modes, crease, log: where");
    tape_free(t);

    /* refused ones cost no wind */
    t = mode_tape(1500);
    t->mode_rate[1] = t->mode_rate[2] = -1;
    for (int k = 0; k < 5; k++) t->needs[500 + k] = 3;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "slow modes, refused") == 0 && st.rewinds == 2 && g_found == 3, "slow modes, refused");
    tape_free(t);

    /* the whole tape plays slowly: the same, and it plays on in the mode found, or in the better one */
    c.slow = 0;
    for (int perm = 0; perm < 2; perm++) {
        t = mode_tape(1500);
        t->mode_known = t->slow_tape = 1;
        t->slow_skip = 2;
        for (int k = 0; k < 5; k++) {
            t->perm[500 + k] = perm;
            t->needs[500 + k] = t->needs[1000 + k] = 3;
        }
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "slow modes, whole tape") == (perm ? 5 : 0), "slow modes, whole tape: complete");
        CHECK(g_found == 3, "slow modes, whole tape: the better one is kept");
        tape_free(t);
    }
}

/* The deck sends a few frames of STA 14 only as it leaves PLAY for a wind and as it changes its speed (Canon MV890): none
 * of them may stay in the file. A camera that re-encodes everything sends nothing else: no damage. */
static void test_deck_concealed(void)
{
    marvin_retry_cfg_t c;
    marvin_retry_stats_t st;
    for (int kind = 0; kind < 6; kind++) {
        cfg_def(&c);
        c.slow = kind > 0;
        c.attempts = kind == 0 ? 2 : 1;
        tape_t *t = kind < 2 ? tape_new(2500, 0) : mode_tape(2500);
        t->slow_rate = 1.0 / 3;
        t->conceal = 4;
        t->conceal_play = 30;
        t->slow_skip = kind == 3 ? 2 : 0;
        t->search_rate = 12;
        t->search_pics = 1;
        for (int k = 0; k < 5; k++) {
            if (kind == 0)
                t->trans[500 + k] = t->trans[1500 + k] = 1;
            else if (kind == 5)
                t->perm[500 + k] = 1;
            else
                (kind == 4 ? t->needs : t->slow_only)[500 + k] = kind == 4 ? 3 : 1;
        }
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "deck concealed") == (kind == 5 ? 5 : 0), "deck concealed: the damage");
        CHECK(g_sta14 == 0, "deck concealed: none of its frames is in the file");
        printf("deck concealed %d: %d such frames, %llu winds\n", kind, g_sta14, (unsigned long long)st.rewinds);
        CHECK(st.sections <= 2, "deck concealed: they make no sections");
        tape_free(t);
    }

    for (int ignore = 0; ignore < 2; ignore++) {
        cfg_def(&c);
        c.ignore_s = ignore ? 5 : 0;
        tape_t *t = tape_new(1000, 0);
        t->reenc = 1;
        t->conceal_play = 30;
        for (int k = 0; k < 5; k++) t->trans[500 + k] = 1;
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "re-encoding camera") == 0 && st.sections == 1 && st.rewinds == 1,
              "re-encoding camera: only the damage is re-read");
        tape_free(t);
    }
}

/* The way to the section is played at normal speed, slow play begins 2 s before it; a deck whose modes all have one speed
 * needs no more than one wind to find that out. */
static void test_slow_lead(void)
{
    marvin_retry_cfg_t c;
    marvin_retry_stats_t st;
    cfg_def(&c);
    c.slow = 1;
    c.attempts = 1;
    c.preroll_s = 12;
    tape_t *t = mode_tape(2500);
    for (int k = 0; k < MARVIN_RETRY_SLOW_MODES; k++) t->mode_rate[k] = 0.34;
    for (int k = 0; k < 5; k++) t->perm[1000 + k] = 1;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "one speed") == 5 && st.rewinds == 2, "one speed: twice, not seven times");
    CHECK(logged("no other speed left"), "one speed: said so");
    tape_free(t);

    t = tape_new(2500, 0);
    t->slow_rate = 0.1;
    for (int k = 0; k < 5; k++) t->slow_only[1000 + k] = 1;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "lead-in") == 0 && st.rewinds == 1, "lead-in: mended");
    const char *p = strstr(g_log, "finding it ");
    double s = p ? atof(p + 11) : 0;
    printf("lead-in: %.1f s to the section, 12 s of tape at 1/10\n", s);
    CHECK(s > 15 && s < 40, "lead-in: most of it at normal speed");
    tape_free(t);
}

/* How far the tape moves with a command is learned: a search that runs on for 6 s of tape after PLAY, but for 1 s if it had
 * only just begun (Canon MV890); a deck that takes long to change its speed. */
/* Dropouts in which the deck repeats old timecodes and pictures, and sends more or fewer frames than the tape has there: the
 * frames get the timecodes they must have, so that the re-read's go where they belong, and none is too many. */
static int g_part, g_parts = 1;     /* test_dropout(): this part of its cases */
static void test_dropout(void)
{
    static const int came[] = { 48, 42, 38, 63, 28 };     /* the last two: DVCAM tape at DV speed, DV tape at DVCAM speed */
    marvin_retry_cfg_t c;
    marvin_retry_stats_t st;
    for (int slow = 0; slow < 2; slow++)
        for (int kind = 0; kind < 4; kind++)
            for (int k = 0; k < 5; k++) {
                if ((slow * 20 + kind * 5 + k) % g_parts != g_part)
                    continue;
                cfg_def(&c);
                c.slow = slow;
                c.attempts = 1;
                tape_t *t = tape_new(2600, 0);
                t->slow_rate = 1.0 / 3;
                t->search_rate = 8;
                t->search_pics = 1;
                t->drop_len = 42;
                t->drop_n = came[k];
                t->drop_kind = kind;
                t->drop_at[0] = 600;
                t->drop_at[1] = slow ? 1000 : 0;
                t->drop_at[2] = 2000;
                if (!slow)  /* read well the second time */
                    t->drop_once = 1;
                run(t, &c, &g_out, &st);
                char what[64];
                snprintf(what, sizeof(what), "dropout, kind %d, %d frames for 42%s", kind, came[k], slow ? ", slow" : "");
                int bad = check_complete(t, &g_out, what);
                printf("%s: %d bad, %llu section(s), %llu wind(s)\n", what, bad, (unsigned long long)st.sections,
                       (unsigned long long)st.rewinds);
                CHECK(bad == 0, what);
                CHECK(st.rewinds == st.sections, "dropout: one re-read each");
                CHECK(logged("timecodes in a dropout"), "dropout: said so");
                tape_free(t);
            }
    if (g_part)
        return;
    /* more or fewer frames than any tape speed explains */
    for (int k = 0; k < 2; k++) {
        cfg_def(&c);
        tape_t *t = tape_new(1500, 0);
        t->drop_len = 42;
        t->drop_n = k ? 20 : 76;
        t->drop_kind = 3;
        t->drop_at[0] = 600;
        run(t, &c, &g_out, &st);
        CHECK(logged("left as read") && !logged("put right"), "dropout with too many or too few frames: left alone");
        tape_free(t);
    }
    /* a recording begins in the dropout: its timecodes are not as far apart as the time that passed */
    cfg_def(&c);
    c.ignore_s = 0;
    tape_t *t = tape_new(1500, 0);
    t->drop_len = 42;
    t->drop_n = 48;
    t->drop_at[0] = 600;
    t->key_jump_at = 620;
    t->key_jump = 5000;
    run(t, &c, &g_out, &st);
    CHECK(logged("left as read") && !logged("put right"), "dropout with a new recording in it: left alone");
    tape_free(t);
}

static void test_moves(void)
{
    marvin_retry_cfg_t c;
    marvin_retry_stats_t st;
    cfg_def(&c);
    c.slow = 1;
    c.attempts = 1;
    c.join_s = 1;   /* a wind for each spot */
    for (int kind = 0; kind < 3; kind++) {
        tape_t *t = tape_new(6000, 0);
        t->slow_rate = 1.0 / 3;
        t->search_rate = 13;
        t->search_pics = 1;
        t->search_delay_s = kind == 1 ? 0.7 : 2.5;
        t->run_on = kind == 1 ? 4 : 6;
        t->run_on_young = 1;
        t->conceal = 4;
        t->conceal_play = 30;
        t->slow_delay_s = kind == 2 ? 3 : 0.8;
        t->slow_skip = 3;
        for (int s = 0; s < 8; s++)
            for (int k = 0; k < 3; k++) t->slow_only[600 + s * 650 + k] = 1;
        run(t, &c, &g_out, &st);
        printf("moves %d: %llu winds, runs on %.1f s, preroll %.1f s, slow play after %.1f s, back after %.1f s of tape\n", kind,
               (unsigned long long)st.rewinds, g_learned.search_coast_s[0], st.preroll_s, g_learned.slow_move_s,
               g_learned.back_move_s);
        CHECK(check_complete(t, &g_out, "moves") == 0, "moves: all mended");
        CHECK(st.rewinds == 8 + (kind == 2), "moves: one wind per spot, one more to learn that slow play begins late");
        CHECK(g_sta14 == 0, "moves: none of the deck's frames in the file");
        CHECK(fabs(g_learned.search_coast_s[0] - t->run_on - DELIVERY_S * t->search_rate) < 1, "moves: how far the search runs on");
        CHECK(fabs(g_learned.slow_move_s - t->slow_delay_s) < 0.8, "moves: how far the tape goes until slow play");
        CHECK(st.preroll_s < 6 + t->slow_delay_s, "moves: the preroll stays small");
        const marvin_retry_learned_t keep = g_learned;
        g_learned_in = &keep;
        run(t, &c, &g_out, &st);
        g_learned_in = NULL;
        CHECK(st.rewinds == 8 && check_complete(t, &g_out, "moves, known") == 0, "moves: known the next time");
        tape_free(t);
    }
}

static void test_apart(void)
{
    tape_t *t = tape_new(2000, 0);
    for (int k = 200; k < 203; k++) t->trans[k] = 1;
    for (int k = 1200; k < 1203; k++) t->trans[k] = 1;  /* 40 s later: separate */
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "apart") == 0, "apart: mended");
    CHECK(st.sections == 2 && st.sections_fixed == 2, "apart: two sections");
    tape_free(t);
}

static void test_permanent(void)
{
    tape_t *t = tape_new(700, 0);
    for (int k = 300; k < 304; k++) t->perm[k] = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    int bad = check_complete(t, &g_out, "permanent");
    CHECK(bad == 4, "crease: the damage stays");
    CHECK(st.sections_failed == 1, "crease: counted as failed");
    CHECK(st.rewinds == MARVIN_RETRY_ATTEMPTS_DEFAULT, "crease: every attempt used while damage is left");
    tape_free(t);
}

/* "Auto": another attempt only as long as the last one made something better. */
static void test_while_better(void)
{
    static const struct { int trans[6], perm, attempts, left; unsigned rewinds; } T[] = {
        { { 1, 2, 3, 3, 3, 3 }, 0, 5, 0, 3 },   /* each mends something: until all is */
        { { 1, 1, 5, 5, 5, 5 }, 0, 5, 4, 2 },   /* the second mends nothing: that is it */
        { { 1, 2, 3, 4, 5, 6 }, 0, 3, 3, 3 },   /* at most so many */
        { { 0, 0, 0, 0, 0, 0 }, 1, 5, 6, 1 },   /* a crease */
    };
    for (int i = 0; i < 4; i++) {
        tape_t *t = tape_new(700, 0);
        for (int k = 0; k < 6; k++) {
            t->trans[300 + k] = T[i].trans[k];
            t->perm[300 + k] = (unsigned char)T[i].perm;
        }
        marvin_retry_cfg_t c; cfg_def(&c);
        c.attempts = T[i].attempts;
        c.while_better = 1;
        marvin_retry_stats_t st;
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "while better") == T[i].left, "while better: what is left");
        CHECK(st.rewinds == T[i].rewinds, "while better: so many attempts");
        tape_free(t);
    }
}

static void test_attempt_limit(void)
{
    tape_t *t = tape_new(700, 0);
    for (int k = 300; k < 306; k++) t->trans[k] = k - 299;   /* 1..6 reads to come clean */
    marvin_retry_cfg_t c; cfg_def(&c);
    c.attempts = 2;
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    int bad = check_complete(t, &g_out, "attempt limit");
    CHECK(bad == 4, "attempt limit: what three reads could not mend stays");
    CHECK(st.rewinds == 2 && st.sections_partly == 1, "attempt limit: stops after 2 attempts");
    tape_free(t);
}

static void test_lost(void)
{
    tape_t *t = tape_new(600, 0);
    t->lost1[250] = 1;
    t->lost1[251] = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "lost") == 0, "lost frames: filled in by the re-read");
    CHECK(st.sections_fixed == 1, "lost frames: fixed");
    tape_free(t);
}

static void test_no_timecode(void)
{
    tape_t *t = tape_new(800, 0);
    for (int k = 400; k < 404; k++) { t->trans[k] = 1; t->notc[k] = 1; }
    t->tc_wind = 0;
    t->rate = 20;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "no tc") == 0, "no timecode while winding: mended");
    /* (the wind runs into the tape's start: how long it took says only that the deck is at least so fast) */
    CHECK(st.rew_rate > 8, "no timecode while winding: the wind speed was learned");
    tape_free(t);
}

/* The re-read's timecode is unreadable from before the section to past the damage (both reads
 * damaged there): the first unit that lines up is after the first bad frame, though the deck
 * played from before the section. That is no "too late" landing: one wind per attempt, not
 * MAX_RESEEKS + 1 (each wind landing the same way). */
static void test_reread_no_timecode(void)
{
    tape_t *t = tape_new(900, 0);
    for (int k = 400; k < 425; k++) t->perm[k] = 1;
    for (int k = 360; k < 410; k++) t->notc2[k] = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    c.attempts = 2;
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    int bad = check_complete(t, &g_out, "re-read no tc");
    CHECK(bad == 25, "re-read without timecode: the damage stays");
    CHECK(st.rewinds == 2, "re-read without timecode: one wind per attempt");
    CHECK(st.sections_failed == 1, "re-read without timecode: given up after 2 attempts");
    tape_free(t);
}

static void test_slow_deck(void)
{
    /* winds slower than the first guess: lands too late, winds again */
    tape_t *t = tape_new(1500, 0);
    for (int k = 500; k < 700; k += 20) t->trans[k] = 1;
    t->tc_wind = 0;
    t->rate = 2;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "slow deck") == 0, "slow deck: mended");
    printf("slow deck: %llu rewinds, speed %.1f\n", (unsigned long long)st.rewinds, st.rew_rate);
    CHECK(st.rew_rate < 4, "slow deck: the slow wind speed was learned");
    tape_free(t);
}

static void test_stale_frame(void)
{
    /* the deck sends the frame it showed last once more as PLAY starts: no extra wind for it */
    tape_t *t = tape_new(1200, 0);
    for (int k = 400; k < 404; k++) t->trans[k] = 1;
    for (int k = 900; k < 902; k++) t->trans[k] = 1;
    t->stale = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "stale") == 0, "stale frame after PLAY: mended");
    CHECK(st.rewinds == 2, "stale frame after PLAY: one wind per section");
    tape_free(t);
}

static void test_hdv_stale(void)
{
    /* HDV: a stale picture after PLAY, the deck playing on after REW: GOPs stay whole */
    tape_t *t = tape_new(1500, 1);
    for (int k = 400; k < 404; k++) t->trans[k] = 1;
    for (int k = 1000; k < 1003; k++) t->trans[k] = 2;
    t->stale = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "hdv stale") == 0, "HDV stale picture: mended, every picture once");
    CHECK(g_out.cc_breaks == 0, "HDV stale picture: continuity counters");
    tape_free(t);
}

static void test_end_of_tape(void)
{
    tape_t *t = tape_new(500, 0);
    for (int k = 494; k < 500; k++) t->trans[k] = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "end of tape") == 0, "damage at the end: mended");
    tape_free(t);
}

static void test_window(void)
{
    /* damage every 2 s for 72 s: more than the 30 s window holds */
    tape_t *t = tape_new(2600, 0);
    for (int k = 300; k < 2100; k += 50) t->trans[k] = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    c.window_s = 30;
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "window") == 0, "window: mended");
    CHECK(st.sections >= 3, "window: split into window-sized sections");
    tape_free(t);
}

static void test_uncorrected_mode(void)
{
    tape_t *t = tape_new(600, 0);
    for (int k = 200; k < 205; k++) t->trans[k] = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    c.trigger = MARVIN_RETRY_TRIGGER_UNCORRECTED;
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "uncorrected") == 0, "STA 7 is uncorrected: retried");
    CHECK(st.rewinds == 1, "uncorrected: one rewind");
    tape_free(t);
}

static void test_hdv(void)
{
    tape_t *t = tape_new(1200, 1);
    for (int k = 400; k < 410; k++) t->trans[k] = 1;
    t->lost1[700] = 0;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "hdv") == 0, "HDV: damaged GOPs replaced");
    CHECK(st.sections_fixed == 1, "HDV: fixed");
    CHECK(g_out.cc_breaks == 0, "HDV: continuity counters re-phased at the seams");
    tape_free(t);
}

static void test_hdv_permanent(void)
{
    tape_t *t = tape_new(1200, 1);
    for (int k = 400; k < 403; k++) t->perm[k] = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "hdv permanent") == 3, "HDV crease: stays");
    CHECK(g_out.cc_breaks == 0, "HDV crease: continuity counters re-phased");
    tape_free(t);
}

static void test_block_map(void)
{
    uint8_t *f = malloc(FRAME_LEN), *g = malloc(FRAME_LEN);
    uint8_t map[NSEQ * 150];
    make_dv(f, 5, 0);
    CHECK(dv_error_block_map(f, FRAME_LEN, NULL, 1, map) == DV_BLOCK_GOOD, "clean frame grades good");
    make_dv(g, 5, 1);
    CHECK(dv_error_block_map(g, FRAME_LEN, NULL, 1, map) == DV_BLOCK_ERROR, "STA 7 grades error");
    /* copied audio: a block equal to another of the frame */
    make_dv(f, 5, 0);
    memcpy(f + 22 * 80 + 8, f + 6 * 80 + 8, 72);
    CHECK(dv_error_block_map(f, FRAME_LEN, NULL, 1, map) == DV_BLOCK_SUSPECT, "copied audio is suspect");
    CHECK(map[6] == DV_BLOCK_SUSPECT && map[22] == DV_BLOCK_SUSPECT, "both copies suspect");
    /* re-encoding camera: every video block STA 14; only those equal to the previous frame count */
    make_dv(f, 5, 0);
    make_dv(g, 6, 0);
    CHECK(dv_error_sta14_pct(f, FRAME_LEN) == 0, "not re-encoded");
    all_sta14(f);
    all_sta14(g);
    CHECK(dv_error_sta14_pct(f, FRAME_LEN) == 100, "re-encoded");
    memcpy(g + 7 * 80 + 4, f + 7 * 80 + 4, 76);   /* one block stuck from the previous frame */
    CHECK(dv_error_block_map(g, FRAME_LEN, f, 1, map) == DV_BLOCK_CONCEALED, "re-encoded: stuck block concealed");
    CHECK(map[7] == DV_BLOCK_CONCEALED && map[8] == DV_BLOCK_GOOD, "re-encoded: new picture data good");
    CHECK(dv_error_block_map(g, FRAME_LEN, f, 0, map) == DV_BLOCK_CONCEALED && map[8] == DV_BLOCK_CONCEALED,
          "a deck that does not re-encode: concealed");
    free(f);
    free(g);
}

static void test_cc_fix(void)
{
    marvin_retry_cc_fix_t f;
    marvin_retry_cc_fix_init(&f);
    uint8_t p[188];
    memset(p, 0xFF, sizeof(p));
    p[0] = 0x47; p[1] = 0x48; p[2] = 0x10;
    int out[6];
    int in[6] = {4, 5, 6, 11, 12, 13};
    unsigned rd[6] = {0, 0, 0, 1, 1, 1};
    for (int i = 0; i < 6; i++) {
        p[3] = (uint8_t)(0x10 | in[i]);
        marvin_retry_cc_fix_apply(&f, p, 1, rd[i]);
        out[i] = p[3] & 15;
    }
    CHECK(out[0] == 4 && out[2] == 6 && out[3] == 7 && out[5] == 9, "CC continues across the seam");
}

static void test_rew_refused(void)
{
    tape_t *t = tape_new(900, 0);
    for (int k = 300; k < 304; k++) t->trans[k] = 1;
    t->ignore_rew = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "rew refused") == 4, "REW refused: nothing lost, damage kept");
    CHECK(st.sections_failed == 1, "REW refused: section given up");
    tape_free(t);
}

static void test_hdv_lost_gop(void)
{
    tape_t *t = tape_new(1200, 1);
    for (int k = 600; k < 612; k++) t->lost1[k] = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "hdv lost gop") == 0, "HDV: a GOP lost in transit is read again");
    CHECK(g_out.cc_breaks == 0, "HDV lost GOP: continuity counters re-phased");
    tape_free(t);
}

/* The first read stops three pictures into a GOP, without a picture that is damaged; the next ones have all of it but for damage at its end. */
static void test_hdv_longer_gop(void)
{
    tape_t *t = tape_new(1200, 1);
    for (int k = 603; k < 612; k++) t->lost1[k] = 1;
    for (int k = 609; k < 612; k++) t->perm[k] = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "hdv longer gop") == 3, "HDV: of two damaged reads of a GOP the one with more good pictures");
    CHECK(g_out.cc_breaks == 0, "HDV longer GOP: continuity counters re-phased");
    tape_free(t);
}

/* A dropout that no read gets over: its frames are not read, which is not the deck's fault. */
static void test_hdv_dropout_unread(void)
{
    tape_t *t = tape_new(1200, 1);
    for (int k = 600; k < 612; k++) t->lost1[k] = 2;
    for (int k = 612; k < 618; k++) t->perm[k] = 1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    run(t, &c, &g_out, &st);
    CHECK(g_out.n == 1188 && st.sections == 1, "HDV dropout: the rest is there");
    CHECK(st.unread == 12 && st.missing == 0, "HDV dropout: unread, not missing because of the deck");
    tape_free(t);
}

/* A deck that sends search pictures while it winds back an HDV tape, their DTS running on from the last picture played as if
 * the tape went on (Sony HDR-HC1E, 2026-12-28: they were taken for the tape after the section, went into the file, every
 * landing looked too late, and after that nothing was let go any more until the capture ended). */
static void test_hdv_trick_play(void)
{
    static const struct { double search, run_on, coast; int tc_wind, no_tc, state; } D[] = {
        { 12, 0, 0, 1, 0, 0 }, { 9, 18, 0, 1, 0, 0 }, { 0, 0, 0, 1, 0, 0 }, { 5, 2, 0, 1, 0, 1 },
        { 0, 6, 0, 1, 0, 0 }, { 20, 0, 1, 1, 0, 0 },
        { 0, 0, 0, 0, 0, 1 }, { 0, 4, 0, 0, 0, 0 },         /* no TIME CODE while it rewinds */
        { 12, 0, 0, 0, 1, 1 }, { 0, 0, 1, 0, 1, 1 },        /* none at all, TRANSPORT STATE only */
    };
    char what[96];
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_stats_t st;
    for (unsigned i = 0; i < sizeof(D) / sizeof(D[0]); i++) {
        tape_t *t = tape_new(3600, 1);
        for (int k = 1400; k < 1412; k++) t->trans[k] = 1;
        for (int k = 2400; k < 2403; k++) t->perm[k] = 1;
        t->trick = 1;
        t->search_rate = D[i].search;
        t->run_on = t->run_on_young = D[i].run_on;
        t->coast_s = D[i].coast;
        t->tc_wind = D[i].tc_wind;
        t->no_tc = D[i].no_tc;
        t->says_winding = D[i].state;
        run(t, &c, &g_out, &st);
        snprintf(what, sizeof(what), "hdv search pictures, deck %u", i);
        CHECK(check_complete(t, &g_out, what) == 3, "HDV search pictures: only the crease is left");
        CHECK(st.sections_fixed == 1 && st.sections == 2, "HDV search pictures: the dirt is mended");
        CHECK(g_out.cc_breaks == 0, "HDV search pictures: continuity counters");
        CHECK(D[i].no_tc || !D[i].tc_wind || !logged("landed past the section"), "HDV search pictures: not taken for a landing");
        CHECK(g_idle_held < 3, "HDV search pictures: nothing is held once a section is done");
        tape_free(t);
    }
    /* the deck takes PLAY but goes on showing search pictures for a minute: wound again, and nothing is written twice */
    tape_t *t = tape_new(4000, 1);
    for (int k = 1400; k < 1412; k++) t->trans[k] = 1;
    t->trick = 1;
    t->search_rate = 12;
    t->stuck_play = 1;
    run(t, &c, &g_out, &st);
    CHECK(check_complete(t, &g_out, "hdv stuck") == 0, "HDV, a PLAY that does nothing: mended");
    CHECK(g_idle_held < 3, "HDV, a PLAY that does nothing: nothing is held after it");
    tape_free(t);
}

/* Search pictures with a clock of their own that still come seconds after PLAY are no tape that was read: where the deck landed is told without them.
 * Counted as tape, every landing seemed that much earlier than it was, so it was aimed that much too late: onto the damage itself, whose first GOP then
 * was never read again. */
static void test_hdv_late_search_pictures(void)
{
    for (int i = 0; i < 14; i++) {
        tape_t *t = tape_new(2000, 1);
        const int at = 648 + i / 2 * 6;
        for (int k = 501; k < 503; k++) t->trans[k] = 2;    /* (what the deck does is learned here) */
        for (int k = 568; k < 572; k++) t->trans[k] = 1;
        for (int k = at; k < at + 100; k++) t->trans[k] = t->notc[k] = 1;       /* a clogged head */
        for (int k = 1700; k < 1702; k++) t->trans[k] = 2;
        t->strict = t->tc_session = 1;
        t->max_s = 3000;
        t->trick = 1;
        t->trick_dts = 1 + i % 2;
        t->search_rate = 8.55;
        t->fwd_rate = 9;
        t->rate = 26;
        t->search_delay_s = 1.13;
        t->play_delay_s = 3.2;
        t->run_on = 1.34;
        t->run_on_young = 0.67;
        t->says_winding = 1;
        t->tc_wind = 0;
        marvin_retry_cfg_t c; cfg_def(&c);
        marvin_retry_stats_t st;
        run(t, &c, &g_out, &st);
        char what[60];
        snprintf(what, sizeof(what), "hdv late search pictures, from %d, clock %d", at, t->trick_dts);
        CHECK(check_complete(t, &g_out, what) == 0, "HDV, search pictures long after PLAY: all mended");
        tape_free(t);
    }
}

/* One GOP that the first read got wrong without a sign, just before the damage, and a landing so early that the re-read comes there late after PLAY:
 * that is no deck that sends other data on every read (as one is that never sent a picture twice). */
static void test_hdv_misread_gop(void)
{
    for (int fresh = 0; fresh < 2; fresh++) {
        tape_t *t = tape_new(3600, 1);
        for (int k = 2004; k < 2006; k++) t->trans[k] = 1;
        t->trick = 1;
        t->search_rate = 7.8;
        t->search_delay_s = 1.8;
        t->run_on = t->run_on_young = 14;
        t->play_delay_s = 2.7;
        t->says_winding = 1;
        t->fresh = fresh;
        t->misread_at = 1980;
        marvin_retry_cfg_t c; cfg_def(&c);
        marvin_retry_stats_t st;
        run(t, &c, &g_out, &st);
        CHECK(check_complete(t, &g_out, "hdv misread gop") == 0, "HDV, a GOP misread without a sign: all mended");
        CHECK(logged("does not send the same data twice") == fresh, "HDV: a deck is known not to repeat its data only when it never did");
        tape_free(t);
    }
}

static double pick(unsigned *seed, double a, double b)
{
    *seed = *seed * 1103515245u + 12345u;
    return a + (b - a) * ((*seed >> 8 & 0xffff) / 65536.0);
}

/* The output is the tape in order, but for the blank stretches between its recordings; returns the damaged units. */
static int check_in_order(const tape_t *t, const char *what)
{
    int i = 0, bad = 0;
    for (int k = 0; k < t->n; k++) {
        if (t->blank[k])
            continue;
        if (i >= g_out.n || g_out.idx[i] != k) {
            printf("FAIL %s: unit %d of the output is %d, not %d (of %d)\n", what, i, i < g_out.n ? g_out.idx[i] : -1, k, t->n);
            g_failures++;
            return -1;
        }
        bad += g_out.bad[i++];
    }
    return bad;
}

/* A second recording, whose timecode starts at 0 as the first one's did, begins just after what is held (or a little before the wait is over), and the way
 * forward to the end of what is held overshoots into it by chance: the way back from there is found, and the rest of the tape is not lost. */
static void test_return_into_next_recording(void)
{
    unsigned seed = 101;
    int over = 0;
    for (int i = 0; i < 50; i++) {
        marvin_retry_cfg_t c;
        marvin_retry_stats_t st;
        const int hdv = i & 1;
        const double len = pick(&seed, 12, 60);
        tape_t *t = return_tape(hdv, pick(&seed, 0, 1) < 0.5 ? len + 20 : len - 1, &c);
        const int at = 504 + (int)(FPS * len), gap = pick(&seed, 0, 1) < 0.7 ? (int)(FPS * pick(&seed, 1, 8)) : 0;
        t->strict = t->tc_session = 1;
        t->max_s = 3000;
        t->nrec = 2;
        t->rec_at[1] = at;
        t->rec_dts[0] = DTS_BASE;
        t->rec_dts[1] = DTS_BASE / 3;
        memset(t->blank + at - gap, 1, (size_t)gap);
        t->search_rate = pick(&seed, 5, 14);
        t->fwd_rate = t->search_rate * pick(&seed, 0.8, 1.3);
        t->search_pics = !hdv && pick(&seed, 0, 1) < 0.5;
        t->trick = hdv && pick(&seed, 0, 1) < 0.7;
        t->trick_dts = (int)pick(&seed, 0, 2.99);
        t->run_on = pick(&seed, 0, 1) < 0.5 ? pick(&seed, 0, 3) : pick(&seed, 3, 9);
        t->run_on_young = t->run_on * pick(&seed, 0.2, 1);
        t->play_delay_s = pick(&seed, 0.5, 3);
        t->no_tc = pick(&seed, 0, 1) < 0.2;
        t->says_winding = pick(&seed, 0, 1) < 0.6;
        t->tc_lag = pick(&seed, 0, 1) < 0.3 ? pick(&seed, 1, 3) : 0;
        run(t, &c, &g_out, &st);
        char what[60];
        snprintf(what, sizeof(what), "return into the next recording, tape %d", i);
        CHECK(check_in_order(t, what) == 0 && !st.missing, "return into the next recording: all of the tape, mended");
        over += logged("the deck is after the end of what is held");
        tape_free(t);
    }
    CHECK(over > 0, "return into the next recording: it came to that");
}

/* Damage in one recording, then in the next one from its first seconds on: a section that begins soon after the end of a recording is not that end again. */
static void test_next_recording_mended(void)
{
    static const int AT[] = { 10, 20, 32, 48, 60, 75 };
    for (int i = 0; i < 8; i++) {
        marvin_retry_cfg_t c; cfg_def(&c);
        marvin_retry_stats_t st;
        const int hdv = i & 1;
        c.ignore_s = i & 2 ? 2 : 0;
        tape_t *t = tape_new((int)(FPS * 150), hdv);
        t->strict = 1;
        t->max_s = 3000;
        if (i & 4) {
            t->search_rate = t->fwd_rate = 8;
            t->search_pics = !hdv;
        }
        for (size_t p = 0; p < sizeof(AT) / sizeof(AT[0]); p++)
            for (int k = 0; k < 3; k++)
                t->trans[(int)(AT[p] * FPS) + k] = 1;
        memset(t->blank + (int)(40 * FPS), 1, (size_t)(4 * FPS));
        memset(t->blank + (int)(90 * FPS), 1, (size_t)(4 * FPS));
        run(t, &c, &g_out, &st);
        CHECK(check_in_order(t, "the next recording") == 0, "the next recording: its damage is mended too");
        tape_free(t);
    }
}

/* REW is five times faster than guessed, and nothing tells where the deck is while it winds: it ends minutes before the capture's start, in blank tape, in
 * tape of the same recording, or in an older recording whose timecode began at 0 too. Nothing of that may get into the file, and no further winds go
 * from there: by the track number (in DV frames, or as the deck answers), or, without one, for having seen the deck wind back. */
static void test_before_start(void)
{
    for (int i = 0; i < 12; i++) {
        const int hdv = i & 1, before = i / 2 % 3, atn = i < 6;    /* before: 0 blank, 1 the same recording, 2 an older one */
        marvin_retry_cfg_t c; cfg_def(&c);
        marvin_retry_stats_t st;
        tape_t *t = tape_new((int)(FPS * 90), hdv);
        const int front = (int)(FPS * 900);
        t->strict = t->no_tc = t->tc_session = 1;
        t->max_s = 3000;
        t->rate = 100;
        t->per_s = 1;
        t->cass_s = 3600;
        t->place_s = front / FPS;
        if (before)
            tape_front(t, front);
        if (before == 2) {
            t->nrec = 1;
            t->rec_dts[0] = DTS_BASE;
        }
        if (atn) {
            t->atn_step = 12;
            t->atn_frames = !hdv;
            t->atn_deck = 1;
            t->atn_base[0] = (int64_t)front * 12;
            t->atn_bf[0] = 1;
        }
        for (int k = 0; k < 3; k++)
            t->trans[(int)(20 * FPS) + k] = t->trans[(int)(60 * FPS) + k] = 1;
        run(t, &c, &g_out, &st);
        char what[64];
        snprintf(what, sizeof(what), "before the start, %s, %s, %s", hdv ? "HDV" : "DV", before == 0 ? "blank" : before == 1 ? "the same recording" : "an older one",
                 atn ? "track numbers" : "none");
        CHECK(check_in_order(t, what) == 0, what);
        CHECK(!g_giveups && !st.missing && st.sections_fixed == 2 && st.rewinds <= 4, "before the start: found with few winds");
        tape_free(t);
    }
}

/* Decks of all kinds, by chance: how fast they wind, how long they take for it, how far they run on, what they say meanwhile
 * and how late, what their search pictures' clock does. Whatever the deck, no picture of the tape is missing. A deck that answers
 * TIME CODE: every picture once, in order. (Left, 2026-12-28, of 4000 decks: 13 get some tape twice, 1 in 40 some dirt not
 * mended.) join_s > 0: so far apart bad places are read in one sweep, with winds forward over the good tape between them; there every deck has to
 * give every picture once, in order. fresh: decks that do not send the same data twice. */
static void test_hdv_any_deck(int from, int n, int verbose, double join_s, int fresh)
{
    marvin_retry_cfg_t c; cfg_def(&c);
    c.join_s = join_s;
    marvin_retry_stats_t st;
    unsigned long long winds = 0, sections = 0;
    double over = 0;
    int worst = 0, unmended = 0;
    for (int i = from; i < from + n; i++) {
        unsigned seed = 77u + (unsigned)i * 7919u;
        tape_t *t = tape_new(3600, 1);
        for (int j = 0; j < 4; j++) {
            const int at = 900 + 600 * j + (int)pick(&seed, 0, 150);
            for (int k = at; k < at + 5; k++) t->trans[k] = 1;
        }
        t->trick = pick(&seed, 0, 1) < 0.8;
        t->trick_dts = (int)pick(&seed, 0, 3);
        t->search_rate = pick(&seed, 0, 1) < 0.8 ? pick(&seed, 3, 25) : 0;
        t->rate = pick(&seed, 8, 40);
        t->search_delay_s = pick(&seed, 0, 1) < 0.5 ? pick(&seed, 0, 3) : 0;
        t->early_state = pick(&seed, 0, 1) < 0.5;
        t->says_winding = pick(&seed, 0, 1) < 0.7;
        t->tc_lag = pick(&seed, 0, 1) < 0.5 ? pick(&seed, 0, 3) : 0;
        t->no_tc = pick(&seed, 0, 1) < 0.15;
        t->tc_wind = pick(&seed, 0, 1) < 0.7;
        t->run_on = pick(&seed, 0, 1) < 0.5 ? pick(&seed, 0, 9) : 0;
        t->run_on_young = t->run_on / 4;
        t->play_delay_s = pick(&seed, 0.3, 5);
        t->plays_on = pick(&seed, 0, 1) < 0.5;
        t->fresh = fresh;
        run(t, &c, &g_out, &st);
        char what[200];
        snprintf(what, sizeof(what), "deck %d: search %.0fx rew %.0fx delay %.1f early %d state %d tc lag %.1f no_tc %d tc_wind %d "
                 "run on %.1f play %.1f trick %d/%d plays on %d", i, t->search_rate, t->rate, t->search_delay_s, t->early_state,
                 t->says_winding, t->tc_lag, t->no_tc, t->tc_wind, t->run_on, t->play_delay_s, t->trick, t->trick_dts, t->plays_on);
        static unsigned char seen[4096];
        memset(seen, 0, sizeof(seen));
        int missing = t->n, bad = 0;
        for (int k = 0; k < g_out.n; k++) {
            bad += g_out.bad[k];
            if (g_out.idx[k] < t->n && !seen[g_out.idx[k]]) {
                seen[g_out.idx[k]] = 1;
                missing--;
            }
        }
        if (missing)
            printf("FAIL %s: %d picture(s) of the tape missing\n", what, missing);
        CHECK(!missing, "any deck: nothing of the tape is lost");
        if (!t->no_tc || verbose || join_s > 0)
            check_complete(t, &g_out, what);
        const int extra = (int)(st.rewinds - st.sections);
        if (bad || (verbose && extra > 1))
            printf("%s%s: %d bad, %llu sections, %llu winds, %.0f s\n", bad ? "left: " : "", what, bad,
                   (unsigned long long)st.sections, (unsigned long long)st.rewinds, g_total_s);
        unmended += bad != 0;
        CHECK(g_idle_held < 3, "any deck: nothing is held once a section is done");
        winds += st.rewinds;
        sections += st.sections;
        over += g_total_s - t->n / FPS;
        worst = extra > worst ? extra : worst;
        tape_free(t);
    }
    printf("any deck: %d decks, %llu sections, %llu winds, at most %d more than sections, %.1f s a section\n", n, sections, winds,
           worst, over / (double)sections);
    CHECK(unmended * 20 <= n, "any deck: the dirt is mended on nearly all");
}

/* The release budget (writer queue room): nothing beyond it goes, and a budgeted flush lets
 * everything go in order, a piece per call. */
static void test_budget(void)
{
    memset(&g_out, 0, sizeof(g_out));
    g_out.last_cc = -1;
    marvin_retry_cfg_t c; cfg_def(&c);
    marvin_retry_t *r = marvin_retry_new(&c, on_release, &g_out);
    uint8_t *frame = malloc(FRAME_LEN);
    marvin_retry_set_release_budget(r, 0);
    for (int k = 0; k < 100; k++) {
        marvin_retry_unit_t u;
        memset(&u, 0, sizeof(u));
        make_dv(frame, k, 0);
        u.data = frame; u.len = FRAME_LEN; u.fps = FPS; u.meta = &k; u.meta_len = sizeof(k);
        u.key_valid = 1; u.key = KEY_BASE + k;
        marvin_retry_push(r, k / FPS, &u);
    }
    CHECK(g_out.n == 0, "budget 0: nothing released");
    int calls = 0, left;
    do {
        marvin_retry_set_release_budget(r, 3 * FRAME_LEN);
        int before = g_out.n;
        left = marvin_retry_flush_some(r);
        CHECK(g_out.n - before <= 3, "a budgeted flush stays within the budget");
        calls++;
    } while (left > 0 && calls < 100);
    CHECK(left == 0 && g_out.n == 100 && calls == 34, "budgeted flush: all of it, in pieces");
    for (int i = 0; i < g_out.n; i++)
        if (g_out.idx[i] != i) { CHECK(0, "budgeted flush: in order"); break; }
    marvin_retry_free(r);
    free(frame);
}

/* A slow drive (10 ms and more for every read and write) with the held tape in the temporary file: no call waits for it, and
 * everything goes in order as it comes back. */
static double wall(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void slow_drive(const char *ms)
{
#ifdef _WIN32
    _putenv_s("MARVIN_TEST_SPOOL_DELAY_MS", ms);
#else
    setenv("MARVIN_TEST_SPOOL_DELAY_MS", ms, 1);
#endif
}

static void test_slow_drive(void)
{
    const struct timespec nap = { .tv_nsec = 5000000 };
    memset(&g_out, 0, sizeof(g_out));
    g_out.last_cc = -1;
    marvin_retry_cfg_t c; cfg_def(&c);
    c.storage = MARVIN_RETRY_STORE_FILE;
    slow_drive("10");
    marvin_retry_t *r = marvin_retry_new(&c, on_release, &g_out);
    uint8_t *frame = malloc(FRAME_LEN);
    marvin_retry_set_release_budget(r, 0);
    double t0 = wall();
    for (int k = 0; k < 200; k++) {
        marvin_retry_unit_t u;
        memset(&u, 0, sizeof(u));
        make_dv(frame, k, 0);
        u.data = frame; u.len = FRAME_LEN; u.fps = FPS; u.meta = &k; u.meta_len = sizeof(k);
        u.key_valid = 1; u.key = KEY_BASE + k;
        marvin_retry_push(r, k / FPS, &u);
    }
    CHECK(wall() - t0 < 1.5, "slow drive: 200 frames taken in less time than 200 writes need");
    while (marvin_spool_waiting(r->sp) && wall() - t0 < 60)
        nanosleep(&nap, NULL);
    CHECK(marvin_spool_ready(r->sp, r->s[0]->u[0].blk) && !marvin_spool_ready(r->sp, r->s[140]->u[0].blk),
          "slow drive: what goes next is in memory, the rest only in the file");
    double longest = 0;
    int left, calls = 0;
    t0 = wall();
    do {
        const double a = wall();
        marvin_retry_set_release_budget(r, SIZE_MAX);
        left = marvin_retry_flush_some(r);
        const double took = wall() - a;
        longest = took > longest ? took : longest;
        calls++;
        if (left)
            nanosleep(&nap, NULL);
    } while (left && wall() - t0 < 60);
    CHECK(left == 0 && g_out.n == 200 && calls > 5, "slow drive: all of it, as it comes back");
    CHECK(longest < 1.5, "slow drive: no call waits for all of it");
    for (int i = 0; i < g_out.n; i++)
        if (g_out.idx[i] != i) { CHECK(0, "slow drive: in order"); break; }
    marvin_retry_free(r);
    free(frame);
    slow_drive("0");
}

static void test_dropout_0(void) { g_part = 0; g_parts = 3; test_dropout(); g_part = 0; g_parts = 1; }
static void test_dropout_1(void) { g_part = 1; g_parts = 3; test_dropout(); g_part = 0; g_parts = 1; }
static void test_dropout_2(void) { g_part = 2; g_parts = 3; test_dropout(); g_part = 0; g_parts = 1; }
static void test_hdv_any_decks(void) { test_hdv_any_deck(0, 200, 0, 0, 0); }
/* Long sweeps on the same decks: winds forward that start inside the held tape, where search pictures with a clock that runs on have timecodes of it.
 * (Before the clock was watched, runs_on() in marvin_retry_travel.c, each of the six parts had search pictures in the file.) */
static void test_hdv_sweeps_0(void) { test_hdv_any_deck(0, 200, 0, 40, 0); }
static void test_hdv_sweeps_1(void) { test_hdv_any_deck(200, 200, 0, 40, 0); }
static void test_hdv_sweeps_2(void) { test_hdv_any_deck(400, 200, 0, 40, 0); }
static void test_hdv_sweeps_3(void) { test_hdv_any_deck(600, 200, 0, 40, 0); }
static void test_hdv_sweeps_4(void) { test_hdv_any_deck(800, 200, 0, 40, 0); }
static void test_hdv_sweeps_5(void) { test_hdv_any_deck(1000, 200, 0, 40, 0); }
static void test_hdv_sweeps_fresh(void) { test_hdv_any_deck(0, 200, 0, 40, 1); }

/* The tests and about how long each takes (s): for the shards. */
static const struct { void (*fn)(void); double cost; } TESTS[] = {
    { test_block_map, 0.2 },
    { test_budget, 0.2 },
    { test_cc_fix, 0.2 },
    { test_clean, 0.2 },
    { test_ignore_start, 0.2 },
    { test_end_junk, 0.2 },
    { test_scene_change, 0.7 },
    { test_search, 0.7 },
    { test_preroll_learned, 1.2 },
    { test_search_slow_start, 0.6 },
    { test_search_play_unanswered, 0.2 },
    { test_stops_in_reread, 0.4 },
    { test_forward_refused_slow, 1.5 },
    { test_return, 1.5 },
    { test_before_start, 3 },
    { test_return_with_damage_left, 0.5 },
    { test_return_slow, 1.5 },
    { test_return_too_far, 1 },
    { test_stands_still, 1 },
    { test_says_stopped, 1 },
    { test_hdv_recording_mid_gop, 1 },
    { test_hdv_no_dts_in_cut_gop, 2 },
    { test_far_too_early, 1 },
    { test_spot_limits, 2 },
    { test_long_window, 3 },
    { test_equal_modes_once, 1.5 },
    { test_pause_count, 0.1 },
    { test_playback, 1.5 },
    { test_search_no_pictures, 0.2 },
    { test_search_coast, 0.8 },
    { test_search_ignored, 0.8 },
    { test_lost_aside, 0.8 },
    { test_play_unanswered, 0.8 },
    { test_all_refused, 0.8 },
    { test_ignored_into_next_recording, 2.0 },
    { test_reencoded_same_timecodes, 3.0 },
    { test_clock_not_tapes, 1 },
    { test_clock_resets, 1 },
    { test_same_timecodes_no_date, 3 },
    { test_costly, 2.0 },
    { test_unreadable_stretch, 1.5 },
    { test_no_timecode_after_seam, 0.3 },
    { test_frozen_picture, 2.0 },
    { test_drop_frame, 0.8 },
    { test_search_off, 0.2 },
    { test_cluster, 0.2 },
    { test_lone_spot_quick, 0.2 },
    { test_dense_then_sparse, 1.7 },
    { test_whole_tape, 1 },
    { test_file_storage, 0.2 },
    { test_slow_drive, 6 },
    { test_auto_turns_whole, 1.9 },
    { test_auto_lone_spots, 8 },
    { test_auto_bad_stretch, 3 },
    { test_slow_reread, 0.8 },
    { test_slow_sound, 1.7 },
    { test_slow_trial, 0.5 },
    { test_slow_modes, 3.7 },
    { test_deck_concealed, 4 },
    { test_slow_lead, 1.3 },
    { test_moves, 9.5 },
    { test_dropout_0, 8.3 },
    { test_dropout_1, 8.3 },
    { test_dropout_2, 8.3 },
    { test_apart, 0.2 },
    { test_permanent, 0.2 },
    { test_attempt_limit, 0.2 },
    { test_while_better, 0.5 },
    { test_lost, 0.2 },
    { test_no_timecode, 0.2 },
    { test_reread_no_timecode, 0.2 },
    { test_slow_deck, 0.2 },
    { test_stale_frame, 0.2 },
    { test_hdv_stale, 0.2 },
    { test_end_of_tape, 0.2 },
    { test_window, 1 },
    { test_uncorrected_mode, 0.2 },
    { test_hdv, 0.2 },
    { test_hdv_permanent, 0.2 },
    { test_rew_refused, 0.2 },
    { test_hdv_lost_gop, 0.2 },
    { test_hdv_longer_gop, 0.2 },
    { test_hdv_dropout_unread, 0.2 },
    { test_hdv_trick_play, 0.2 },
    { test_hdv_misread_gop, 0.2 },
    { test_hdv_late_search_pictures, 0.5 },
    { test_return_into_next_recording, 8 },
    { test_next_recording_mended, 2 },
    { test_hdv_any_decks, 1.4 },
    { test_hdv_sweeps_0, 3 },
    { test_hdv_sweeps_1, 3 },
    { test_hdv_sweeps_2, 3 },
    { test_hdv_sweeps_3, 3 },
    { test_hdv_sweeps_4, 3 },
    { test_hdv_sweeps_5, 3 },
    { test_hdv_sweeps_fresh, 3 },
};
#define N_TESTS ((int)(sizeof(TESTS) / sizeof(TESTS[0])))

/* One of `of` shards, about equally long: the longest tests first, each into the shard with the least so far. */
static void run_shard(int shard, int of)
{
    int in[N_TESTS], taken[N_TESTS] = { 0 };
    double load[64] = { 0 };
    for (int n = 0; n < N_TESTS; n++) {
        int next = -1, least = 0;
        for (int i = 0; i < N_TESTS; i++)
            if (!taken[i] && (next < 0 || TESTS[i].cost > TESTS[next].cost))
                next = i;
        for (int s = 1; s < of; s++)
            if (load[s] < load[least])
                least = s;
        taken[next] = 1;
        in[next] = least;
        load[least] += TESTS[next].cost;
    }
    for (int i = 0; i < N_TESTS; i++)
        if (in[i] == shard)
            TESTS[i].fn();
}

int main(int argc, char **argv)
{
    if (argc > 3 && !strcmp(argv[1], "shard")) {    /* shard I N: I of 0 .. N - 1 */
        const int i = atoi(argv[2]), n = atoi(argv[3]);
        if (n < 1 || n > 64 || i < 0 || i >= n)
            return 2;
        run_shard(i, n);
        printf("shard %d of %d: %d failure(s)\n", i, n, g_failures);
        return g_failures != 0;
    }
    if (argc > 2 && !strcmp(argv[1], "play"))       /* a flight recorder dump from the field */
        return retry_play_file(argv[2]);
    if (argc > 1 && !strcmp(argv[1], "decks")) {    /* decks N FROM JOIN_S FRESH */
        test_hdv_any_deck(argc > 3 ? atoi(argv[3]) : 0, argc > 2 ? atoi(argv[2]) : 300, 1, argc > 4 ? atof(argv[4]) : 0, argc > 5 && atoi(argv[5]));
        return g_failures != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "before")) {
        test_before_start();
        printf("%d failure(s)\n", g_failures);
        return g_failures != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "auto")) {
        test_auto_turns_whole();
        test_auto_stays_sections();
        return g_failures != 0;
    }
    if (argc > 1 && !strcmp(argv[1], "hdv")) {     /* these alone, quickly */
        test_search_no_pictures();
        test_hdv_stale();
        test_hdv();
        test_hdv_permanent();
        test_hdv_lost_gop();
        test_hdv_longer_gop();
        test_hdv_dropout_unread();
        test_hdv_trick_play();
        printf("%d failure(s)\n", g_failures);
        return g_failures != 0;
    }
    test_block_map();
    test_budget();
    test_cc_fix();
    test_clean();
    test_ignore_start();
    test_end_junk();
    test_scene_change();
    test_search();
    test_preroll_learned();
    test_search_slow_start();
    test_search_play_unanswered();
    test_stops_in_reread();
    test_forward_refused_slow();
    test_return();
    test_before_start();
    test_return_with_damage_left();
    test_return_slow();
    test_return_too_far();
    test_stands_still();
    test_says_stopped();
    test_hdv_recording_mid_gop();
    test_hdv_no_dts_in_cut_gop();
    test_far_too_early();
    test_spot_limits();
    test_long_window();
    test_equal_modes_once();
    test_pause_count();
    test_playback();
    test_search_no_pictures();
    test_search_coast();
    test_search_ignored();
    test_lost_aside();
    test_play_unanswered();
    test_all_refused();
    test_ignored_into_next_recording();
    test_reencoded_same_timecodes();
    test_clock_not_tapes();
    test_clock_resets();
    test_same_timecodes_no_date();
    test_costly();
    test_unreadable_stretch();
    test_no_timecode_after_seam();
    test_frozen_picture();
    test_drop_frame();
    test_search_off();
    test_cluster();
    test_lone_spot_quick();
    test_dense_then_sparse();
    test_whole_tape();
    test_file_storage();
    test_slow_drive();
    test_auto_turns_whole();
    test_auto_stays_sections();
    test_slow_reread();
    test_slow_sound();
    test_mute();
    test_slow_trial();
    test_slow_modes();
    test_deck_concealed();
    test_slow_lead();
    test_moves();
    test_dropout();
    test_apart();
    test_permanent();
    test_attempt_limit();
    test_while_better();
    test_lost();
    test_no_timecode();
    test_reread_no_timecode();
    test_slow_deck();
    test_stale_frame();
    test_hdv_stale();
    test_end_of_tape();
    test_window();
    test_uncorrected_mode();
    test_hdv();
    test_hdv_permanent();
    test_rew_refused();
    test_hdv_lost_gop();
    test_hdv_longer_gop();
    test_hdv_dropout_unread();
    test_hdv_trick_play();
    test_hdv_misread_gop();
    test_hdv_late_search_pictures();
    test_return_into_next_recording();
    test_next_recording_mended();
    test_hdv_any_deck(0, 200, 0, 0, 0);
    test_hdv_any_deck(0, 1200, 0, 40, 0);
    test_hdv_any_deck(0, 200, 0, 40, 1);
    if (g_failures) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("all marvin_retry tests passed\n");
    return 0;
}
