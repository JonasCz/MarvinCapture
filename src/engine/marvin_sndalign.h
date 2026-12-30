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
 * Sound of a slow re-read for a file at normal speed (marvin_retry.c). A deck that slows the sound down sends
 * it late against the picture, each channel by its own time (Sony, 700-USB: left 2881 and right 1921
 * samples, up to 4486 / 3526 seen; another each time slow play starts). dv_slow.h gives the tape's own
 * samples, so the undamaged sound of the first read is found in them again, sample for sample: that is the delay.
 * Hardware-free, no state.
 */

#ifndef MARVIN_SNDALIGN_H
#define MARVIN_SNDALIGN_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_SND_AUDIO_BLOCKS 108  /* audio blocks of a PAL frame (NTSC 90) */

/* A DV frame's sound: as its AAUX SOURCE pack says. */
typedef struct {
    int rate, bits, four;   /* 48000 / 44100 / 32000; 16 or 12; 1: 4 channels (12 bit) */
    int n;                  /* samples per channel */
} marvin_snd_layout_t;

/* 1, or 0 if the frame has no usable pack (out is zeroed). */
int marvin_snd_layout(const uint8_t *frame, size_t len, marvin_snd_layout_t *out);
/* The same kind of sound (whatever the sample count). */
int marvin_snd_same_kind(const marvin_snd_layout_t *a, const marvin_snd_layout_t *b);

/* The audio blocks fall into two groups, the first and the second half of the DIF sequences: 16 bit: a
 * channel each; 12 bit: a pair of channels each (the second one unused with 2 channels). The channels (0 left, 1 right,
 * 2, 3) of a group; returns how many. */
int marvin_snd_group_channels(const marvin_snd_layout_t *l, int group, int ch[2]);

/* The error code into every audio block; the rest stays. */
void marvin_snd_mute(uint8_t *frame, size_t len);

/* The first 8 bytes (ID, AAUX pack) of every audio block, in order. */
void marvin_snd_headers(const uint8_t *frame, size_t len, uint8_t hdr[MARVIN_SND_AUDIO_BLOCKS][8]);

/* Where the n samples of ref are in slow: *at, the index of the first. Looked for from `from` to `to`,
 * using only slow[lo] .. slow[hi - 1]. A match has at most 5 % other samples, and no second place may have
 * more than half of them the same: silence, a constant value or a tone that repeats is no match. */
typedef enum { MARVIN_SND_MATCH = 0, MARVIN_SND_NONE, MARVIN_SND_AMBIGUOUS } marvin_snd_match_t;
marvin_snd_match_t marvin_snd_match(const int16_t *ref, int n, const int16_t *slow, int lo, int hi, int from, int to,
                                    int *at);

/* Writes n samples of the group's channels (a, b as marvin_snd_group_channels() orders them; b NULL for one
 * channel; both NULL: zeros) into the frame's audio blocks of the group. The other group's samples stay. The
 * frame's AAUX packs stay but for the sample count; a block that is missing (wrong ID) gets its header from hdr, and so do
 * all blocks that are there of a frame without a usable pack. hdr may be NULL. 0, or -1 with the frame unchanged. */
int marvin_snd_put(uint8_t *frame, size_t len, int group, const uint8_t (*hdr)[8], const int16_t *a,
                   const int16_t *b, int n);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_SNDALIGN_H */
