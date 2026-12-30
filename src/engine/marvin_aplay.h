/* Pinnacle Studio 500-USB open driver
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

/* Host side of the analog playout FPGA image "aplay" (docs/reference/fpga-aplay.md), hardware-free:
 *  - the OUT record writer: builds the byte stream of records (magic, flags, seq8, tag/length;
 *    line records with their audio, pads) and hands it out in chunks of chunk_packets x 512 bytes, each tagged with
 *    the bulk OUT endpoint it must be sent on (0x02, 0x06, 0x02, ...; section 3.1, 3.2);
 *  - timeline helpers (frame/line -> TL, content windows, audio samples per line; 3.3, 3.4);
 *  - the interlock checks for the pixel bus (ADV7179 PIXOE vs SAA7113 VPO outputs);
 *  - the decoder of the 48-byte status block (section 5);
 *  - marvin_aplay_model_*: a C reference model of the FPGA's OUT path (fpga/aplay, fpga/common/
 *    fx2_out_rd.v chunk merge, fpga/common/rec_out.v parser, record dispatcher), for tests and tools.
 *
 * Not thread-safe: one writer / model is used from one thread at a time. */

#ifndef MARVIN_APLAY_H
#define MARVIN_APLAY_H

#include <stddef.h>
#include <stdint.h>

#include "marvin_aplay_vcode.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ constants */

#define MARVIN_APLAY_MAGIC      0xA5
#define MARVIN_APLAY_TAG_PAD    0
#define MARVIN_APLAY_TAG_LINE   1
                                 /* tag 2 is reserved (ignored by the FPGA, like 3..15) */
#define MARVIN_APLAY_HDR         5       /* record header bytes */
#define MARVIN_APLAY_LINE_BYTES  1440    /* Cb Y Cr Y x 360: one active line */
#define MARVIN_APLAY_MAX_PAYLOAD 4095
#define MARVIN_APLAY_REC_MAX_SAMPLES 255  /* stereo samples a line record can carry (u8 n) */
#define MARVIN_APLAY_LINE_MAX_SAMPLES 8  /* stereo samples per line the FPGA plays (rest dropped) */
#define MARVIN_APLAY_LINE_HDR   6        /* line payload header: u32 TL, u8 n, u8 flags */
/* flags b1:0 = video coding of the line (docs/reference/fpga-aplay.md#video-line-coding, marvin_aplay_vcode.h): 0 raw,
 * 1 coded 1-D, 2 coded 2-D (against the previous video line record), 3 reserved (the line shows black).
 * Other flag bits reserved, 0. */
#define MARVIN_APLAY_LINE_CODING_MASK 0x03
#define MARVIN_APLAY_LINE_CODING_RAW 0x00
#define MARVIN_APLAY_LINE_CODING_1D  0x01
#define MARVIN_APLAY_LINE_CODING_2D  0x02
#define MARVIN_APLAY_PACKET       512
#define MARVIN_APLAY_DEF_CHUNK    32     /* packets per chunk (reg 23 = 31) */
#define MARVIN_APLAY_MAX_CHUNK    4096
#define MARVIN_APLAY_EP_A         0x02   /* even chunks (FX2 EP2) */
#define MARVIN_APLAY_EP_B         0x06   /* odd chunks (FX2 EP6) */
#define MARVIN_APLAY_LPF_PAL      625
#define MARVIN_APLAY_LPF_NTSC     525
#define MARVIN_APLAY_STATUS_BYTES 48

/* registers (I2C 0xf0), section 4 */
#define MARVIN_APLAY_REG_CTRL    0x20
#define MARVIN_APLAY_REG_SRC     0x21
#define MARVIN_APLAY_REG_FX2OUT  0x22
#define MARVIN_APLAY_REG_CHUNK   0x23    /* chunk length in packets minus 1 */
#define MARVIN_APLAY_REG_STATIN  0x24
#define MARVIN_APLAY_REG_CMD     0x25
#define MARVIN_APLAY_REG_AC_CMD  0x26
#define MARVIN_APLAY_REG_AC_WLO  0x27
#define MARVIN_APLAY_REG_AC_WHI  0x28
#define MARVIN_APLAY_REG_AC_STAT 0x29
#define MARVIN_APLAY_REG_AC_RLO  0x2a
#define MARVIN_APLAY_REG_AC_RHI  0x2b
#define MARVIN_APLAY_REG_WIN1_FIRST 0x2c  /* u16 LE */
#define MARVIN_APLAY_REG_WIN1_LAST 0x2e
#define MARVIN_APLAY_REG_WIN2_FIRST 0x30
#define MARVIN_APLAY_REG_WIN2_LAST 0x32
#define MARVIN_APLAY_REG_FLASH  0x34
#define MARVIN_APLAY_REG_STATUS 0x40     /* 48-byte block 0x40..0x6f */

