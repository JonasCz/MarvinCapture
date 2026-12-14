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
 * Analog playout ("render"): uncompressed video and PCM audio from the host
 * to the composite / S-video and line outputs of the models that have a video
 * encoder (700-USB, 710-USB, MovieBox Deluxe; not the 500/510-USB).
 *
 * Render is a third FPGA design (firmware/fpga-render.bin) with alt setting 2:
 *
 *   EP 0x02 bulk OUT   one transfer per frame: ff 00 <counter u16 LE>, the
 *                      picture YUYV field by field, aa 55 aa 55
 *   EP 0x06 bulk OUT   raw 16-bit stereo PCM, no header
 *
 * Over the config channel: the FPGA's block at I2C 0xf0 (format, run bits,
 * the AC'97 bridge, as for capture) and the ADV7179 encoder at 0x54. The
 * device paces both pipes (it accepts a frame per frame period). See
 * docs/playout-analog.md and docs/handoff/analog-playout-re.md.
 */

#ifndef PINNACLE_RENDER_H
#define PINNACLE_RENDER_H

#include "pinnacle_analog.h"
#include "pinnacle_device.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PINNACLE_ALT_SETTING_RENDER 2
#define PINNACLE_EP_RENDER_VIDEO 0x02
#define PINNACLE_EP_RENDER_AUDIO 0x06
#define PINNACLE_ENCODER_ADDR 0x54
#define PINNACLE_RENDER_FRAME_OVERHEAD 8   /* 4-byte header + 4-byte trailer */

/* 1 if the model (USB PID under 0x2304) has the encoder and the vendor gives it render pins. */
int pinnacle_render_supported(uint16_t pid);

/* What the encoder's three DACs drive. The 700-USB has a composite and an S-video socket:
 * BOTH is the vendor's (and our) default. The others exist on the chip; the sockets then carry
 * what Table 13 of the datasheet says (RGB / YPbPr on B and C, i.e. the S-video pins). */
typedef enum {
    PINNACLE_RENDER_OUT_BOTH = 0,     /* DAC A = Y, B = CVBS, C = C: composite and S-video */
    PINNACLE_RENDER_OUT_COMPOSITE,    /* CVBS only, the Y/C DACs powered down */
    PINNACLE_RENDER_OUT_SVIDEO,       /* Y/C only, the CVBS DAC powered down */
    PINNACLE_RENDER_OUT_RGB,          /* CVBS / B / R (MR40) */
    PINNACLE_RENDER_OUT_YPBPR,        /* Y / Pb / Pr */
} pinnacle_render_output_t;

typedef struct {
    pinnacle_std_t standard;  /* PAL, NTSC, NTSC_J, PAL_M, PAL_N, PAL_60, NTSC_443; not SECAM */
    unsigned width, height;   /* of the frames sent: 720/704/480/360/352 x 576/480 (or 288/240,
                               * one field shown twice) */
    int half_width;           /* USB bandwidth saving: width (720 or 704) is the picture the source
                               * gives; every second pixel is dropped before sending, so the FPGA
                               * gets 360 (352) wide lines (half the USB data rate) and scales them
                               * back up to the full line */
    int bottom_field_first;   /* the frames' field order: 0 = top (even lines) first, PAL DV style 1 */
    int progressive;          /* encoder non-interlaced mode (MR10): 288p / 240p, one field */
    pinnacle_render_output_t output;
    int pedestal;             /* 7.5 IRE setup (MR44): -1 = the standard's (NTSC-M, PAL-N on) */
    int luma_filter;          /* MR0 bits 4:2: -1 = the standard's low-pass, 0 LP NTSC, 1 LP PAL,
                               * 2 notch NTSC, 3 notch PAL, 4 extended (SSAF), 5 CIF, 6 QCIF */
    int chroma_filter;        /* MR0 bits 7:5: 0 1.3 MHz (default), 1 0.65, 2 1.0, 3 2.0, 5 CIF, 6 QCIF */
    int luma_delay;           /* TR0 bits 5:4: 0..3 = 0 / 74 / 148 / 222 ns */
    int colour_bars;          /* MR17: the encoder's own 75% bars instead of the picture */
    int colour_kill;          /* MR24: black and white */
    int burst_kill;           /* MR25 */
    int active_line_702;      /* MR23: 710 (NTSC) / 702 (PAL) active pixels instead of 720 */
    int black_for_zero;       /* MR37: pixel code 00 shows black */
    int active_video_filter;  /* MR45 */
    int low_power;            /* MR26: DAC current -45% */
    int sch_phase;            /* 0x0d, 0..255 (1.41 degree steps): the subcarrier phase */
    int wss;                  /* PAL wide-screen signalling, 14 bits on line 23; -1 = off */
    int cgms;                 /* NTSC CGMS-A, the 14 data bits C0..C13 (the CRC is the encoder's); -1 off */
    int mute;                 /* all DACs off (no picture, no sync) */
    int sleep;                /* MR46: encoder asleep */
    unsigned audio_rate;      /* 32000, 44100 or 48000 */
    int audio_volume;         /* AC'97 master attenuation in 1.5 dB steps, 0 (0 dB) .. 31; -1 = mute */
} pinnacle_render_config_t;

