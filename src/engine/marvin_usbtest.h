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

/*
 * marvin_usbtest - the host side of the USB stress test (MarvinUSBtest), hardware-free: the reference of
 * what the usbtest image generates, the verifier of what arrives, the delivery delay, the rate
 * helpers and meter, the steps, the verdict and the reports.
 *
 * No libusb, no threads, no files, no clock: the caller passes monotonic milliseconds (now_ms).
 * Not thread-safe: one context is used from one thread at a time.
 *
 * Video is the record payload of stream type 3 (records of type 1, as marvin_fpkt delivers them):
 *   0 flags (b0 CUT: no data, b1 burst phase B, b5:4 pattern), 1-4 record counter u32 LE,
 *   5-6 audio sample index u16 LE, 7-9 device time u24 LE (IFCLK uptime bits 31:8), 10.. data.
 * Audio is 64-byte packets: 0x71, status, u16 LE index of the first sample, 15 x (L, R) s16 LE,
 *   L = n[15:0], R = ~{n[7:0], n[15:8]} ^ n[31:16] of the 32-bit sample number n.
 * Both counters start at 0 when the generator starts.
 */
#ifndef MARVIN_USBTEST_H
#define MARVIN_USBTEST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_USBTEST_RTYPE         1u
#define MARVIN_USBTEST_RECORD_HEADER 10u
#define MARVIN_USBTEST_OVERHEAD      12u    /* per record: 2 record header + 10 */
#define MARVIN_USBTEST_DATA_MIN      16u
#define MARVIN_USBTEST_DATA_MAX      3072u
#define MARVIN_USBTEST_RECORD_MAX    (MARVIN_USBTEST_RECORD_HEADER + MARVIN_USBTEST_DATA_MAX)
#define MARVIN_USBTEST_AUDIO_BYTES   64u
#define MARVIN_USBTEST_AUDIO_SAMPLES 15u
#define MARVIN_USBTEST_AUDIO_MAGIC   0x71u
#define MARVIN_USBTEST_CLOCK_HZ      48000000u
#define MARVIN_USBTEST_FAULTS        20u
#define MARVIN_USBTEST_STEP_MS       5000u
#define MARVIN_USBTEST_REGS          11u    /* registers 20-2a */

/* record byte 0 */
#define MARVIN_USBTEST_REC_CUT     0x01u
#define MARVIN_USBTEST_REC_PHASE_B 0x02u
/* audio byte 1 */
#define MARVIN_USBTEST_AUD_CODEC 0x01u      /* codec not ready */
#define MARVIN_USBTEST_AUD_SLOT  0x02u      /* invalid slot */
#define MARVIN_USBTEST_AUD_LOST  0x04u      /* samples lost before this packet */

enum {
    MARVIN_USBTEST_PAT_PRBS = 0,
    MARVIN_USBTEST_PAT_SWITCH = 1,  /* 00 FF 00 FF */
    MARVIN_USBTEST_PAT_COUNT = 2,   /* (counter + i) & 255 */
    MARVIN_USBTEST_PAT_ZERO = 3,
};

/* ---- the generator's reference ---- */

/* n data bytes of the record with this counter. */
void marvin_usbtest_data_fill(uint8_t *data, size_t n, unsigned pattern, uint32_t counter);
/* One record payload into out (MARVIN_USBTEST_RECORD_MAX bytes): returns its length, 10 + data_len, or
 * 10 when flags has CUT. data_len above MARVIN_USBTEST_DATA_MAX is cut to it. flags: CUT | PHASE_B. */
size_t marvin_usbtest_record_build(uint8_t *out, unsigned flags, unsigned pattern, uint32_t counter,
                                   uint16_t sample_index, uint32_t dev_time, size_t data_len);
/* One audio packet of the samples first_sample .. + 14. */
void marvin_usbtest_audio_build(uint8_t out[MARVIN_USBTEST_AUDIO_BYTES], unsigned status, uint32_t first_sample);

/* ---- the verifier ---- */

typedef struct {
    uint64_t received;      /* records / packets seen (the malformed ones too) */
    uint64_t good;          /* intact and new, not CUT */
    uint64_t cut;           /* video: CUT records */
    uint64_t missing;       /* video: records, audio: samples that never arrived (tail included) */
    uint64_t gap_events;
    uint64_t longest_gap;   /* records / samples */
    uint64_t tail_missing;  /* of missing: at the end (marvin_usbtest_finish) */
    uint64_t corrupt;       /* records / packets with a wrong byte */
    uint64_t corrupt_bytes;
    uint64_t bit_errors[8]; /* wrong bits per bit lane */
    int have_first_corrupt;
    uint32_t first_corrupt_pos;     /* record counter / first sample of the packet */
    uint32_t first_corrupt_offset;  /* byte in the record payload / packet */
    uint64_t duplicates;    /* records / packets already passed (duplicate or out of order) */
    uint64_t malformed;     /* video: wrong record type or length (not the configured data length; a CUT
                             * record with data); audio: a rest of under 64 bytes */
    uint64_t bytes;         /* payload bytes fed */
    uint64_t flag_codec, flag_slot, flag_lost;  /* audio: packets with the status bit */
} marvin_usbtest_counts_t;