/* reg 20 */
#define MARVIN_APLAY_CTRL_RUN     0x01
#define MARVIN_APLAY_CTRL_PIXOE   0x02
#define MARVIN_APLAY_CTRL_NTSC    0x04
#define MARVIN_APLAY_CTRL_STATIN  0x08
#define MARVIN_APLAY_CTRL_AC      0x10
#define MARVIN_APLAY_CTRL_SLOTREQ 0x20
/* reg 21 */
#define MARVIN_APLAY_SRC_VIDEO_MASK 0x07 /* 0 host, 1 bars, 2 ramp, 3 counter, 4-7 black */
#define MARVIN_APLAY_SRC_AUDIO_MASK 0x30 /* b5:4: 0 host, 1 tone, 2 beep, 3 silence */
#define MARVIN_APLAY_SRC_AUDIO_SHIFT 4
/* reg 22 */
#define MARVIN_APLAY_FX2OUT_EP2ONLY 0x01
#define MARVIN_APLAY_FX2OUT_FLAG_MASK 0x06  /* b2:1 empty flag: 0 FLAGC, 1 FLAGA, 2 FLAGB */
#define MARVIN_APLAY_FX2OUT_FLAG_ACTLOW 0x08
/* reg 25 (self-clearing commands) */
#define MARVIN_APLAY_CMD_RESET  0x01     /* reset the OUT parser (seq8 -> 0, queues flushed) */
#define MARVIN_APLAY_CMD_LATCH  0x02     /* latch the status block */
#define MARVIN_APLAY_CMD_AC     0x04     /* start the AC'97 command */
/* reg 29 */
#define MARVIN_APLAY_AC_BUSY    0x01
#define MARVIN_APLAY_AC_READY   0x02
#define MARVIN_APLAY_STAT_BUSY  0x04

/* Interlock: the ADV7179 pixel bus (reg 20 b1 PIXOE) shares pads with the SAA7113 VPO outputs. */
#define MARVIN_APLAY_SAA_REG_OUTCTL 0x11  /* SAA7113 register 0x11; bit 3 = OEYC (VPO output enable) */

/* ------------------------------------------------------------------ writer */

/* Called once per complete chunk: ep = 0x02 or 0x06 (the bulk OUT endpoint to send it on), data =
 * chunk_packets * 512 bytes, valid only during the call. */
typedef void (*marvin_aplay_chunk_fn)(void *user, int ep, const uint8_t *data, size_t len);

typedef struct {
    int chunk_packets;           /* 1..MARVIN_APLAY_MAX_CHUNK; 0 = default 32 */
    int single_ep;               /* nonzero: every chunk on EP 0x02 (reg 22 b0 = 1) */
    int clip;                    /* nonzero: also clip 0x00/0xFF to 0x01/0xFE in add_line() */
    int vcode;                   /* nonzero (default): lossless video coding of the lines (marvin_aplay_vcode.h;
                                  * needs an aplay image with the decoder); 0: every line raw */
    marvin_aplay_chunk_fn on_chunk; /* required */
    void *user;
} marvin_aplay_config_t;

typedef struct {
    marvin_aplay_config_t cfg;
    uint8_t *buf;                /* pending stream bytes, always < one chunk between calls */
    size_t cap, len, chunk_bytes;
    uint8_t seq;                 /* seq8 of the next record */
    uint32_t chunk_idx;          /* chunks emitted since reset (parity selects the endpoint) */
    uint64_t records;            /* records written since reset (pads included) */
    uint64_t chunks;             /* chunks emitted since reset */
    marvin_aplay_venc_t venc;    /* video coder state (reference line, counters) */
    uint8_t vtmp[MARVIN_APLAY_LINE_BYTES];  /* the coded line */
} marvin_aplay_writer_t;

/* Fills cfg with the defaults (32 packets, both endpoints, no host clipping, video coding on, no callback). */
void marvin_aplay_config_default(marvin_aplay_config_t *cfg);

