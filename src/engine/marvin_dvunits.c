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

#include "marvin_dvunits.h"
#include "hdv_aux.h"

#include <stdlib.h>
#include <string.h>

struct marvin_dvunits {
    marvin_dvunits_out_t out;
    marvin_dvrec_t *rec;
    marvin_dvunits_fmt_t fmt;
    int mute;          /* discard: no callback at all */
    int join;          /* the next frame is the first since a (re)start: dropped if partial */
    int finishing;     /* finish: a partial frame is dropped */
    /* HDV */
    hdv_pid_map_t map;
    uint8_t *pic;
    size_t pic_len, pic_cap;
    int pic_is_video;
    int pic_over;      /* the picture in progress grew past MARVIN_DVUNITS_PIC_MAX: dropping to the next start */
    int cand_pid, cand_gops;   /* GOP starts on another video PID in a row */
    marvin_dvunits_stats_t st;
};

static void map_reset(hdv_pid_map_t *m)
{
    memset(m, 0, sizeof(*m));
    m->pmt_pid = -1;
    m->video_pid = -1;
    m->aux_pid = -1;
    m->audio_pid = -1;
}

static void hdv_reset(marvin_dvunits_t *u)
{
    map_reset(&u->map);
    u->pic_len = 0;
    u->pic_is_video = 0;
    u->pic_over = 0;
    u->cand_pid = -1;
    u->cand_gops = 0;
}

static int put(marvin_dvunits_t *u, const uint8_t *d, size_t n)
{
    if (!u->out.write)
        return 0;
    int rc = u->out.write(d, n, u->out.user);
    if (rc)
        u->st.write_errors++;
    return rc;
}

/* --- DV ------------------------------------------------------------------------------------------ */

static void on_frame(void *user, const uint8_t *frame, unsigned len, unsigned missing, unsigned flags)
{
    marvin_dvunits_t *u = user;
    if (u->mute)
        return;
    int partial = missing != 0 || (flags & MARVIN_DVREC_FRAME_PARTIAL);
    int join = u->join;
    u->join = 0;
    if (partial && (join || u->finishing)) {
        u->st.dv_dropped_partial++;   /* joined in the middle of it / half a frame at the end */
        return;
    }
    if (u->fmt != MARVIN_DVUNITS_FMT_DV) {
        if (u->fmt != MARVIN_DVUNITS_FMT_UNKNOWN)
            u->st.format_switches++;
        u->fmt = MARVIN_DVUNITS_FMT_DV;
    }
    u->st.dv_frames++;
    u->st.dv_partial += partial != 0;
    put(u, frame, len);
    if (u->out.on_unit)
        u->out.on_unit(MARVIN_DVUNITS_FMT_DV, frame, len, u->out.user);
}

/* --- HDV ----------------------------------------------------------------------------------------- */

static void emit_picture(marvin_dvunits_t *u)
{
    if (u->pic_len == 0 || u->pic_over) {
        u->pic_len = 0;
        return;
    }
    if (u->pic_is_video)
        u->st.hdv_pictures++;
    else
        u->st.hdv_aux_units++;
    put(u, u->pic, u->pic_len);
    if (u->pic_is_video && u->out.on_unit)
        u->out.on_unit(MARVIN_DVUNITS_FMT_HDV, u->pic, u->pic_len, u->out.user);
    u->pic_len = 0;
}

static void drop_picture(marvin_dvunits_t *u)
{
    if (u->pic_len && u->pic_is_video)
        u->st.hdv_dropped++;
    u->pic_len = 0;
    u->pic_over = 0;
}

/* A PES start on pid whose payload holds an MPEG-2 sequence header (00 00 01 B3): a GOP start. */
static int gop_start(const uint8_t *ts)
{
    unsigned o = 4;
    if (ts[3] & 0x20)
        o += 1u + ts[4];
    if (!(ts[3] & 0x10) || o + 9 >= HDV_TS_PACKET_SIZE)
        return 0;
    const uint8_t *p = ts + o;
    if (p[0] != 0 || p[1] != 0 || p[2] != 1 || (p[3] & 0xf0) != 0xe0)
        return 0;
    for (unsigned k = o + 9; k + 4 <= HDV_TS_PACKET_SIZE; k++)
        if (ts[k] == 0 && ts[k + 1] == 0 && ts[k + 2] == 1 && ts[k + 3] == 0xb3)
            return 1;
    return 0;
}

