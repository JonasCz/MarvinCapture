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

/* Retry of bad tape sections: the slow modes. */

#include "marvin_retry_priv.h"

/* How long before the section slow play is asked for. */
double rt_lead_len(const marvin_retry_t *r)
{
    if (!r->dm.l.slow_move.n)
        return MARVIN_RETRY_SLOW_LEAD_S;
    double d = (r->dm.l.slow_move.mean > 0 ? r->dm.l.slow_move.mean : 0) + SPARE_S;
    return d < SPARE_S + 0.5 ? SPARE_S + 0.5 : d > LEAD_MAX_S ? LEAD_MAX_S : d;
}

/* How much good tape after the damage a slow re-read needs. */
double rt_after_len(const marvin_retry_t *r)
{
    double d = r->dm.l.back_move.mean + SPARE_S;
    return d < SLOW_AFTER_S ? SLOW_AFTER_S : d > PLAY_ON_MAX_S ? PLAY_ON_MAX_S : d;
}

int marvin_retry_plays_slow(const marvin_retry_t *r)
{
    return r && r->cfg.slow && !r->hdv && !r->join_pass && !r->joining && !r->no_slow && !r->leaving;
}

void marvin_retry_set_slow(marvin_retry_t *r, int on, int trying, double speed)
{
    if (!r)
        return;
    const int told = (on != 0) | (trying != 0) << 1;
    if (told != r->fr_slow || speed != r->fr_speed) {
        r->fr_slow = told;
        r->fr_speed = speed;
        rt_record_add(r, MARVIN_FR_SLOW, MARVIN_FR_V_SET, told, speed);
    }
    if (!on)
        r->cfg.slow = 0;
    r->slow_trying = trying && r->cfg.slow;
    r->slow_speed = speed;
}

/* ---- the deck's other slow modes (see the header) ----------------------- */

void marvin_retry_set_slow_modes(marvin_retry_t *r, int found, const double speed[MARVIN_RETRY_SLOW_MODES])
{
    if (!r)
        return;
    r->slow_found = found >= 0 && found < MARVIN_RETRY_SLOW_MODES ? found : -1;
    if (r->slow_found != r->fr_found) {
        r->fr_found = r->slow_found;
        rt_record_add(r, MARVIN_FR_SLOW, MARVIN_FR_V_FOUND, r->slow_found, 0);
    }
    for (int i = 0; i < MARVIN_RETRY_SLOW_MODES; i++)
        if (speed[i] != r->fr_modes[i]) {
            r->fr_modes[i] = speed[i];
            rt_record_add(r, MARVIN_FR_SLOW, MARVIN_FR_V_MODE + i, 0, speed[i]);
        }
    memcpy(r->mode_speed, speed, sizeof(r->mode_speed));
}

int marvin_retry_slow_mode(const marvin_retry_t *r)
{
    return r && !r->join_pass && !r->joining ? r->mode : -1;
}

int marvin_retry_slow_best(marvin_retry_t *r)
{
    int m = r ? r->mode_take : -1;
    if (r)
        r->mode_take = -1;
    return m;
}

/* A mode a section read in those of mask can still be read in, from the one found on; -1 none. One that is as fast as one
 * of them is the same to the deck. */
int rt_next_mode(const marvin_retry_t *r, unsigned mask)
{
    if (r->slow_found < 0 || r->hdv || r->slow_trying || r->no_slow)
        return -1;
    for (int k = 0; k < MARVIN_RETRY_SLOW_MODES; k++) {
        int i = (r->slow_found + k) % MARVIN_RETRY_SLOW_MODES, same = mask >> i & 1;
        double v = r->mode_speed[i];
        for (int j = 0; j < MARVIN_RETRY_SLOW_MODES && v > 0; j++)
            same |= (mask >> j & 1) && r->mode_speed[j] > v / SAME_SPEED && r->mode_speed[j] < v * SAME_SPEED;
        if (!same && v >= 0)
            return i;
    }
    return -1;
}

/* The attempts this section gets at most, as far as is known now. */
int rt_attempts_max(const marvin_retry_t *r)
{
    int n = r->attempt, set = r->cfg.attempts + r->bonus;
    unsigned mask = r->mode_mask;
    if (r->slow_found >= 0)
        mask |= 1u << (r->mode >= 0 ? r->mode : r->slow_found);
    for (int i; (i = rt_next_mode(r, mask)) >= 0; n++)
        mask |= 1u << i;
    n += r->cfg.slow && r->slow_found >= 0 && !r->repeated && !r->no_slow;
    n = n > set ? n : set;
    const int most = r->cfg.attempts + SPOT_READS_MORE;
    return n <= most ? n : r->attempt > most ? r->attempt : most;
}

int marvin_retry_slow_refused(marvin_retry_t *r)
{
    if (!r || r->mode < 0)
        return -1;
    rt_record_add(r, MARVIN_FR_SLOW, MARVIN_FR_V_REFUSED, 0, 0);
    r->mode_speed[r->mode] = -1;
    r->mode_mask |= 1u << r->mode;
    int m = rt_next_mode(r, r->mode_mask);
    r->mode = m == r->slow_found ? -1 : m;
    r->repeated |= m < 0;
    r->probing = m >= 0 && r->mode_speed[m] == 0;
    r->lead_in = r->phase == MARVIN_RETRY_SEEKING && !r->matched && r->cfg.slow && !r->probing;
    if (m >= 0)
        r->mode_mask |= 1u << m;
    else if (!r->cfg.slow)
        r->slow_play = 0;       /* the tape's own mode */
    return r->mode;
}

int marvin_retry_reencodes(const marvin_retry_t *r)
{
    return r ? r->reenc : -1;
}

int marvin_retry_lead_in(const marvin_retry_t *r)
{
    return r && r->lead_in;
}

/* How well the attempt's mode read: is it better than the one found? */
void rt_mode_judge(marvin_retry_t *r)
{
    unsigned bad = rt_tape_bad(r);
    if (r->mode_judged || r->slow_found < 0 || !(r->rd_blocks > 0))
        return;
    r->mode_judged = 1;
    double share = r->rd_bad / r->rd_blocks;
    if (r->mode < 0) {
        if ((r->mode_mask >> r->slow_found & 1) && r->found_share < 0)
            r->found_share = share;
    } else if (bad * 2 <= r->bad_before && (r->found_share < 0 || share <= r->found_share) &&
               (r->mode_best < 0 || share < r->best_share)) {
        r->mode_best = r->mode;
        r->best_share = share;
    }
}

/* The section gets no more attempts. */
void rt_modes_done(marvin_retry_t *r)
{
    if (r->mode_best < 0)
        return;
    r->mode_take = r->mode_best;
    if (!r->cfg.slow && r->mode == r->mode_best)
        r->slow_play = 0;       /* the tape plays on in it */
    r->mode_best = -1;
}

/* How fast a slow re-read plays now, 0 not known. */
double rt_reread_speed(const marvin_retry_t *r)
{
    if (r->slow_found < 0)
        return r->slow_speed;
    double v = r->mode_speed[r->mode >= 0 ? r->mode : r->slow_found];
    return v > 0 ? v : 0;
}

/* The re-read is past the damage and the deck does not even play slowly yet: slow play is asked for earlier from now on, and
 * the section gets one more attempt for it. */
void rt_slow_late(marvin_retry_t *r)
{
    if (!r->slow_key_valid || !r->slow_play || r->join_pass || r->cursor < 0 || r->cursor >= r->n || !r->s[r->cursor]->key_valid)
        return;
    int first;
    double x = rt_key_seconds(r, r->s[r->cursor]->key, r->slow_key) + SPARE_S;
    r->slow_key_valid = 0;
    if (!rt_section_bad(r, &first) || x <= 0 || x > 60)
        return;
    if (!r->dm.l.slow_move.n || x > r->dm.l.slow_move.mean) {
        r->dm.l.slow_move.mean = x;
        r->dm.l.slow_move.n++;
    }
    rt_rlog(r, "retry: slow play had not begun when the damage was over: %.1f s before the section next\n", rt_lead_len(r));
    if (r->slow_missed)
        return;
    r->slow_missed = 1;
    r->bonus++;
    r->mode_mask &= ~(1u << (r->mode >= 0 ? r->mode : r->slow_found >= 0 ? r->slow_found : 0));
}

/* On the way to the section, each tick: the speed of the attempt's mode is measured now. As fast as one the section was
 * read in: the next mode, without another wind. Else on at normal speed until the section is near. */
void rt_survey(marvin_retry_t *r)
{
    double far = 0;
    if (!r->probing || r->mode < 0 || !(r->mode_speed[r->mode] > 0) || r->act != MARVIN_RETRY_ACT_NONE || r->play_t <= 0)
        return;
    r->probing = 0;
    r->slow_measured = 1;
    int known = rt_ahead(r, &far), same = 0;
    double v = r->mode_speed[r->mode];
    for (int j = 0; j < MARVIN_RETRY_SLOW_MODES; j++)
        same |= j != r->mode && (r->mode_mask >> j & 1) && r->mode_speed[j] > v / SAME_SPEED &&
                r->mode_speed[j] < v * SAME_SPEED;
    if (same) {
        int m = rt_next_mode(r, r->mode_mask);
        if (m >= 0 && (!known || far < SURVEY_MIN_S))
            return;             /* too near: this read is one more at that speed, the others have the next wind */
        rt_rlog(r, "retry: this slow mode is as fast as one before (%.2fx): %s\n", v,
             m >= 0 ? "on to the next" : "no other speed left, the best one again");
        if (m >= 0) {
            r->mode = m;
            r->act = MARVIN_RETRY_ACT_PLAY;
            r->replay = 1;
            return;
        }
        r->repeated = 1;
        if (known && far > rt_lead_len(r) + SURVEY_MIN_S)
            r->mode = r->mode_best;
    }
    if (r->cfg.slow && known && far > rt_lead_len(r) + SURVEY_MIN_S) {
        rt_rlog(r, "retry: PLAY: this slow mode runs at %.2fx, the section is %.1f s ahead: there at normal speed\n", v, far);
        r->act = MARVIN_RETRY_ACT_PLAY;
    }
    r->replay = r->act == MARVIN_RETRY_ACT_PLAY;
}