void pinnacle_render_config_defaults(pinnacle_render_config_t *cfg);

/* NULL if the configuration is usable, else what is wrong (a sentence). */
const char *pinnacle_render_config_check(const pinnacle_render_config_t *cfg);

/* The encoder's registers 0x00..0x18 for cfg (the whole image the driver writes). */
#define PINNACLE_ADV717X_REGS 0x19
void pinnacle_adv717x_regs(const pinnacle_render_config_t *cfg, uint8_t regs[PINNACLE_ADV717X_REGS]);

/* FPGA block register 0 for cfg: width code, field order, half height, 525 lines. */
uint8_t pinnacle_render_format_reg(const pinnacle_render_config_t *cfg);

/* Bytes of one EP 0x02 transfer for cfg's frame size (picture + 8; half the picture with
 * half_width). */
size_t pinnacle_render_frame_bytes(const pinnacle_render_config_t *cfg);

/* Halves one line of macropixels YUYV: from each two (Y0 U0 Y1 V0  Y2 U1 Y3 V1) keep
 * Y0 U0 Y2 V0. src holds 8 * pairs bytes, dst gets 4 * pairs. */
void pinnacle_render_halve_line(uint8_t *dst, const uint8_t *src, size_t pairs);

/* Packs one frame for EP 0x02: yuyv is width*height*2 bytes, lines top to bottom, both fields
 * woven (as captured, as FFmpeg's yuyv422). out gets pinnacle_render_frame_bytes(cfg). The
 * field the source has first goes first. For heights 288/240 the picture is one field and is
 * sent twice. With half_width every line is halved as above. */
void pinnacle_render_pack_frame(const pinnacle_render_config_t *cfg, const uint8_t *yuyv,
                                uint16_t counter, uint8_t *out);

/* Audio samples (stereo frames) that belong to video frame n of the playout at cfg's rate and
 * frame rate: 1920 per PAL frame at 48 kHz; at 29.97 fps 1601 or 1602, so that frames 0..n-1
 * hold exactly floor(n * rate * 1001 / 30000) samples. */
unsigned pinnacle_render_audio_samples(const pinnacle_render_config_t *cfg, uint64_t n);

/* --- audio clock tracking ---------------------------------------------------------------
 *
 * The device plays the video at the encoder's crystal (27 MHz) and the audio at the AC'97
 * codec's own clock; the two are not locked. The host sends each frame's audio with the frame,
 * so a codec clock a few ppm off the video makes the audio run early (fast codec) or late against
 * the picture over a long playout: on the 700-USB tested 2 to 15 ppm fast (it varies from run
 * to run), 30 ms early after an hour. Both pipes are paced by the device (a bulk transfer
 * completes once the FPGA has room for it), so what the host still has queued shows how far each
 * pipe's consumption has gone:
 *
 *   E = (audio samples of the video frames still queued) - (audio samples still queued)
 *
 * stays constant while the two clocks agree and grows by the codec's excess, in samples, as it
 * runs fast. E's time average (the queue levels step a transfer at a time, the average moves
 * smoothly) after a settling time is the reference; from then on the host adds one sample to a
 * frame's audio when the average has grown by a sample more than it has added so far, and drops
 * one when it has shrunk. D = E + net (the samples added so far, less those dropped) is what the
 * filter averages: adding a sample raises the audio queue by one and E falls by one, so D does
 * not see the corrections and the loop cannot oscillate. The queue levels must be looked at
 * right after each submit and each completion: sampled on a time grid, the staircase aliases.
 * A jump of the offset (a USB stall can cost the device a field of audio) is repaired the same
 * way, at most a sample per frame.
 *
 * pinnacle_render_run() uses this; it is here, pure, so it can be tested. */
typedef struct {
    double t_first, t_last;  /* seconds, of the first and the last observation */
    double d_last;           /* D since t_last */
    int have;
    int phase;               /* 0 settling, 1 measuring the reference, 2 tracking */
    double ref_sum, ref_time;
    double d0;               /* the reference */
    double avg;              /* D, exponentially averaged over time */
    long long net;           /* samples added so far, less those dropped */
} pinnacle_render_sync_t;

#define PINNACLE_RENDER_SYNC_SETTLE_S 10.0   /* queues settle after the start */
#define PINNACLE_RENDER_SYNC_REF_S    30.0   /* the reference is D's average over this */
#define PINNACLE_RENDER_SYNC_TAU_S    20.0   /* time constant of the average while tracking */

void pinnacle_render_sync_init(pinnacle_render_sync_t *s);

/* The queue levels at time t (seconds, monotonic): v_queued = audio samples belonging to the
 * video frames submitted and not completed, a_queued = audio samples submitted and not
 * completed. Call whenever either changes (more often is fine). */
void pinnacle_render_sync_observe(pinnacle_render_sync_t *s, double t, long long v_queued,
                                  long long a_queued);

/* Samples to add to (> 0) or drop from (< 0) the next frame's audio, at most max_step either
 * way; counted as done. 0 until the reference is measured. */
int pinnacle_render_sync_step(pinnacle_render_sync_t *s, unsigned max_step);

/* Copies n stereo s16 sample frames from src to dst, adding (delta 1) or dropping (delta -1)
 * one sample frame in the middle: an added one is the mean of its two neighbours, a dropped
 * pair is replaced by its mean. dst gets n + delta frames. delta 0 is a copy. n >= 2 for a
 * non-zero delta (else it is a copy and the function returns 0); returns the frames written. */
/* The audio clock against the video's in ppm (+ = audio fast) as the tracking sees it at time t
 * for rate Hz audio; 0 while it has under a minute of tracking to go by. */
double pinnacle_render_sync_ppm(const pinnacle_render_sync_t *s, double t, unsigned rate);

unsigned pinnacle_render_adjust_audio(int16_t *dst, const int16_t *src, unsigned n, int delta);

typedef struct {
    pinnacle_device_t *dev;
    pinnacle_render_config_t cfg;
    uint8_t fpga[16];     /* shadow of the FPGA block's registers */
    uint8_t enc[PINNACLE_ADV717X_REGS]; /* what the encoder was last given */
    uint16_t ac97_id;     /* the codec's vendor ID 2 (reg 0x7e), 0 if not read */
    int running;
} pinnacle_render_t;

/* Brings the device into render mode: powers it up if cold, loads the Render bitstream
 * (render_bitstream_path, firmware/fpga-render.bin), alt 2, programs the encoder, the codec
 * and the FPGA block for cfg. dev must be open (pinnacle_open). The outputs show cfg's
 * standard in black (or colour bars) from here on. */
pinnacle_status_t pinnacle_render_open(pinnacle_render_t *r, pinnacle_device_t *dev,
                                       const char *render_bitstream_path,
                                       const pinnacle_render_config_t *cfg);

/* Applies the encoder and audio settings of cfg now (also while running). The standard,
 * frame size and field order may change only while stopped. */
pinnacle_status_t pinnacle_render_apply(pinnacle_render_t *r, const pinnacle_render_config_t *cfg);

/* The source of a playout. next() is called whenever the device takes another frame:
 *   return 1: *yuyv (cfg width*height*2, woven) and *pcm (16-bit LE stereo, *samples sample
 *             frames, may be 0) are the next frame; they stay valid until the next call;
 *   return 0: nothing ready yet (an underrun): the last frame is sent again with silence;
 *   return -1: the end; the loop drains what is queued and returns.
 * tick() (optional) is called at least every 20 ms; non-zero stops the loop. */
typedef struct {
    int (*next)(void *user, const uint8_t **yuyv, const uint8_t **pcm, unsigned *samples);
    int (*tick)(void *user);
    void *user;
} pinnacle_render_source_t;

typedef struct {
    unsigned long frames;          /* frames sent, repeats included */
    unsigned long frames_source;   /* of those, from the source */
    unsigned long frames_repeated; /* underruns: the previous frame again */
    unsigned long audio_samples;   /* sample frames sent, silence included */
    unsigned long audio_silence;   /* of those, silence for repeated frames */
    unsigned video_inflight_min;   /* the least frames queued at the device once running */
    long long audio_adjust;        /* samples added (> 0) or dropped (< 0) to keep the audio on
                                    * the video clock (see pinnacle_render_sync_t) */
    double audio_clock_ppm;        /* audio_adjust as a rate: the codec's clock against the
                                    * video's (+ = audio fast), 0 until known; a jump the tracking
                                    * repaired (a USB stall) counts in it as well */
    double frame_ms_min, frame_ms_max;  /* time between video completions once running */
    double frame_ms_avg;
} pinnacle_render_stats_t;

/* Runs the playout until the source ends, tick() or *stop_flag stops it, or a USB error.
 * stats may be NULL; it is updated while running (read it from tick()). queue_depth: video
 * transfers kept at the device (0 = 2, the vendor's). */
pinnacle_status_t pinnacle_render_run(pinnacle_render_t *r, const pinnacle_render_source_t *src,
                                      unsigned queue_depth, pinnacle_render_stats_t *stats,
                                      volatile int *stop_flag);

/* DACs off and the FPGA block stopped; the device stays in render mode. */
void pinnacle_render_close(pinnacle_render_t *r);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_RENDER_H */