/* Allocates the one stream buffer. cfg NULL = defaults (but a callback is required, so NULL is
 * only useful to get -1). Returns 0, or -1 for bad arguments / out of memory. */
int marvin_aplay_init(marvin_aplay_writer_t *w, const marvin_aplay_config_t *cfg);

/* Frees the buffer. */
void marvin_aplay_free(marvin_aplay_writer_t *w);

/* Starts a new stream (matches an FPGA stream reset, reg 25 b0): seq8 = 0, next chunk goes to EP
 * 0x02, bytes not yet handed out are discarded. Counters restart. */
void marvin_aplay_reset(marvin_aplay_writer_t *w);

/* Line record (tag 1), one for EVERY timeline line (all 625/525 lines per frame; blanking lines
 * carry audio only). Payload: u32 LE tl (the FPGA compares the low 24 bits), u8 n = n_samples,
 * u8 flags (video coding), n x (s16 LE left, s16 LE right), then the video: n_pixels bytes Cb Y Cr Y
 * ... (fewer than 1440 = rest black, more are discarded by the FPGA; 0x00/0xFF are clipped to
 * 0x01/0xFE by the FPGA, and also here when cfg.clip or cfg.vcode). With cfg.vcode a 1440-byte line
 * goes out coded when that is shorter (marvin_aplay_vcode.h; flags b1:0 = 1 / 2), else raw. Video bytes only matter on content-window lines; other
 * lines send n_pixels = 0. Record length 6 + 4n + v <= 4095.
 * lr: 2 * n_samples values (L, R, ...), may be NULL if n_samples == 0; pixels may be NULL if
 * n_pixels == 0. The FPGA plays only the first MARVIN_APLAY_LINE_MAX_SAMPLES (8) samples of a line and
 * drops the rest; the default is n_samples = marvin_aplay_line_samples(ntsc, tl) (3 or 4), but the
 * host may deviate (e.g. to trim drift). For lines whose record is not played (underrun, early,
 * late) the FPGA inserts silence with exactly that default count, so audio never shifts against
 * video. Records before RUN are discarded. Returns 0, or -1 for n_samples > 255, n_pixels > 1440,
 * NULL data or a record over 4095 bytes. */
int marvin_aplay_add_line(marvin_aplay_writer_t *w, uint32_t tl, const int16_t *lr, size_t n_samples,
                          const uint8_t *pixels, size_t n_pixels);

/* Any record (tests; tag 2 is reserved/ignored): tag 0..15, len <= 4095 (payload may be NULL only if len == 0).
 * A line record (tag 1) sent this way makes the video coder forget the reference line (the next full
 * line goes 1-D or raw). */
int marvin_aplay_add_raw(marvin_aplay_writer_t *w, unsigned tag, const uint8_t *payload, size_t len);

/* Pads the stream with pad records up to the next chunk boundary and hands the chunk out (no-op
 * when already on a boundary). With r bytes left in the chunk a pad of payload r-5 is used
 * (r >= 5), or r-5+512 when r < 5 (the record then runs into the next packet, and padding goes on
 * to the following chunk boundary). Remainders over 4100 use several pad records. */
int marvin_aplay_flush(marvin_aplay_writer_t *w);

/* ------------------------------------------------------------------ timeline */

/* Content windows: first/last frame line (1-based, inclusive) of field 0 and 1 (regs 2c-33). */
typedef struct {
    uint16_t first[2];
    uint16_t last[2];
} marvin_aplay_window_t;

/* Lines per frame: 625 (PAL) or 525 (NTSC). */
uint32_t marvin_aplay_lpf(int ntsc);

/* The default content window: PAL 23-310 / 336-623, NTSC 23-262 / 285-524. */
marvin_aplay_window_t marvin_aplay_default_window(int ntsc);

/* TL = frame * LPF + (line - 1); frame counts from 0 (first frame after RUN), line is 1-based. */
uint32_t marvin_aplay_tl(int ntsc, uint32_t frame, uint32_t line_1based);

/* Number of lines in the window of one field (0 or 1). */
unsigned marvin_aplay_window_lines(const marvin_aplay_window_t *win, int field);

/* TL of the idx-th line (0-based) inside the content window of a field of a frame. Returns 0 and
 * *tl, or -1 if field/idx is outside the window. */
int marvin_aplay_content_tl(int ntsc, const marvin_aplay_window_t *win, uint32_t frame, int field,
                            unsigned idx, uint32_t *tl);