static void on_ts(void *user, const uint8_t *ts, uint32_t sph)
{
    marvin_dvunits_t *u = user;
    (void)sph;
    if (u->mute)
        return;
    if (u->fmt != MARVIN_DVUNITS_FMT_HDV) {
        if (u->fmt != MARVIN_DVUNITS_FMT_UNKNOWN)
            u->st.format_switches++;
        u->fmt = MARVIN_DVUNITS_FMT_HDV;
        hdv_reset(u);
    }
    if (ts[0] != HDV_TS_SYNC_BYTE)
        return;
    hdv_scan_pat_pmt(ts, 1, &u->map);
    int pid = ((ts[1] & 0x1f) << 8) | ts[2];
    int pusi = (ts[1] & 0x40) != 0;
    /* pictures moving to another video PID: two GOP starts there with no picture of ours between */
    if (pusi && u->map.video_pid > 0 && pid != u->map.video_pid && pid > 0x1f && gop_start(ts)) {
        if (pid != u->cand_pid) {
            u->cand_pid = pid;
            u->cand_gops = 0;
        }
        if (++u->cand_gops >= 2) {
            drop_picture(u);             /* it ran on into the new PID */
            u->map.video_pid = pid;
            u->st.hdv_pid_switches++;
            u->cand_pid = -1;
            u->cand_gops = 0;
        }
    }
    int is_video_start = pusi && u->map.video_pid > 0 && pid == u->map.video_pid;
    if (is_video_start) {
        u->cand_gops = 0;
        emit_picture(u);
        u->pic_over = 0;
    }
    if (u->pic_len == 0)
        u->pic_is_video = is_video_start;
    if (u->pic_over)
        return;
    if (u->pic_len + HDV_TS_PACKET_SIZE > MARVIN_DVUNITS_PIC_MAX) {
        drop_picture(u);
        u->pic_over = 1;
        return;
    }
    if (u->pic_len + HDV_TS_PACKET_SIZE > u->pic_cap) {
        size_t cap = u->pic_cap ? u->pic_cap * 2 : 256 * 1024;
        uint8_t *g = realloc(u->pic, cap);
        if (!g) {
            drop_picture(u);
            u->pic_over = 1;
            return;
        }
        u->pic = g;
        u->pic_cap = cap;
    }
    memcpy(u->pic + u->pic_len, ts, HDV_TS_PACKET_SIZE);
    u->pic_len += HDV_TS_PACKET_SIZE;
}

/* --- events -------------------------------------------------------------------------------------- */

static void on_event(void *user, const marvin_dvrec_event_t *ev)
{
    marvin_dvunits_t *u = user;
    if (u->mute)
        return;
    if (ev->kind == MARVIN_DVREC_EV_FORMAT) {
        if (ev->cip.fmt != MARVIN_DVREC_FMT_MPEG2TS && u->fmt == MARVIN_DVUNITS_FMT_HDV) {
            drop_picture(u);            /* HDV -> DV: the picture in progress is not whole */
            u->join = 1;
        }
        return;
    }
    if (ev->kind == MARVIN_DVREC_EV_DBC_BREAK && u->out.on_loss) {
        unsigned long blocks = ev->resolved ? (unsigned long)ev->packets_lost : ev->blocks_lost;
        unsigned long frames = ev->resolved ? ev->frames_lost : 0;
        u->out.on_loss(blocks, frames, u->out.user);
    }
}

/* --- API ----------------------------------------------------------------------------------------- */

marvin_dvunits_t *marvin_dvunits_new(const marvin_dvunits_out_t *out)
{
    marvin_dvunits_t *u = calloc(1, sizeof(*u));
    if (!u)
        return NULL;
    if (out)
        u->out = *out;
    marvin_dvrec_config_t c;
    memset(&c, 0, sizeof(c));
    c.on_frame = on_frame;
    c.on_ts = on_ts;
    c.on_event = on_event;
    c.user = u;
    if (!(u->rec = marvin_dvrec_new(&c))) {
        free(u);
        return NULL;
    }
    hdv_reset(u);
    u->join = 1;
    return u;
}

void marvin_dvunits_free(marvin_dvunits_t *u)
{
    if (!u)
        return;
    marvin_dvrec_free(u->rec);
    free(u->pic);
    free(u);
}

void marvin_dvunits_record(marvin_dvunits_t *u, unsigned stream, unsigned rtype, const uint8_t *payload, unsigned len)
{
    if (stream == MARVIN_DVREC_STREAM)
        marvin_dvrec_record(u->rec, rtype, payload, len);
}

void marvin_dvunits_on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *payload, unsigned len)
{
    marvin_dvunits_record(user, stream, rtype, payload, len);
}

void marvin_dvunits_usb_loss(marvin_dvunits_t *u)
{
    u->st.usb_losses++;
    marvin_dvrec_loss(u->rec);
}

void marvin_dvunits_ir_restart(marvin_dvunits_t *u)
{
    u->finishing = 1;
    marvin_dvrec_reset(u->rec);  /* the open frame closes: dropped if partial */
    u->finishing = 0;
    drop_picture(u);
    u->join = 1;
}

void marvin_dvunits_finish(marvin_dvunits_t *u)
{
    u->finishing = 1;
    marvin_dvrec_flush(u->rec);
    u->finishing = 0;
    drop_picture(u);
}

void marvin_dvunits_restart(marvin_dvunits_t *u)
{
    marvin_dvunits_finish(u);
    u->mute = 1;
    marvin_dvrec_reset(u->rec);
    u->mute = 0;
    hdv_reset(u);
    u->fmt = MARVIN_DVUNITS_FMT_UNKNOWN;
    u->join = 1;
}

void marvin_dvunits_discard(marvin_dvunits_t *u)
{
    u->mute = 1;
    marvin_dvrec_reset(u->rec);
    u->mute = 0;
    hdv_reset(u);
    u->fmt = MARVIN_DVUNITS_FMT_UNKNOWN;
    u->join = 1;
}

marvin_dvunits_fmt_t marvin_dvunits_format(const marvin_dvunits_t *u)
{
    return u->fmt;
}

const marvin_dvunits_stats_t *marvin_dvunits_stats(const marvin_dvunits_t *u)
{
    return &u->st;
}

const marvin_dvrec_stats_t *marvin_dvunits_rec_stats(const marvin_dvunits_t *u)
{
    return marvin_dvrec_stats(u->rec);
}
