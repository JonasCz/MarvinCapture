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

/* Host side of the analog playout FPGA image "aplay" (docs/handoff/aplay-image.md), hardware-free:
 *  - the OUT record writer: builds the byte stream of records (magic, flags, seq8, tag/length;
 *    lines, audio, pads) and hands it out in chunks of chunk_packets x 512 bytes, each tagged with
 *    the bulk OUT endpoint it must be sent on (0x02, 0x06, 0x02, ...; section 3.1, 3.2);
 *  - timeline helpers (frame/line -> TL, content windows, audio sample index; 3.3, 3.4);
 *  - the decoder of the 48-byte status block (section 5);
 *  - pin_aplay_model_*: a C reference model of the FPGA's OUT path (fpga/aplay, fpga/common/
 *    fx2_out_rd.v chunk merge, fpga/common/rec_out.v parser, record dispatcher), for tests and tools.
 *
 * Not thread-safe: one writer / model is used from one thread at a time. */

#ifndef PIN_APLAY_H
#define PIN_APLAY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ constants */

#define PIN_APLAY_MAGIC         0xA5
#define PIN_APLAY_TAG_PAD       0
#define PIN_APLAY_TAG_LINE      1
#define PIN_APLAY_TAG_AUDIO     2
#define PIN_APLAY_HDR           5        /* record header bytes */
#define PIN_APLAY_LINE_BYTES    1440     /* Cb Y Cr Y x 360: one active line */
#define PIN_APLAY_MAX_PAYLOAD   4095
#define PIN_APLAY_MAX_AUDIO     1022     /* stereo samples per audio record */
#define PIN_APLAY_PACKET        512
#define PIN_APLAY_DEF_CHUNK     32       /* packets per chunk (reg 23 = 31) */
#define PIN_APLAY_MAX_CHUNK     4096
#define PIN_APLAY_EP_A          0x02     /* even chunks (FX2 EP2) */
#define PIN_APLAY_EP_B          0x06     /* odd chunks (FX2 EP6) */
#define PIN_APLAY_LPF_PAL       625
#define PIN_APLAY_LPF_NTSC      525
#define PIN_APLAY_STATUS_BYTES  48

/* registers (I2C 0xf0), section 4 */
#define PIN_APLAY_REG_CTRL      0x20
#define PIN_APLAY_REG_SRC       0x21
#define PIN_APLAY_REG_FX2OUT    0x22
#define PIN_APLAY_REG_CHUNK     0x23     /* chunk length in packets minus 1 */
#define PIN_APLAY_REG_STATIN    0x24
#define PIN_APLAY_REG_CMD       0x25
#define PIN_APLAY_REG_AC_CMD    0x26
#define PIN_APLAY_REG_AC_WLO    0x27
#define PIN_APLAY_REG_AC_WHI    0x28
#define PIN_APLAY_REG_AC_STAT   0x29
#define PIN_APLAY_REG_AC_RLO    0x2a
#define PIN_APLAY_REG_AC_RHI    0x2b
#define PIN_APLAY_REG_WIN1_FIRST 0x2c    /* u16 LE */
#define PIN_APLAY_REG_WIN1_LAST 0x2e
#define PIN_APLAY_REG_WIN2_FIRST 0x30
#define PIN_APLAY_REG_WIN2_LAST 0x32
#define PIN_APLAY_REG_FLASH     0x34
#define PIN_APLAY_REG_STATUS    0x40     /* 48-byte block 0x40..0x6f */

/* reg 20 */
#define PIN_APLAY_CTRL_RUN      0x01
#define PIN_APLAY_CTRL_PIXOE    0x02
#define PIN_APLAY_CTRL_NTSC     0x04
#define PIN_APLAY_CTRL_STATIN   0x08
#define PIN_APLAY_CTRL_AC       0x10
#define PIN_APLAY_CTRL_SLOTREQ  0x20
/* reg 21 */
#define PIN_APLAY_SRC_VIDEO_MASK 0x07    /* 0 host, 1 bars, 2 ramp, 3 counter, 4-7 black */
#define PIN_APLAY_SRC_AUDIO_MASK 0x30    /* b5:4: 0 host, 1 tone, 2 beep, 3 silence */
#define PIN_APLAY_SRC_AUDIO_SHIFT 4
/* reg 22 */
#define PIN_APLAY_FX2OUT_EP2ONLY 0x01
#define PIN_APLAY_FX2OUT_FLAG_MASK 0x06  /* b2:1 empty flag: 0 FLAGC, 1 FLAGA, 2 FLAGB */
#define PIN_APLAY_FX2OUT_FLAG_ACTLOW 0x08
/* reg 25 (self-clearing commands) */
#define PIN_APLAY_CMD_RESET     0x01     /* reset the OUT parser (seq8 -> 0, queues flushed) */
#define PIN_APLAY_CMD_LATCH     0x02     /* latch the status block */
#define PIN_APLAY_CMD_AC        0x04     /* start the AC'97 command */
/* reg 29 */
#define PIN_APLAY_AC_BUSY       0x01
#define PIN_APLAY_AC_READY      0x02
#define PIN_APLAY_STAT_BUSY     0x04

