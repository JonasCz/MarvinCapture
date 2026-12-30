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

/*
 * An HDV transport stream with its damaged parts replaced, everything else as it came: the output
 * stage of the format "HDV transport stream, damaged frames re-encoded" (MARVIN_FMT_HDV_TS_REPAIR).
 *
 * The raw packets go in as they arrive (hdv_tsfix_push()). sink_hdvmux.c, which checks every GOP by
 * decoding it, then says for each stretch of them, in order, whether its pictures stay
 * (hdv_tsfix_pass()) or are replaced by others (hdv_tsfix_replace()). What comes out:
 *
 *   video   the packets as they came, or the new pictures in their place, on the same PID and the
 *           camera's own clock.
 *   audio   a PES that is damaged is taken out; where that (or a loss) leaves a hole, silence, or
 *           the whole frames in front of the damage. Audio that is whole is never touched. For this
 *           a stretch behind a hole is held back until whole audio comes again.
 *   others  (PAT, PMT, PCR, AUX-A, AUX-V, ...) as they came; one flagged as damaged is taken out.
 *   continuity counters go on by one per PID across what was lost, taken out or put in.
 *
 * A stream without damage comes out byte for byte.
 *
 * hdv_tsfix_push() may be called from another thread than the rest. Pure (no FFmpeg).
 */

#ifndef HDV_TSFIX_H
#define HDV_TSFIX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct hdv_tsfix hdv_tsfix_t;

typedef struct {
    /* whole TS packets for the file; 0, or -1: it failed (nothing is written any more) */
    int (*write)(void *user, const uint8_t *ts, size_t len);
    /* n frames of silence were put in from this time on (90 kHz, 33 bits). May be NULL. */
    void (*silenced)(void *user, int64_t pts, int n, int sample_rate);
    void *user;
} hdv_tsfix_cb_t;

/* A picture to put in: its elementary stream data (headers included), and its times on the camera
 * clock (90 kHz, taken mod 2^33). */
typedef struct {
    const uint8_t *data;
    size_t len;
    int64_t pts, dts;
} hdv_tsfix_au_t;

hdv_tsfix_t *hdv_tsfix_create(const hdv_tsfix_cb_t *cb);
void hdv_tsfix_free(hdv_tsfix_t *t);

/* Packets as they arrive. 0, -1 out of memory. */
int hdv_tsfix_push(hdv_tsfix_t *t, const uint8_t *ts, size_t len);
/* Bytes pushed and not written yet. */
size_t hdv_tsfix_queued(hdv_tsfix_t *t);

/* One MP2 frame of silence with the parameters of the stream's audio (copied); without it a hole
 * in the audio stays one. */
int hdv_tsfix_silence(hdv_tsfix_t *t, const uint8_t *frame, size_t len);

/* The packets up to `end` (counted from 0 as pushed) as they came. */
int hdv_tsfix_pass(hdv_tsfix_t *t, int64_t end, int vpid, int apid);
/* The same without their video, null packets in its place: what comes before the first GOP that can be
 * decoded (a deck that goes from pause to play begins with a cut off picture). */
int hdv_tsfix_skip(hdv_tsfix_t *t, int64_t end, int vpid, int apid);
/* The packets up to `end` with their video replaced by au[0..n) (n = 0: taken out). */
int hdv_tsfix_replace(hdv_tsfix_t *t, int64_t end, int vpid, int apid, const hdv_tsfix_au_t *au, int n);
/* The camera clock jumps at the packets that come next (another recording): a hole in the audio
 * open there is not filled. */
void hdv_tsfix_jump(hdv_tsfix_t *t);
/* Everything pushed is passed on: what is still held goes out. */
int hdv_tsfix_finish(hdv_tsfix_t *t);

#ifdef __cplusplus
}
#endif

#endif /* HDV_TSFIX_H */