/* Index of the first audio sample (48 kHz) of timeline line tl: A(tl) = floor(tl * HT2 / 1125) with
 * HT2 = 3456 (PAL) or 3432 (NTSC): 2 * 1728 / 2 * 1716 half-clocks per line of the 27 MHz LLC, 1125
 * half-clocks per sample. Exact 64-bit math. Line tl carries samples A(tl) .. A(tl+1)-1. */
uint64_t marvin_aplay_sample_index(int ntsc, uint64_t tl);

/* Samples carried by timeline line tl by default: A(tl+1) - A(tl) (3 or 4). */
unsigned marvin_aplay_line_samples(int ntsc, uint64_t tl);

/* Index of the first audio sample of a frame = marvin_aplay_sample_index(ntsc, frame * LPF): PAL
 * frame*1920, NTSC floor(frame*8008/5). */
uint32_t marvin_aplay_audio_index(int ntsc, uint32_t frame);

/* ------------------------------------------------------------------ pixel bus interlock */

/* The ADV7179 pixel bus (reg 20 b1 PIXOE) shares pads with the SAA7113 VPO outputs; both driving
 * at once is a bus conflict. The vendor sets SAA7113 reg 0x11 = 0x0c (bit 3 set), so after a
 * decoder set-up the default is "VPO on" and PIXOE must stay off.
 * The caller (MarvinFpgaTool `wr 20 ..` and `i2c-wr 4a 11 ..`, and later the session code) must
 * read BOTH registers back right before the write (SAA7113 reg 0x11 via I2C, FPGA reg 20) and call
 * these checks; a nonzero result means: do not write. */

/* 1 if bit 3 (OEYC) of the SAA7113 reg 0x11 readback is clear (PIXOE may be enabled), else 0. */
int marvin_aplay_pixoe_allowed(uint8_t saa_reg11_readback);

/* 0 = ok; -1 if new_ctrl20 sets PIXOE (b1) while SAA7113 reg 0x11 bit 3 is set. */
int marvin_aplay_check_ctrl_write(uint8_t new_ctrl20, uint8_t saa_reg11_readback);

/* 0 = ok; -1 if reg == 0x11 and value has bit 3 set while ctrl20_readback (FPGA reg 20) has PIXOE
 * (b1) set. Other registers are never refused. */
int marvin_aplay_check_saa_write(uint8_t reg, uint8_t value, uint8_t ctrl20_readback);

/* The interlocks for a tool or session write on a unit running aplay, with the readbacks done
 * here, right before the write, and only when the write needs them. Each read callback returns
 * 0 and the value, nonzero when the read failed (the write is then refused: never guess). */
typedef struct {
    int (*read_saa11)(void *user, uint8_t *v);   /* SAA7113 (I2C 0x4a) register 0x11 */
    int (*read_ctrl20)(void *user, uint8_t *v);  /* FPGA (I2C 0xf0) register 0x20 */
    void *user;
} marvin_aplay_guard_io_t;

#define MARVIN_APLAY_GUARD_OK     0
#define MARVIN_APLAY_GUARD_REFUSED -1 /* the interlock says no */
#define MARVIN_APLAY_GUARD_NO_READ -2 /* the readback the check needs failed: refused too */

/* An FPGA register write of n bytes from reg (auto-increment): when it covers reg 0x20 with PIXOE
 * (b1) set, SAA7113 0x11 is read back and marvin_aplay_check_ctrl_write decides. why (may be NULL)
 * gets one line for the user when refused. */
int marvin_aplay_guard_fpga_write(uint8_t reg, const uint8_t *b, unsigned n, const marvin_aplay_guard_io_t *io,
                                  char *why, size_t whylen);

/* A SAA7113 write of n bytes from sub-address sub (auto-increment): when it covers 0x11 with bit 3
 * (OEYC, VPO on) set, FPGA reg 0x20 is read back and marvin_aplay_check_saa_write decides. */
int marvin_aplay_guard_saa_write(uint8_t sub, const uint8_t *b, unsigned n, const marvin_aplay_guard_io_t *io,
                                 char *why, size_t whylen);

/* Any change of the AC'97 codec reset line (FX2 PD3; release or assert): only while reg 0x20 b4
 * (AC-link) reads back 0, so the codec leaves (or enters) reset with the image's AC-link pads off. */