/* ------------------------------------------------------------------ writer */

/* Called once per complete chunk: ep = 0x02 or 0x06 (the bulk OUT endpoint to send it on), data =
 * chunk_packets * 512 bytes, valid only during the call. */
typedef void (*pin_aplay_chunk_fn)(void *user, int ep, const uint8_t *data, size_t len);

typedef struct {
    int chunk_packets;           /* 1..PIN_APLAY_MAX_CHUNK; 0 = default 32 */
    int single_ep;               /* nonzero: every chunk on EP 0x02 (reg 22 b0 = 1) */
    int clip;                    /* nonzero: also clip 0x00/0xFF to 0x01/0xFE in add_line() */
    pin_aplay_chunk_fn on_chunk; /* required */
    void *user;
} pin_aplay_config_t;

typedef struct {
    pin_aplay_config_t cfg;
    uint8_t *buf;                /* pending stream bytes, always < one chunk between calls */
    size_t cap, len, chunk_bytes;
    uint8_t seq;                 /* seq8 of the next record */
    uint32_t chunk_idx;          /* chunks emitted since reset (parity selects the endpoint) */
    uint64_t records;            /* records written since reset (pads included) */
    uint64_t chunks;             /* chunks emitted since reset */
} pin_aplay_writer_t;

/* Fills cfg with the defaults (32 packets, both endpoints, no host clipping, no callback). */
void pin_aplay_config_default(pin_aplay_config_t *cfg);

/* Allocates the one stream buffer. cfg NULL = defaults (but a callback is required, so NULL is
 * only useful to get -1). Returns 0, or -1 for bad arguments / out of memory. */
int pin_aplay_init(pin_aplay_writer_t *w, const pin_aplay_config_t *cfg);

/* Frees the buffer. */
void pin_aplay_free(pin_aplay_writer_t *w);

/* Starts a new stream (matches an FPGA stream reset, reg 25 b0): seq8 = 0, next chunk goes to EP
 * 0x02, bytes not yet handed out are discarded. Counters restart. */
void pin_aplay_reset(pin_aplay_writer_t *w);

/* Video line record: payload = u32 LE tl + n bytes (n <= 1440; fewer = rest black). Returns 0, or
 * -1 for n > 1440 / NULL pixels. The FPGA compares tags modulo 2^24 (24-bit TL counter). */
int pin_aplay_add_line(pin_aplay_writer_t *w, uint32_t tl, const uint8_t *pixels, size_t n);

/* Audio record: payload = u32 LE index of the first sample + k stereo samples (L, R, s16 LE;
 * lr points to 2*k values). k <= 1022 (0 is allowed). Returns 0 or -1.
 * Stream order matters: the FPGA's audio FIFO holds only 255 samples and the record parser waits
 * on it, so lines behind an audio record wait too. Send audio in timeline order with the lines, in
 * small records (~192 samples), each just before the first line that plays after its first sample
 * (docs/handoff/aplay-image.md 3.4; fpga/sim/aplay_gen.c does this). Records before RUN are
 * discarded. */
int pin_aplay_add_audio(pin_aplay_writer_t *w, uint32_t first_index, const int16_t *lr, size_t k);

/* Any record (tests): tag 0..15, len <= 4095 (payload may be NULL only if len == 0). */
int pin_aplay_add_raw(pin_aplay_writer_t *w, unsigned tag, const uint8_t *payload, size_t len);

/* Pads the stream with pad records up to the next chunk boundary and hands the chunk out (no-op
 * when already on a boundary). With r bytes left in the chunk a pad of payload r-5 is used
 * (r >= 5), or r-5+512 when r < 5 (the record then runs into the next packet, and padding goes on
 * to the following chunk boundary). Remainders over 4100 use several pad records. */
int pin_aplay_flush(pin_aplay_writer_t *w);

/* ------------------------------------------------------------------ timeline */

/* Content windows: first/last frame line (1-based, inclusive) of field 0 and 1 (regs 2c-33). */
typedef struct {
    uint16_t first[2];
    uint16_t last[2];
} pin_aplay_window_t;

/* Lines per frame: 625 (PAL) or 525 (NTSC). */
uint32_t pin_aplay_lpf(int ntsc);

/* The default content window: PAL 23-310 / 336-623, NTSC 23-262 / 285-524. */
pin_aplay_window_t pin_aplay_default_window(int ntsc);

/* TL = frame * LPF + (line - 1); frame counts from 0 (first frame after RUN), line is 1-based. */
uint32_t pin_aplay_tl(int ntsc, uint32_t frame, uint32_t line_1based);

/* Number of lines in the window of one field (0 or 1). */
unsigned pin_aplay_window_lines(const pin_aplay_window_t *win, int field);

/* TL of the idx-th line (0-based) inside the content window of a field of a frame. Returns 0 and
 * *tl, or -1 if field/idx is outside the window. */
int pin_aplay_content_tl(int ntsc, const pin_aplay_window_t *win, uint32_t frame, int field,
                         unsigned idx, uint32_t *tl);

/* Index S of the first audio sample (48 kHz) of a frame: PAL frame*1920, NTSC frame*8008/5
 * (floored, exact integer math; a frame holds 1601.6 samples, 5 frames 8008). */
uint32_t pin_aplay_audio_index(int ntsc, uint32_t frame);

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
    uint32_t audio_silence, audio_late;
    uint32_t records, out_packets;  /* OUT packets (512 bytes) read from the FX2 */
    uint16_t audio_fifo;
} pin_aplay_status_t;

/* Decodes the 48-byte block (section 5). Returns 0, -1 for NULL / len < 48, -2 for version != 1. */
int pin_aplay_status_decode(pin_aplay_status_t *st, const uint8_t *block, size_t len);

/* ------------------------------------------------------------------ FPGA model */

/* Reference model of the OUT path of fpga/aplay: chunk merge (fx2_out_rd.v), record parser
 * (rec_out.v: sticky error, code 1 = magic, 2 = sequence; once in error every byte is consumed
 * and discarded) and dispatcher. */
typedef void (*pin_aplay_model_line_fn)(void *user, uint32_t tl, const uint8_t *pix, size_t n);
typedef void (*pin_aplay_model_audio_fn)(void *user, uint32_t first_index, const int16_t *lr,
                                         size_t k);

typedef struct {
    int chunk_packets;           /* 0 = 32 */
    int single_ep;
    pin_aplay_model_line_fn on_line;    /* tl, pixels clipped (0x00->0x01, 0xFF->0xFE), n <= 1440 */
    pin_aplay_model_audio_fn on_audio;  /* k = (len - 4) / 4 */
    void *user;
} pin_aplay_model_config_t;

typedef struct {
    pin_aplay_model_config_t cfg;
    uint8_t *q[2];               /* per-endpoint byte queues (EP 0x02, EP 0x06) */
    size_t qlen[2], qcap[2], qoff[2];
    int cur;                     /* endpoint whose chunk is read now */
    size_t chunk_left;
    int st;                      /* parser state */
    uint8_t lo, flags;
    unsigned tag, plen, got;
    uint8_t pay[PIN_APLAY_MAX_PAYLOAD];
    uint8_t pix[PIN_APLAY_LINE_BYTES];
    int16_t smp[2 * (PIN_APLAY_MAX_PAYLOAD / 4)];
    int err, err_code;
    uint8_t seq_exp;
    uint32_t rec_count;          /* records parsed (headers accepted) */
    uint64_t bytes_in;           /* bytes consumed from the endpoints */
} pin_aplay_model_t;

/* Returns 0, or -1 (bad config / out of memory). */
int pin_aplay_model_init(pin_aplay_model_t *m, const pin_aplay_model_config_t *cfg);
void pin_aplay_model_free(pin_aplay_model_t *m);

/* Stream reset (reg 25 b0): clears error, seq8, counters, queued bytes; next chunk = EP 0x02. */
void pin_aplay_model_reset(pin_aplay_model_t *m);

/* Delivers one completed bulk OUT transfer (ep 0x02 or 0x06; a multiple of 512 bytes). Transfers
 * of one endpoint must arrive in order, the two endpoints may be fed in any interleaving; bytes
 * are consumed in chunk-alternation order as soon as they are available. Returns 0, or -1 for a
 * bad ep / length (single_ep: only 0x02). */
int pin_aplay_model_feed(pin_aplay_model_t *m, int ep, const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif
