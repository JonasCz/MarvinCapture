/* marvindecode: the software video decoder for raw analog capture (decode/ycdecode, Rust).
 * MarvinCapture loads it at run time (src/engine/marvin_swdec.c); this header is the C ABI.
 * Keep in step with src/lib.rs; MCD_ABI_VERSION changes with any struct or function. */

#ifndef MARVINDECODE_H
#define MARVINDECODE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MCD_ABI_VERSION 6u   /* 3: NTSC (standard 1), MCD_SEP_2D; 4: mcd_wait; 5: NTSC 4.43, PAL-60, MCD_AUTO_COLOUR;
                                6: MCD_FULL_FRAME */

/* 1u: was MCD_NO_TBC (lines cut at the flywheel's prediction); removed, ignored: every line is measured */
#define MCD_NO_DELAY_LINE 2u   /* no PAL delay line */
#define MCD_FORCE_COLOUR  4u   /* no colour killer */
#define MCD_SEP_1D        8u   /* composite: 1-D band-pass Y/C separation, not Transform PAL */
#define MCD_SEP_2D       16u   /* composite: no 3-D (frame) comb on still pictures (Transform PAL 2-D only) */
#define MCD_BFF          32u   /* frames start with the bottom field (else the top one) */
#define MCD_AUTO_COLOUR  64u   /* 525 lines: find the colour system (NTSC-M, NTSC 4.43, PAL-60) from the signal, also
                                  while running; `standard` is what it starts with */
#define MCD_FULL_FRAME  128u   /* whole frames: the picture as without it at column MCD_FULL_X, row MCD_FULL_Y_*, the
                                  horizontal blanking left of it, the vertical interval above and below, both the raw
                                  signal as luma, no colour (the picture's contrast and brightness). At mcd_create
                                  only: mcd_set_config leaves it as it is */
#define MCD_FULL_WIDTH      864
#define MCD_FULL_HEIGHT_625 628   /* row 0 and the last two have no line: black */
#define MCD_FULL_HEIGHT_525 528   /* the last three */
#define MCD_FULL_X          144
#define MCD_FULL_Y_625       46
#define MCD_FULL_Y_525       38

typedef struct {
    uint32_t size;          /* sizeof(mcd_config_t) */
    int standard;           /* 0 PAL, 1 NTSC-M (7.5 IRE setup; 720 x 480 frames, field 1 = odd rows first),
                               2 NTSC 4.43 (as 1, PAL's colour carrier), 3 PAL-60 (525 lines, PAL colour and levels) */
    int input;              /* 0 composite (one byte a sample, araw's decimated records), 1 S-Video */
    int y_phase;            /* -1 find it from the sync tips, 0 / 1 the byte of each pair with Y */
    float chroma_delay;     /* C against Y, samples */
    float h_offset;         /* picture position, samples (positive: moves left) */
    float saturation, contrast, brightness;  /* 1, 1, 0 = nominal; brightness in output codes */
    uint32_t flags;         /* MCD_* */
} mcd_config_t;

#define MCD_FRAME_REPEATED  1u   /* a stand-in on the frame grid (the source gave none) */
#define MCD_FRAME_NO_HLOCK  2u
#define MCD_FRAME_NO_VLOCK  4u   /* a field had no vertical sync of its own: placed by the field
                                    counter (coasted through a damaged or missing sync): a picture */
#define MCD_FRAME_NO_COLOUR 8u
#define MCD_FRAME_UNLOCKED 16u   /* not locked to the source's sync for (part of) the frame: noise,
                                    a tape's blank stretch, the first fields after sync came back
                                    (their timing not found yet): not a usable picture */
#define MCD_FRAME_PARTIAL  32u   /* some rows not renewed (the field timing moved): see stale */

typedef struct {
    uint32_t size;
    int width, height;      /* 720 x 576 (PAL), 720 x 480 (NTSC); MCD_FULL_FRAME: MCD_FULL_* */
    uint32_t flags;         /* MCD_FRAME_* */
    const uint8_t *yuyv;    /* width * 2 bytes a row, both fields woven (the top field
                               first in time, with MCD_BFF the bottom one);
                               valid until the next call on this decoder */
    uint64_t pair_pos;      /* sample-pair counter where the frame starts */
    uint64_t index;         /* frame number, the repeats that fill gaps included */
    const uint8_t *stale;   /* height bytes, nonzero = the row shows the frame before (not renewed);
                               valid as yuyv */
} mcd_frame_t;

typedef struct {
    uint32_t size;
    int y_phase;            /* -1 not known yet */
    int h_locked, v_locked, colour;
    int gain_step_db10;     /* front-end gain change the decoder asks for (0 none); cleared once read */
    int peak_now;           /* peak luma of the last second, ADC codes; 0 = not measured yet */
    int peak_recent;        /* the highest of the last 5 minutes, at the gain set now; 0 = none */
    uint64_t pairs_in, lines, lines_coasted, frames_out, frames_repeated, frames_dropped;
    uint64_t fields_coasted, fields_unlocked, frames_unlocked, frames_partial;
    uint64_t vsync_rejected;   /* vertical syncs off the field counter not believed (one field's) */
    float sync_tip, blanking, burst;   /* ADC codes */
    float jitter_rms;       /* line jiggle the TBC removed, samples RMS (since the last call) */
    float line_period;      /* samples */
    float tip_clip, white_clip;        /* fractions clipped at the ADC's ends, last second */
    int standard;           /* as mcd_config_t's: the one decoded now (MCD_AUTO_COLOUR: the one found) */
} mcd_status_t;

typedef struct mcd_decoder mcd_decoder_t;

uint32_t mcd_abi_version(void);
const char *mcd_cpu_level(void);                      /* "x86-64-v3", "x86-64-v2", "aarch64" */
int mcd_config_defaults(mcd_config_t *cfg);           /* cfg->size set first */
mcd_decoder_t *mcd_create(const mcd_config_t *cfg);
void mcd_destroy(mcd_decoder_t *d);
int mcd_set_config(mcd_decoder_t *d, const mcd_config_t *cfg); /* picture options while running */
/* Raw bytes; returns the frames ready, or -1. Lines are rendered on worker threads (the cores but
 * one, at most 8; env MARVINDECODE_THREADS), so a frame is ready up to about a frame after the
 * input that completes it; len 0 waits for everything pushed so far (end of a stream).
 * mcd_destroy stops the threads. */
int mcd_push(mcd_decoder_t *d, const uint8_t *data, size_t len);
int mcd_pull_frame(mcd_decoder_t *d, mcd_frame_t *out);         /* 1 got one, 0 none */
/* Waits for the oldest piece of work on the rendering threads (a composite field, or S-Video
 * lines) and takes the frames it finishes: 1 = waited for one (pull again), 0 = none in flight
 * (every frame the input so far completes is out), -1 error. For a caller whose frame slot is
 * due: without it a frame comes out up to the threads' queue later than its input (composite:
 * a field per piece, up to ~13 frames with 8 threads), which input pushed faster than real time
 * (a replay, the backlog after a host stall) reaches. Hands out no partial work (unlike len 0). */
int mcd_wait(mcd_decoder_t *d);
int mcd_get_status(mcd_decoder_t *d, mcd_status_t *out);
void mcd_gain_changed(mcd_decoder_t *d);
double mcd_benchmark(double seconds);                 /* speed in multiples of real time, threads as mcd_create */

#ifdef __cplusplus
}
#endif

#endif
