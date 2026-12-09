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
 * Black picture and no sound counts as "no signal" (DV only).
 *
 * Some cameras and decks send DV frames with a black picture and silent audio
 * where the tape has nothing on it (or a recording with the lens cap on): a
 * steady stream of valid frames that would otherwise be captured into a file,
 * shown with a timecode and keep the no-signal stop from ever running. The
 * session treats such frames as if no data arrived at all: they are not
 * written, the preview shows its no-signal screen, the timecode is cleared,
 * the no-signal timeout (idle_stop_minutes) runs, and the retry engine sees
 * the signal end there (no re-reads of black tape).
 *
 * dv_blank_check() decides for one frame, from the compressed data alone
 * (no decode): every luma block's DC coefficient at black level, every chroma
 * DC neutral, and the audio peak (pair 1, dv_audio.h) below -50 dBFS. In DV
 * the DC of an 8x8 block is 2 * (mean - 128), so Y <= 32 is DC <= -192.
 *
 * dv_blank_gate_t: a fade to black with a quiet moment inside a recording
 * must not lose frames. Black+silent frames are held (copied) until
 * DV_BLANK_CONFIRM_FRAMES of them in a row confirm the stretch; a frame that
 * is not black+silent before that lets them go on first, in order. Once
 * confirmed, black+silent frames are dropped until one is not. The hold
 * (0.4 s at PAL) is kept below the session's 1 s "signal" window and the
 * retry engine's 0.5 s gap test, so it adds no false "signal lost".
 *
 * Pure module (no locks, no I/O): the session calls it from the thread that
 * delivers its units.
 */

#ifndef DV_BLANK_H
#define DV_BLANK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DV_BLANK_LUMA_DC_MAX   (-192) /* Y block mean <= 32 */
#define DV_BLANK_CHROMA_DC_MAX 16     /* |Cb/Cr block mean - 128| <= 8 */
#define DV_BLANK_AUDIO_PEAK    103    /* |sample| <= 103: below -50 dBFS */
#define DV_BLANK_CONFIRM_FRAMES 10    /* 0.4 s PAL, 0.33 s NTSC */

typedef struct {
    int video_blocks;   /* video DIF blocks looked at (missing / zero-padded ones are skipped) */
    int luma_dc_max;    /* the brightest luma block's DC */
    int chroma_dc_max;  /* the largest |chroma DC| */
    int audio_peak;     /* the largest |sample| of pair 1; 0 with no audio */
    int black;          /* the picture is black */
    int silent;         /* the sound is silent (or there is none) */
} dv_blank_info_t;

/* One DV frame (10 or 12 whole DIF sequences, as dv_subcode_parse_frame()).
 * Returns 1 for black and silent, 0 otherwise (also for a malformed buffer).
 * info may be NULL. */
int dv_blank_check(const uint8_t *frame, size_t len, dv_blank_info_t *info);

/* The picture part alone; audio_peak is the caller's (|sample| max, < 0 = none). */
int dv_blank_check_video(const uint8_t *frame, size_t len, int audio_peak, dv_blank_info_t *info);

/* Lets one held frame go on (in arrival order). */
typedef void (*dv_blank_pass_fn)(void *user, const uint8_t *data, size_t len);

typedef struct {
    uint8_t *buf[DV_BLANK_CONFIRM_FRAMES];
    size_t cap[DV_BLANK_CONFIRM_FRAMES];
    size_t len[DV_BLANK_CONFIRM_FRAMES];
    int held;           /* frames held, waiting for the confirmation */
    int blank;          /* confirmed: black+silent frames are dropped */
} dv_blank_gate_t;

typedef enum {
    DV_BLANK_GO,        /* process this frame (held ones, if any, went first) */
    DV_BLANK_BACK,      /* the same, and it ends a confirmed stretch (the signal is back) */
    DV_BLANK_HELD,      /* held: wait for more */
    DV_BLANK_ENTERED,   /* the stretch is confirmed: this and the held frames are dropped */
    DV_BLANK_DROPPED    /* in a confirmed stretch: dropped */
} dv_blank_verdict_t;

void dv_blank_gate_init(dv_blank_gate_t *g);
void dv_blank_gate_free(dv_blank_gate_t *g);

/* One frame and whether it is black+silent (dv_blank_check()). pass gets the held
 * frames that go on before this one. A frame that cannot be held (no memory) goes on. */
dv_blank_verdict_t dv_blank_gate_feed(dv_blank_gate_t *g, const uint8_t *data, size_t len,
                                      int is_blank, dv_blank_pass_fn pass, void *user);

/* Lets the held frames go on (a frame of another kind follows: HDV). */
void dv_blank_gate_flush(dv_blank_gate_t *g, dv_blank_pass_fn pass, void *user);

/* The stream starts over (rewind, a capture's end): the held frames are dropped and
 * the next frame starts unconfirmed. */
void dv_blank_gate_reset(dv_blank_gate_t *g);

#ifdef __cplusplus
}
#endif

#endif /* DV_BLANK_H */