enum {
    MARVIN_USBTEST_F_MISSING = 1, /* pos: the first missing one, amount: how many */
    MARVIN_USBTEST_F_CUT,         /* pos: the record, amount 1 */
    MARVIN_USBTEST_F_CORRUPT,     /* pos: record / first sample, amount: wrong bytes */
    MARVIN_USBTEST_F_DUPLICATE,   /* pos: record / first sample, amount 1 */
    MARVIN_USBTEST_F_MALFORMED,   /* pos: the expected position, amount: the length */
    MARVIN_USBTEST_F_TAIL,        /* as MISSING, at the end */
};
enum { MARVIN_USBTEST_VIDEO = 0, MARVIN_USBTEST_AUDIO = 1 };

typedef struct {
    uint8_t kind;           /* MARVIN_USBTEST_F_* */
    uint8_t audio;          /* MARVIN_USBTEST_VIDEO / _AUDIO */
    uint64_t now_ms;
    uint32_t pos;
    uint32_t amount;
} marvin_usbtest_fault_t;

typedef struct {
    marvin_usbtest_counts_t video, audio;
    marvin_usbtest_fault_t fault[MARVIN_USBTEST_FAULTS];
    unsigned nfaults;       /* kept */
    uint64_t delay_n;       /* delivery delay jitter, microseconds, over the intact video records */
    uint64_t delay_sum_us;
    uint64_t delay_peak_us;
} marvin_usbtest_stats_t;

/* ---- the delivery delay ---- */

#define MARVIN_USBTEST_DELAY_BUCKETS 10u  /* of 1 s: the sliding window of the minimum, 9 to 10 s */

typedef struct {
    int have;
    uint32_t last24;
    uint64_t last_ms;
    int64_t ticks;          /* the device time, unwrapped, in units of 256 clocks (16/3 us) */
    uint64_t sec[MARVIN_USBTEST_DELAY_BUCKETS];  /* second + 1, 0 empty */
    int64_t min[MARVIN_USBTEST_DELAY_BUCKETS];
} marvin_usbtest_delay_t;

void marvin_usbtest_delay_reset(marvin_usbtest_delay_t *d);
/* A record with device time dev24 arrived at now_ms: its delay above the window's minimum, us.
 * Records in stream order; the clock may wrap any number of times between two calls. */
uint64_t marvin_usbtest_delay_add(marvin_usbtest_delay_t *d, uint32_t dev24, uint64_t now_ms);

/* ---- the verifier's context ---- */

typedef struct {
    uint32_t bytes;
    uint32_t bits[8];
    uint32_t first;         /* offset of the first wrong byte */
} marvin_usbtest_diff_t;

/* A video record whose counter is not the expected one and not proven by its data: decided by the
 * next record. */
typedef struct {
    int valid, cut;
    uint32_t counter, time24;
    uint64_t now_ms;
    marvin_usbtest_diff_t head; /* byte 0 */
    marvin_usbtest_diff_t own;  /* data against its own counter */
    marvin_usbtest_diff_t exp;  /* data against the expected counter */
    uint16_t index;             /* bytes 5-6 */
} marvin_usbtest_pend_t;

/* What the last accepted record said about the unit's clocks, and what has passed since the first. */
typedef struct {
    int valid;
    int confirmed;          /* a later record agreed with the first */
    uint32_t counter, time24;
    uint16_t index;
    uint64_t ticks;         /* device time since the first record, units of 256 clocks */
    int64_t samples;        /* the sample index's advance since then */
} marvin_usbtest_clock_t;

typedef struct {
    unsigned pattern;
    unsigned data_len;      /* data bytes of a record that is not CUT, 0: not known */
    uint32_t next_record;
    uint32_t next_sample;
    marvin_usbtest_pend_t pend;
    marvin_usbtest_delay_t delay;
    uint32_t table[256];
    uint8_t scratch[MARVIN_USBTEST_DATA_MAX];
    marvin_usbtest_stats_t stats;
    /* marvin_usbtest_expect() */
    int expect;
    int burst;
    unsigned audio_period;
    marvin_usbtest_clock_t clock, clock_cand;
    /* marvin_usbtest_set_mark() */
    int marked;
    int past_mark;          /* more had arrived than the unit said it made */
    uint32_t mark_records, mark_samples;
} marvin_usbtest_t;

/* pattern, data_len: what registers 20 and 21-22 were set to (data_len 0: not known, any length). With it,
 * a record with another length, or a CUT one with data, is malformed; it still takes its place when its
 * counter is the expected one or proven by its data. */
void marvin_usbtest_init(marvin_usbtest_t *ctx, unsigned pattern, unsigned data_len);
/* The rest of the generator's settings, after init: with them the record header is checked too. burst 0:
 * the phase bit must be 0; audio_period (clocks per sample, 0: audio off) and the record's device time:
 * the time must not run backwards or jump; the sample index must have advanced since the first record as
 * the time says (one clock drives both, so it never drifts; off: stay 0). A record that does not is
 * corrupt. */
void marvin_usbtest_expect(marvin_usbtest_t *ctx, int burst, unsigned audio_period);
/* The end of the window that is judged, while the generator goes on: the unit's record and sample counters
 * (registers 38-3b, 3c-3f) as read with nothing newer processed. From here on records and samples at or
 * past the mark are not counted, and nothing past it is missing. marvin_usbtest_finish with the same numbers
 * once marvin_usbtest_passed (or waiting is over). */
void marvin_usbtest_set_mark(marvin_usbtest_t *ctx, uint32_t records, uint32_t samples);
/* 1 when everything up to the mark has arrived or is counted missing (audio 0: only the records). */
int marvin_usbtest_passed(const marvin_usbtest_t *ctx, int audio);
/* A new run (generator restarted): everything back to zero, pattern, data_len and expect kept. */
void marvin_usbtest_reset(marvin_usbtest_t *ctx);
/* One record (marvin_fpkt's callback arguments). The stream type is not checked. */
void marvin_usbtest_on_record(marvin_usbtest_t *ctx, unsigned stream, unsigned rtype, const uint8_t *payload,
                              unsigned len, uint64_t now_ms);
/* Any whole number of 64-byte packets. */
void marvin_usbtest_on_audio(marvin_usbtest_t *ctx, const uint8_t *data, size_t len, uint64_t now_ms);
/* After the last data, once: what the unit generated up to the end or the mark (samples 0 with audio
 * off); what is not there is counted missing. */
void marvin_usbtest_finish(marvin_usbtest_t *ctx, uint32_t records_generated, uint32_t samples_generated,
                           uint64_t now_ms);

/* ---- rates and registers ---- */

/* The rate word (record bytes per clock x 65536) for a rate on the wire in MB/s (1e6 bytes):
 * rounded, 0..65535. Independent of the record length. */
uint16_t marvin_usbtest_rate_word(double wire_mbs);
double marvin_usbtest_wire_mbs(uint16_t rate_word);
/* Data bytes per record for a wire rate at one record per 64 us, 16..3072. */
unsigned marvin_usbtest_record_len(double wire_mbs);

typedef struct {
    unsigned pattern;           /* 0..3 */
    int audio, flat_out, burst;
    unsigned data_len;          /* 16..3072 */
    uint16_t rate_a, rate_b;
    unsigned records_a, records_b;  /* per phase, 1..256 */
    unsigned audio_period;      /* clocks per sample, 1..65536 (1000: 48 kHz) */
} marvin_usbtest_gen_cfg_t;

/* The bytes for registers 20..2a; values out of range are clamped. */
void marvin_usbtest_regs(const marvin_usbtest_gen_cfg_t *c, uint8_t out[MARVIN_USBTEST_REGS]);

/* ---- the rate meter ---- */

#define MARVIN_USBTEST_METER_BUCKETS 100u  /* of 10 ms */

typedef struct {
    int started;
    uint64_t t0, last_ms, total, first_bytes;
    uint64_t cur;               /* bucket number since t0 */
    uint64_t bucket[MARVIN_USBTEST_METER_BUCKETS];
    uint64_t sum1s, sum100ms, peak1s, peak100ms;
} marvin_usbtest_meter_t;

void marvin_usbtest_meter_reset(marvin_usbtest_meter_t *m);
void marvin_usbtest_meter_add(marvin_usbtest_meter_t *m, size_t bytes, uint64_t now_ms);
/* MB/s. The average runs from the first call to the last (the first call's bytes not counted). The
 * peaks are the most bytes in 1 s / 100 ms (in steps of 10 ms) over that time. */
double marvin_usbtest_meter_avg(const marvin_usbtest_meter_t *m);
double marvin_usbtest_meter_peak_1s(const marvin_usbtest_meter_t *m);
double marvin_usbtest_meter_peak_100ms(const marvin_usbtest_meter_t *m);

/* ---- steps, results, verdict ---- */

typedef struct {
    double wire_mbs;            /* 0: flat out */
    const char *stands_for;
} marvin_usbtest_step_t;

/* The default steps; *n their number. */
const marvin_usbtest_step_t *marvin_usbtest_steps(size_t *n);

