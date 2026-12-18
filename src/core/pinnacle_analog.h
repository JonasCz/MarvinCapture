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
 * Analog capture (composite / S-video + stereo line audio).
 *
 * Analog is a different FPGA design from DV: pinnacle_analog_open() loads
 * the Capture bitstream (it replaces the OHCI one if DV was running, no
 * replug needed) and selects alt setting 3. From then on everything is
 * I2C over the config channel:
 *
 *   0x4a  Philips SAA7113 video decoder
 *   0xf0  the FPGA's capture block, which also bridges an AC'97 codec
 *
 * Video arrives on EP 0x82, audio on EP 0x86. See docs/analog.md.
 */

#ifndef PINNACLE_ANALOG_H
#define PINNACLE_ANALOG_H

#include "pinnacle_device.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PINNACLE_ALT_SETTING_CAPTURE 3
#define PINNACLE_EP_VIDEO_IN 0x82
#define PINNACLE_EP_AUDIO_IN 0x86

typedef enum {
    PINNACLE_INPUT_COMPOSITE = 0,
    PINNACLE_INPUT_SVIDEO,
} pinnacle_input_t;

/* Colour standards the SAA7113 tables in the vendor driver cover. */
typedef enum {
    PINNACLE_STD_PAL = 0,    /* B/G/D/H/I, 625/50 */
    PINNACLE_STD_NTSC,       /* M, 525/60 */
    PINNACLE_STD_PAL_M,
    PINNACLE_STD_PAL_N,
    PINNACLE_STD_PAL_60,
    PINNACLE_STD_NTSC_443,
    PINNACLE_STD_NTSC_J,
    PINNACLE_STD_SECAM,
} pinnacle_std_t;

const char *pinnacle_std_name(pinnacle_std_t std);
int pinnacle_std_is_60hz(pinnacle_std_t std);

/* Picture controls, in SAA7113 register units. */
typedef struct {
    int brightness;   /* reg 0x0a, 0..255, 128 = neutral */
    int contrast;     /* reg 0x0b, 0..127, 64 = 1.0 */
    int saturation;   /* reg 0x0c, 0..127, 64 = 1.0 */
    int hue;          /* reg 0x0d, -128..127; NTSC only (the chip ignores it for PAL/SECAM) */
    int sharpness;    /* reg 0x09 aperture factor, 0..3 */
    int fast_lock;    /* reg 0x08 HTC: 0 = VTR timing (tapes, the default), 1 = fast locking (TV) */
    /* The decoder's further options (pin_api.h's PIN_CTL_VIDEO_AGC ... PIN_CTL_PEAKING_CENTRE). */
    int video_agc;    /* reg 0x03 GAFIX: 1 = automatic gain (default), 0 = video_gain */
    int video_gain;   /* regs 0x03/0x04/0x05 GAI1, GAI2: fixed gain in dB * 10, -30..60 */
    int white_peak;   /* reg 0x03 WPOFF inverted: the AGC's white peak limiter; 0 = off (default) */
    int chroma_agc;   /* reg 0x0f ACGC inverted: 1 = automatic colour gain (default) */
    int chroma_gain;  /* reg 0x0f CGAIN, 0..127 (0.5 .. 7.5; 36 = nominal 1.125) */
    int force_colour; /* reg 0x11 COLO: 1 = colour killer off */
    int chroma_bw;    /* reg 0x0e CHBW: 0 narrow, 1 nominal (default), 2 medium, 3 wide */
    int colour_lock;  /* reg 0x0e FCTC: 0 = the standard's (default), 1 = nominal, 2 = fast */
    int comb_filter;  /* reg 0x0e DCCF inverted, NTSC only: 1 = chroma comb filter on; 0 (default) */
    int luma_delay;   /* reg 0x10 YDEL, -4..3 pixels */
    int prefilter;    /* reg 0x09 PREF: 1 = luma prefilter on; 0 (default) */
    int peaking_centre; /* reg 0x09 BPSS: 0 = 4.1 MHz (default), 1 = 3.8, 2 = 2.9, 3 = 2.6; composite only */
} pinnacle_picture_t;

void pinnacle_picture_defaults(pinnacle_picture_t *p);

typedef struct {
    pinnacle_input_t input;
    pinnacle_std_t standard;
    int fixed_field_rate;   /* reg 0x08 AUFD off, FSEL from the standard: a chosen standard (not
                             * Auto) free-runs at its own field rate without a signal */
    int half_width;         /* USB bandwidth saving: the FPGA scales to 360 wide (half the USB data
                             * rate); the lines are widened to 720 again as they arrive, so frames
                             * keep their size. Read at pinnacle_analog_start() */
    pinnacle_picture_t picture;
} pinnacle_analog_config_t;