int marvin_aplay_guard_codec_reset(const marvin_aplay_guard_io_t *io, char *why, size_t whylen);

/* ------------------------------------------------------------------ status block */

typedef struct {
    uint8_t version, flags;
    int playing, framing_error, err_code, ntsc, codec_ready, pixoe, field;
    uint8_t seq_next;
    unsigned lines_queued;       /* 0..3 */
    int line_on_screen;
    uint32_t tl, s;
    /* tl and s: 24-bit counters in this build; the event counters below: 16 bits (upper bytes 0),
     * wrapping: poll often enough and extend on the host */
    uint32_t lines_played, lines_underrun, lines_early, lines_late;
    /* lines_*: count ALL timeline lines (blanking too). audio_empty: AC'97 frames output silent
     * because the audio FIFO was empty while playing; audio_filled: silence samples inserted for
     * lines without a played record */
    uint32_t audio_empty, audio_filled;
    uint32_t records, out_packets;  /* OUT packets (512 bytes) read from the FX2 */
    uint16_t audio_fifo;         /* samples in the line-to-AC'97 FIFO */
} marvin_aplay_status_t;

/* Decodes the 48-byte block (section 5). Returns 0, -1 for NULL / len < 48, -2 for version != 1. */
int marvin_aplay_status_decode(marvin_aplay_status_t *st, const uint8_t *block, size_t len);

/* ------------------------------------------------------------------ FPGA model */

/* Reference model of the OUT path of fpga/aplay: chunk merge (fx2_out_rd.v), record parser
 * (rec_out.v: sticky error, code 1 = magic, 2 = sequence; once in error every byte is consumed
 * and discarded) and dispatcher. */
/* One call per line record with payload >= 6 bytes. lr = the n_samples stereo samples as sent (all
 * of them; the FPGA plays the first 8), pix = video bytes clipped (0x00->0x01, 0xFF->0xFE), at
 * most 1440. A record whose n claims more samples than the payload holds is delivered with the
 * samples that are complete and no video (the FPGA behaviour is unspecified there). */
typedef void (*marvin_aplay_model_line_fn)(void *user, uint32_t tl, const int16_t *lr,
                                           size_t n_samples, const uint8_t *pix, size_t n_pix);

typedef struct {
    int chunk_packets;           /* 0 = 32 */
    int single_ep;
    marvin_aplay_model_line_fn on_line;
    void *user;
} marvin_aplay_model_config_t;

typedef struct {
    marvin_aplay_model_config_t cfg;
    uint8_t *q[2];               /* per-endpoint byte queues (EP 0x02, EP 0x06) */
    size_t qlen[2], qcap[2], qoff[2];
    int cur;                     /* endpoint whose chunk is read now */
    size_t chunk_left;
    int st;                      /* parser state */
    uint8_t lo, flags;
    unsigned tag, plen, got;
    uint8_t pay[MARVIN_APLAY_MAX_PAYLOAD];
    uint8_t pix[MARVIN_APLAY_LINE_BYTES];
    int16_t smp[2 * MARVIN_APLAY_REC_MAX_SAMPLES];
    int err, err_code;
    uint8_t seq_exp;
    uint32_t rec_count;          /* records parsed (headers accepted) */
    uint64_t bytes_in;           /* bytes consumed from the endpoints */
    marvin_aplay_vdec_t vdec;    /* the decoder's reference line (not cleared by a reset, as in the FPGA) */
    uint64_t lines_coded;        /* line records with coded video decoded */
} marvin_aplay_model_t;

/* Returns 0, or -1 (bad config / out of memory). */
int marvin_aplay_model_init(marvin_aplay_model_t *m, const marvin_aplay_model_config_t *cfg);
void marvin_aplay_model_free(marvin_aplay_model_t *m);

/* Stream reset (reg 25 b0): clears error, seq8, counters, queued bytes; next chunk = EP 0x02. */
void marvin_aplay_model_reset(marvin_aplay_model_t *m);

/* Delivers one completed bulk OUT transfer (ep 0x02 or 0x06; a multiple of 512 bytes). Transfers
 * of one endpoint must arrive in order, the two endpoints may be fed in any interleaving; bytes
 * are consumed in chunk-alternation order as soon as they are available. Returns 0, or -1 for a
 * bad ep / length (single_ep: only 0x02). */
int marvin_aplay_model_feed(marvin_aplay_model_t *m, int ep, const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif
