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

#include "marvin_scene.h"
#include <math.h>
#include <string.h>
#include <time.h>

void marvin_scene_config_defaults(marvin_scene_config_t *cfg, double fps)
{
    cfg->debounce_frames = 5;
    cfg->date_gap_seconds = 1.0;
    cfg->tc_jump_seconds = 1.0;
    cfg->fps = fps;
}

void marvin_scene_config_hdv(marvin_scene_config_t *cfg, double fps)
{
    marvin_scene_config_defaults(cfg, fps);
    cfg->debounce_frames = 3;
}

void marvin_scene_init(marvin_scene_detector_t *d, const marvin_scene_config_t *cfg)
{
    memset(d, 0, sizeof(*d));
    d->cfg = *cfg;
}

unsigned marvin_scene_debounce_window(const marvin_scene_detector_t *d)
{
    return d->cfg.debounce_frames;
}

int marvin_scene_pending(const marvin_scene_detector_t *d, long *start_index)
{
    if (!d->pending_active)
        return 0;
    if (start_index)
        *start_index = d->pending_start_index;
    return 1;
}

static void state_from_record(marvin_scene_state_t *s, const marvin_scene_record_t *r)
{
    memset(s, 0, sizeof(*s));
    if (r->tc_valid) {
        s->tc_valid = 1;
        s->tc_hour = r->tc_hour;
        s->tc_minute = r->tc_minute;
        s->tc_second = r->tc_second;
        s->tc_frame = r->tc_frame;
        s->tc_drop_frame = r->tc_drop_frame;
        s->tc_source = r->tc_source;
        s->tc_index = r->frame_index;
        s->tc_ts_valid = r->ts_valid;
        s->tc_ts = r->ts;
    }
    if (r->date_valid) {
        s->date_valid = 1;
        s->date_day = r->date_day;
        s->date_month = r->date_month;
        s->date_year = r->date_year;
    }
    if (r->time_valid) {
        s->time_valid = 1;
        s->time_hour = r->time_hour;
        s->time_minute = r->time_minute;
        s->time_second = r->time_second;
    }
    s->date_index = r->frame_index;
    s->date_ts_valid = r->ts_valid;
    s->date_ts = r->ts;
    if (r->ts_valid) {
        s->ts_valid = 1;
        s->ts = r->ts;
        s->ts_index = r->frame_index;
    }
}

/* Copies only the fields present in r into state, leaving fields r doesn't
 * have untouched (a frame with no date pack shouldn't erase the last known
 * date). */
static void state_advance(marvin_scene_state_t *state, const marvin_scene_record_t *r)
{
    if (r->tc_valid) {
        state->tc_valid = 1;
        state->tc_hour = r->tc_hour;
        state->tc_minute = r->tc_minute;
        state->tc_second = r->tc_second;
        state->tc_frame = r->tc_frame;
        state->tc_drop_frame = r->tc_drop_frame;
        state->tc_source = r->tc_source;
        state->tc_index = r->frame_index;
        state->tc_ts_valid = r->ts_valid;
        state->tc_ts = r->ts;
    }
    /* date and time only as a pair: a time without its date (a frame just after midnight that
     * lost its date pack) would pair the new time with the old day */
    if (r->date_valid && r->time_valid) {
        state->date_valid = 1;
        state->date_day = r->date_day;
        state->date_month = r->date_month;
        state->date_year = r->date_year;
        state->time_valid = 1;
        state->time_hour = r->time_hour;
        state->time_minute = r->time_minute;
        state->time_second = r->time_second;
        state->date_index = r->frame_index;
        state->date_ts_valid = r->ts_valid;
        state->date_ts = r->ts;
    }
    if (r->ts_valid) {
        state->ts_valid = 1;
        state->ts = r->ts;
        state->ts_index = r->frame_index;
    }
}

/* Standard SMPTE drop-frame frame-count formula: for NTSC drop-frame
 * (nominal 30 fps), frame numbers :00 and :01 are skipped at the start of
 * every minute except multiples of ten, so
 *   count = (h*3600+m*60+s)*fps + f - 2*(total_minutes - total_minutes/10)
 * Non-drop and non-30fps rates use a plain fixed-fps count. */
static long tc_frame_count(const marvin_scene_state_t *s, int nominal_fps)
{
    long total_minutes = (long)s->tc_hour * 60 + s->tc_minute;
    long count = ((long)s->tc_hour * 3600 + (long)s->tc_minute * 60 + s->tc_second) * nominal_fps +
                 s->tc_frame;
    if (s->tc_drop_frame && nominal_fps == 30) {
        long dropped_minutes = total_minutes - total_minutes / 10;
        count -= dropped_minutes * 2;
    }
    return count;
}

static long frames_per_day(int nominal_fps, int drop_frame)
{
    long count = (long)nominal_fps * 3600 * 24;
    if (drop_frame && nominal_fps == 30)
        count -= 2 * (1440 - 144);
    return count;
}

/* Seconds-since-an-arbitrary-epoch for a full date+time, only meaningful as
 * a difference between two such values. */
static double datetime_seconds(const marvin_scene_state_t *s)
{
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = s->date_year - 1900;
    tmv.tm_mon = s->date_month - 1;
    tmv.tm_mday = s->date_day;
    tmv.tm_hour = s->time_hour;
    tmv.tm_min = s->time_minute;
    tmv.tm_sec = s->time_second;
    /* Days since an epoch, computed by hand (no timegm on all platforms,
     * and mktime is timezone-dependent) -- only relative gaps matter here. */
    long y = tmv.tm_year + 1900;
    long m = tmv.tm_mon + 1;
    long a = (14 - m) / 12;
    long yy = y + 4800 - a;
    long mm = m + 12 * a - 3;
    long jdn = tmv.tm_mday + (153 * mm + 2) / 5 + 365L * yy + yy / 4 - yy / 100 + yy / 400 - 32045;
    double seconds = (double)jdn * 86400.0 + tmv.tm_hour * 3600.0 + tmv.tm_min * 60.0 + tmv.tm_sec;
    return seconds;
}

double marvin_scene_ts_seconds(int64_t from, int64_t to)
{
    int64_t d = (to - from) & ((1LL << 33) - 1);
    if (d >= (1LL << 32))
        d -= 1LL << 33;
    return d / 90000.0;
}

/* Timecode and camera clock went on by the same time: closer than this (s). */
#define SAME_STEP_S 0.2

typedef enum { CONT_NEUTRAL, CONT_YES, CONT_BREAK } cont_t;

/* rec_start_breaks = 0 when r is compared with the run a REC START flag already opened: a
 * camera that holds the flag over several frames marks one start, at its first frame. */
static cont_t classify(const marvin_scene_state_t *base, const marvin_scene_record_t *r,
                        const marvin_scene_config_t *cfg, int rec_start_breaks)
{
    if (rec_start_breaks && r->rec_start_valid && r->rec_start)
        return CONT_BREAK;

    cont_t tc_result = CONT_NEUTRAL;
    int in_step = 0;            /* timecode and camera clock went on by the same time since the last timecode */
    if (base->tc_valid && r->tc_valid && base->tc_source == r->tc_source) {
        int nominal_fps = (int)(cfg->fps + 0.5);
        marvin_scene_state_t rs;
        state_from_record(&rs, r);
        long a = tc_frame_count(base, nominal_fps);
        long b = tc_frame_count(&rs, nominal_fps);
        long delta = b - a;
        long day = frames_per_day(nominal_fps, base->tc_drop_frame);
        if (delta < -day / 2)
            delta += day; /* midnight wrap: forward, not backward */
        long jump_frames = (long)(cfg->tc_jump_seconds * cfg->fps + 0.5);
        /* the frames fed since base's timecode may have moved it on: HDV has one per GOP, the frames of a DV dropout have none
         * to go by */
        long since = r->frame_index - base->tc_index - 1;
        if (since > 0)
            jump_frames += since;
        /* as far on as the camera's clock, though more than the pictures fed: a dropout lost the others */
        in_step = base->tc_ts_valid && r->ts_valid && cfg->fps > 0 && delta > 0 &&
                  fabs(marvin_scene_ts_seconds(base->tc_ts, r->ts) - delta / cfg->fps) <= SAME_STEP_S;
        if (delta < 0)
            tc_result = CONT_BREAK;
        else if (in_step)
            tc_result = CONT_YES;
        else if (delta > jump_frames)
            tc_result = CONT_BREAK;
        else
            tc_result = CONT_YES;
    }

    cont_t date_result = CONT_NEUTRAL;
    if (base->date_valid && base->time_valid && r->date_valid && r->time_valid) {
        marvin_scene_state_t rs;
        state_from_record(&rs, r);
        /* against the time since the base's date: by the camera clock where both have it (pictures a dropout
         * lost are not counted, and with the whole seconds of the recording time they add up to a false break),
         * else the time the frames fed since took: a stretch without a usable date pack moves it on by them */
        double gap = datetime_seconds(&rs) - datetime_seconds(base);
        if (base->date_ts_valid && r->ts_valid)
            gap -= marvin_scene_ts_seconds(base->date_ts, r->ts);
        else if (cfg->fps > 0 && r->frame_index > base->date_index)
            gap -= (r->frame_index - base->date_index) / cfg->fps;
        if (fabs(gap) > cfg->date_gap_seconds)
            date_result = CONT_BREAK;
        else
            date_result = CONT_YES;
    }

    /* the camera clock: where the pictures fed since put it, within tc_jump_seconds either way, or as far on as
     * the timecode (a dropout that lost pictures moves both on by them, the pictures counted do not) */
    cont_t ts_result = CONT_NEUTRAL;
    if (base->ts_valid && r->ts_valid && cfg->fps > 0) {
        const double ahead = marvin_scene_ts_seconds(base->ts, r->ts) - (r->frame_index - base->ts_index) / cfg->fps;
        if (!in_step && fabs(ahead) > cfg->tc_jump_seconds)
            ts_result = CONT_BREAK;
        else
            ts_result = CONT_YES;
    }

    if (tc_result == CONT_BREAK || date_result == CONT_BREAK || ts_result == CONT_BREAK)
        return CONT_BREAK;
    if (tc_result == CONT_YES || date_result == CONT_YES || ts_result == CONT_YES)
        return CONT_YES;
    return CONT_NEUTRAL;
}