/* Widens one received half-width line: macropixels YUYV macropixels (Y0 U Y1 V) at src become
 * twice as many at dst (Y0 U Y0 V Y1 U Y1 V), every pixel doubled. dst holds 8 * macropixels
 * bytes and must not overlap src. */
void pinnacle_analog_expand_line(uint8_t *dst, const uint8_t *src, size_t macropixels);

void pinnacle_analog_config_defaults(pinnacle_analog_config_t *cfg);

/* The value the SAA7113's register reg gets for cfg (input, standard, picture), for the
 * registers the driver sets from them: 0x02, 0x03-0x05, 0x08-0x11. 0 for any other. */
uint8_t pinnacle_saa7113_reg(const pinnacle_analog_config_t *cfg, uint8_t reg);

typedef struct {
    uint8_t raw;        /* SAA7113 status byte, reg 0x1f */
    int locked;         /* horizontal PLL locked: a signal is present */
    int is_60hz;        /* the decoder sees a 60 Hz field rate */
    int interlaced;
} pinnacle_analog_status_t;

typedef struct {
    pinnacle_device_t *dev;
    pinnacle_analog_config_t cfg;
    uint8_t fpga[16];   /* shadow of the capture block's registers */
    unsigned width, height;
    unsigned audio_samples_per_packet;
} pinnacle_analog_t;

/* Brings the device into analog capture mode: powers it up if it is cold,
 * loads the Capture bitstream (capture_bitstream_path; shipped as
 * firmware/fpga-capture.bin, see firmware/README.md), selects alt 3,
 * initialises the decoder and the audio codec and applies cfg. dev must be
 * open (pinnacle_open) but needs no pinnacle_init_hardware. */
pinnacle_status_t pinnacle_analog_open(pinnacle_analog_t *a, pinnacle_device_t *dev,
                                       const char *capture_bitstream_path,
                                       const pinnacle_analog_config_t *cfg);

pinnacle_status_t pinnacle_analog_set_standard(pinnacle_analog_t *a, pinnacle_std_t std);

/* Selects the other analog input (S-Video / composite) of an open, stopped capture
 * without a new bring-up: SAA7113 reg 0x02 (source select) and reg 0x09 (BYPS, BPSS). The
 * caller restarts the capture (pinnacle_analog_start) afterwards. */
pinnacle_status_t pinnacle_analog_set_input(pinnacle_analog_t *a, pinnacle_input_t input);
pinnacle_status_t pinnacle_analog_set_picture(pinnacle_analog_t *a, const pinnacle_picture_t *p);
/* Field rate: fixed (1) to the current standard's (SAA7113 reg 0x08 AUFD off, FSEL from the
 * standard), or detected from the source (0, AUFD on). With AUFD on and no signal the decoder
 * free-runs at 50 Hz whatever the standard; fixed, at the standard's own rate. Live: one register
 * write, also while a capture runs. */
pinnacle_status_t pinnacle_analog_set_fixed_field_rate(pinnacle_analog_t *a, int fixed);
pinnacle_status_t pinnacle_analog_get_status(pinnacle_analog_t *a, pinnacle_analog_status_t *st);

/* Decoder reset and set-up for cfg (init table, standard, input, picture) without the capture
 * block, for own FPGA designs. */
pinnacle_status_t pinnacle_analog_decoder_setup(pinnacle_device_t *dev,
                                               const pinnacle_analog_config_t *cfg);

/* The register writes of pinnacle_analog_decoder_setup after its chip reset, in order, as
 * (register, value) pairs: for a host whose I2C goes another way (our FX2 firmware's I2C op,
 * MarvinFpgaTool fw-acap-capture). Writes at most cap pairs; returns the number of pairs
 * (<= PINNACLE_SAA7113_SETUP_MAX). */
#define PINNACLE_SAA7113_SETUP_MAX 80
size_t pinnacle_analog_decoder_regs(const pinnacle_analog_config_t *cfg, uint8_t (*out)[2], size_t cap);

/* For analog playout: the decoder initialised and free-running at std's field rate. Its
 * line-locked clock runs the FPGA and the encoder (pinnacle_render.c). */
pinnacle_status_t pinnacle_analog_decoder_freerun(pinnacle_device_t *dev, pinnacle_std_t std);

/* Line-in gain, in dB * 10 (e.g. -345 = -34.5 dB, 120 = +12.0 dB), the same
 * unit pin_api.h's PIN_CTL_AUDIO_GAIN uses; clamped to the AC'97 register's
 * range. See pinnacle_analog.c for the register-0x10 mapping. */
pinnacle_status_t pinnacle_analog_set_audio_gain(pinnacle_analog_t *a, int32_t db_tenths);

/* Starts / stops video and audio. Set the standard first: it decides the
 * frame geometry and the audio packet size. */
pinnacle_status_t pinnacle_analog_start(pinnacle_analog_t *a);
pinnacle_status_t pinnacle_analog_stop(pinnacle_analog_t *a);

/* Raw completions, in arrival order per endpoint. Return non-zero to stop.
 * Also called with ep 0 (no data) on every pass of the loop, at least every
 * 50 ms, so a consumer can stop even when no data arrives. */
typedef int (*pinnacle_analog_raw_cb)(uint8_t ep, const uint8_t *data, size_t len, void *user);

/* Keeps a queue of transfers outstanding on both endpoints until the
 * callback asks to stop or *stop_flag is set. */
pinnacle_status_t pinnacle_analog_read_loop(pinnacle_analog_t *a, pinnacle_analog_raw_cb cb,
                                            void *user, volatile int *stop_flag);

/* --- assembled capture ---------------------------------------------------
 *
 * Both streams carry the same 12-byte header,
 *     ff 00 <counter u16 LE> <device time u64 LE>
 * and both counters start at 1 when capture starts. An audio packet's
 * counter is the video frame its first sample was taken in: at 25 fps
 * packet N is frame N's audio, at 29.97 fps the packets drift through the
 * frames. The device time is a ~10 MHz clock of the device's own; the frame
 * rate is the source's (the SAA7113 locks to the input) and the audio clock
 * is locked to it: exactly 1920 samples per PAL frame, 1601.6 per NTSC
 * frame. See docs/analog.md, "Clocks".
 *
 * The capture loop keeps the output timeline intact whatever the USB side
 * does: a frame that never arrived is replaced by a repeat of the previous
 * one (and its audio by silence), and so is a frame that arrived short
 * (its audio did arrive and is kept). Every such repair is counted, so a
 * capture can prove it had none. */

typedef struct {
    const uint8_t *yuyv;     /* width * height * 2 bytes, YUYV 4:2:2, both fields interleaved */
    unsigned width, height;
    uint32_t index;          /* position in the output, from 0 */
    uint16_t seq;            /* device frame counter */
    uint64_t device_time;
    int repeated;            /* a stand-in: the previous frame again, or black; this one never arrived, or arrived short */
    int black;               /* the stand-in is a black frame */
    int same_as_previous;    /* a stand-in whose pixels are those of the frame delivered just
                                before it: a consumer may store a reference instead of a copy */
    int duplicate;           /* arrived whole, but bit for bit the same as the frame before it:
                                a repeat made upstream (decoder/FPGA) for a frame it lost
                                (analog only: digitised video never repeats exactly). Not a
                                stand-in (repeated is 0), but a lost frame all the same */
    size_t received;         /* bytes that arrived: 0 never arrived, below width*height*2 short */
} pinnacle_video_frame_t;

typedef struct {
    const uint8_t *pcm;      /* 16-bit LE stereo, interleaved */
    unsigned samples;        /* sample frames (4 bytes each) */
    uint16_t seq;
    uint64_t device_time;
    int silence;             /* stand-in for a packet that never arrived */
    int padded;              /* arrived short and was padded with silence to a full packet */
} pinnacle_audio_block_t;

typedef struct {
    unsigned long frames;          /* delivered, including repeats */
    unsigned long frames_missing;  /* counter gaps, filled with repeats or black */
    unsigned long frames_black;    /* of those, filled black (gaps over a second) */
    unsigned long frames_truncated;
    unsigned long frames_duplicate; /* arrived whole, bit-exact repeats of the frame before */
    unsigned long audio_blocks;
    unsigned long audio_missing;   /* packets lost (device-time gaps), filled with silence */
    unsigned long audio_short;     /* packets that arrived short, padded with silence */
    unsigned long resyncs;         /* video data outside a frame, discarded */
} pinnacle_capture_stats_t;

/* All three callbacks run on one delivery thread of the capture loop's own,
 * never on the thread that services USB, so they may take their time (up
 * to about a second of video is buffered between the two) and may do
 * control transfers on the device. */
typedef struct {
    /* Called in output order. The buffers are only valid during the call. */
    int (*video)(const pinnacle_video_frame_t *f, void *user);
    int (*audio)(const pinnacle_audio_block_t *b, void *user);
    void *user;
    /* Optional. Called about every 20 ms between the others, even when
     * nothing arrives -- with no input signal the decoder sends no
     * frames at all, so work that must keep happening (commands, signal
     * polling, idle timeouts) can't live in video(). Non-zero stops. */
    int (*tick)(void *user);
} pinnacle_capture_sink_t;

/* Runs pinnacle_analog_read_loop with the assembler in between. Any
 * callback returning non-zero stops the loop; what was already queued is
 * still delivered before this returns. */
pinnacle_status_t pinnacle_analog_capture_loop(pinnacle_analog_t *a,
                                               const pinnacle_capture_sink_t *sink,
                                               pinnacle_capture_stats_t *stats,
                                               volatile int *stop_flag);

#ifdef __cplusplus
}
#endif

#endif /* PINNACLE_ANALOG_H */