typedef struct {
    /* what ran */
    double wire_mbs;            /* the step's rate, 0: flat out */
    unsigned data_len, pattern;
    int burst;
    unsigned audio_period;      /* clocks per sample, 0: audio off */
    unsigned duration_ms;
    unsigned stall_ms, stall_every_ms;  /* forced stall (0: none) */
    int i2c_load;
    int cpu_route;              /* 1: the video comes on both endpoints (the audio through the FX2) */
    int incomplete;             /* a device error, or no mark: the window was not judged */
    char not_made[128];         /* "" or what the generator did not make as asked (a fail) */
    uint64_t start_ms;          /* now_ms at the step's start: fault times are shown from here */
    char start_wall[32];        /* wall-clock text of the start ("" unknown) */
    /* rate measured */
    double avg_mbs, peak_1s_mbs, peak_100ms_mbs;
    /* the verifier's counts (marvin_usbtest_t.stats) */
    marvin_usbtest_stats_t v;
    /* transport (marvin_fpkt) */
    uint64_t packets_lost, crc_errors, bad_headers, framing_errors;
    /* records the unit dropped whole in this step */
    uint32_t unit_dropped;      /* its own counter, common registers 10-13 (the step's difference) */
    int have_unit_dropped;      /* the register was read */
    uint64_t header_dropped;    /* the sum of the packet headers' counts (they saturate at 63): used, and the
                                 * split between USB and unit marked approximate, without the register */
    /* the unit */
    uint64_t fillq[4];          /* video packets per fill quartile */
    unsigned fifo_high_water;   /* bytes, register 30 */
    unsigned fifo_bytes;        /* the FIFO's size, 0: not known */
    double unit_wait_ms;        /* register 32 */
    uint32_t unit_cut, unit_records, unit_samples;  /* registers 34, 38, 3c */
    /* the host */
    int audio_ring_pct;         /* AUDIO STATUS high-water, percent, -1 not known */
    int host_ring_pct;          /* -1 not known */
    uint64_t host_dropped;      /* transfers this computer threw away (its ring was full) */
    double read_gap_ms, queue_empty_ms, event_gap_ms;
    uint64_t ep_bytes[2];       /* EP 0x82, EP 0x86 */
    unsigned usb_errors;
    char usb_error[64];         /* the first one ("" none) */
} marvin_usbtest_result_t;

/* Zeros, the percentages -1. */
void marvin_usbtest_result_init(marvin_usbtest_result_t *r);

enum { MARVIN_USBTEST_PASS = 0, MARVIN_USBTEST_MARGINAL, MARVIN_USBTEST_FAIL, MARVIN_USBTEST_NODATA,
       MARVIN_USBTEST_INCOMPLETE };

typedef struct {
    int verdict;                /* MARVIN_USBTEST_PASS .. _INCOMPLETE */
    int exit_code;              /* of the verdict; the program puts its own exit code here (JSON) */
    int step;                   /* the step that decided, -1 none */
    double clean_up_to_mbs;     /* the highest paced rate clean with all below it, 0 none */
    char reason[200];
} marvin_usbtest_verdict_t;

int marvin_usbtest_verdict(const marvin_usbtest_result_t *r, size_t n, marvin_usbtest_verdict_t *out);
/* 0 pass, 4 fail, 5 no data or incomplete, 6 marginal (1 usage, 2 device, 130 Ctrl-C are the program's). */
int marvin_usbtest_exit_code(int verdict);
const char *marvin_usbtest_verdict_name(int verdict);  /* "pass", "marginal", "fail", "no data", "incomplete" */

/* ---- reports ----
 * As snprintf: at most cap bytes are written, always ended with 0 when cap > 0; returns the length
 * the whole text needs (without the 0). */

/* One compact line plus indented detail lines, each ended with '\n'. */
size_t marvin_usbtest_report_step(const marvin_usbtest_result_t *r, char *buf, size_t cap);
/* One compact line per step and the verdict line. */
size_t marvin_usbtest_report_summary(const marvin_usbtest_result_t *r, size_t n, const marvin_usbtest_verdict_t *v,
                                     char *buf, size_t cap);

typedef struct {
    const char *version, *unit, *firmware, *image, *os, *libusb, *controller, *speed;  /* NULL: unknown */
    const char *power_plan, *thread_boost;
    int hub_depth, other_devices;   /* -1: unknown */
} marvin_usbtest_info_t;  /* no serial numbers */

/* A JSON string with its quotes. */
size_t marvin_usbtest_json_string(const char *s, char *buf, size_t cap);
/* The whole run ("schema": 1). info may be NULL. */
size_t marvin_usbtest_json(const marvin_usbtest_info_t *info, const marvin_usbtest_result_t *r, size_t n,
                           const marvin_usbtest_verdict_t *v, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_USBTEST_H */