int marvin_scene_feed(marvin_scene_detector_t *d, const marvin_scene_record_t *r, long *cut_frame_index)
{
    if (!d->has_baseline) {
        state_from_record(&d->baseline, r);
        d->has_baseline = 1;
        return 0;
    }

    if (!d->pending_active) {
        cont_t c = classify(&d->baseline, r, &d->cfg, 1);
        if (c != CONT_BREAK) {
            state_advance(&d->baseline, r);
            return 0;
        }
        /* Possible break: open a pending run. */
        d->pending_active = 1;
        d->pending_start_index = r->frame_index;
        d->pending_saved_baseline = d->baseline;
        state_from_record(&d->pending_candidate, r);
        d->pending_run_length = 1;
        if (d->pending_run_length >= d->cfg.debounce_frames) {
            /* debounce_frames == 1: confirm immediately. */
            d->baseline = d->pending_candidate;
            d->pending_active = 0;
            if (cut_frame_index)
                *cut_frame_index = d->pending_start_index;
            return 1;
        }
        return 0;
    }

    /* A pending run is open: does this frame continue it? */
    cont_t continues_candidate = classify(&d->pending_candidate, r, &d->cfg, 0);
    if (continues_candidate == CONT_BREAK) {
        /* Doesn't continue the candidate. Does it go back to the old
         * baseline instead (the anomaly was a transient glitch)? */
        cont_t continues_old = classify(&d->pending_saved_baseline, r, &d->cfg, 1);
        if (continues_old != CONT_BREAK) {
            d->baseline = d->pending_saved_baseline;
            state_advance(&d->baseline, r);
            d->pending_active = 0;
            return 0;
        }
        /* Neither: a fresh, different anomaly starts its own run. The
         * original confirmed baseline (saved_baseline) is unaffected. */
        d->pending_start_index = r->frame_index;
        state_from_record(&d->pending_candidate, r);
        d->pending_run_length = 1;
        return 0;
    }

    if (continues_candidate == CONT_YES)
        state_advance(&d->pending_candidate, r);
    /* CONT_NEUTRAL: frame has no comparable data; leave the candidate and
     * run length untouched, it's neither confirming nor breaking. */
    if (continues_candidate != CONT_NEUTRAL)
        d->pending_run_length++;

    if (d->pending_run_length >= d->cfg.debounce_frames) {
        d->baseline = d->pending_candidate;
        d->pending_active = 0;
        if (cut_frame_index)
            *cut_frame_index = d->pending_start_index;
        return 1;
    }
    return 0;
}
