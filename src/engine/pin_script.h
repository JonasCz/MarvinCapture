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
 * The command-line language of docs/cli.md: a left-to-right list of settings
 * and actions ("--rew --wait --play --capture tape.avi --wait ..."),
 * parsed into a script that pin_script_run.c (the sequencer) executes.
 *
 * This file is the hardware-free half: the parser (pin_script_parse_args),
 * timecode/duration parsing, the extension -> format table and the help text.
 * pin_script_eval.[ch] holds the wait-condition evaluation. pin_api.c wraps
 * these as the public pin_script_* functions (pin_api.h).
 */

#ifndef PIN_SCRIPT_H
#define PIN_SCRIPT_H

#include "../api/pin_api.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PIN_SCRIPT_MAX_CONDS 8

/* HH:MM:SS:FF. sep is the character before FF (':' or ';' for drop-frame). */
typedef struct {
    int h, m, s, f;
    char sep;
} pin_tc_t;

/* Parses "HH:MM:SS:FF" (two digits each; minutes/seconds 0..59, frames 0..29;
 * ';' or ':' before the frames). Returns 1 on success, else 0 and, if why is
 * not NULL, a short reason. */
int pin_tc_parse(const char *s, pin_tc_t *out, char *why, size_t why_cap);
/* "HH:MM:SS:FF" with the original separator. */
void pin_tc_format(const pin_tc_t *tc, char *out, size_t cap);
/* <0, 0, >0 like strcmp, field by field (h, m, s, f). */
int pin_tc_compare(const pin_tc_t *a, const pin_tc_t *b);
/* Length in seconds; fps <= 0 means 25. */
double pin_tc_seconds(const pin_tc_t *tc, double fps);

typedef enum {
    PIN_COND_IDLE = 0,      /* tc = how long the deck has to stay still (state) */
    PIN_COND_NOSIGNAL,      /* tc = how long without a signal (state) */
    PIN_COND_SIGNAL,        /* tc = how long with a signal, unbroken (state) */
    PIN_COND_TIMECODE,      /* tc = the deck timecode to reach (latches) */
    PIN_COND_WALLCLOCK,     /* tc = time since the wait started (latches) */
    PIN_COND_CAPTURED,      /* tc = length of the open capture's file, frames / fps (latches) */
    PIN_COND_TAPE_END,      /* the deck left PLAY by itself (pin_tapeend.h; latches); no value */
} pin_cond_kind_t;

typedef struct {
    pin_cond_kind_t kind;
    pin_tc_t tc;
} pin_script_cond_t;

/* Parses a duration: "HH:MM:SS" or "HH:MM:SS:FF" (frames 0 for the short form), or plain: "80s", "1m30s",
 * "2h", "1h2m3s" (h, m, s in that order) or a bare number of seconds ("80"); at most 99:59:59. In the
 * colon forms minutes or seconds over 59 fail with a "did you mean" hint. Returns 1 on success, else 0 and, if why is not NULL, a short reason. */
int pin_dur_parse(const char *s, pin_tc_t *out, char *why, size_t why_cap);

/* Parses one wait condition: idle[=DUR], signal[=DUR], nosignal[=DUR],
 * timecode=HH:MM:SS:FF, wallclock=DUR, captured=DUR (see docs/cli.md). */
int pin_script_cond_parse(const char *tok, pin_script_cond_t *out, char *why, size_t why_cap);
/* Canonical text: "idle=00:01:00", "nosignal=00:00:30", "timecode=00:14:30:00",
 * "wallclock=00:00:30", "captured=04:00:00:12" (":FF" only when frames are not 0). */
void pin_script_cond_text(const pin_script_cond_t *c, char *out, size_t cap);

/* File extension -> formats. out[] is indexed by pin_kind_t (analog, DV, HDV);
 * a kind the extension cannot be used for gets its default format and its bit
 * set in *unsupported_mask (1 << kind). Returns 0 if the extension is not one
 * of dv avi mov ts m2t mkv (outputs untouched), else 1. ext is without the dot. */
int pin_script_ext_formats(const char *ext, pin_format_t out[3], unsigned *unsupported_mask);
/* Copies path to base without its extension if it is one of the known ones;
 * returns the extension (without the dot, lower case in ext_out) or "". */
void pin_script_split_ext(const char *path, char *base, size_t base_cap, char *ext_out, size_t ext_cap);

typedef enum {
    PIN_SSTEP_REW = 0, PIN_SSTEP_FF, PIN_SSTEP_PLAY, PIN_SSTEP_PAUSE, PIN_SSTEP_STOP,
    PIN_SSTEP_CAPTURE, PIN_SSTEP_WAIT, PIN_SSTEP_EJECT,
    PIN_SSTEP_MODE,         /* --play-mode NAME, --avc-play / --avc-wind OPERAND: mode_opcode, mode_operand
                               (opcode 0: --play-mode slow, the session finds the mode) */
    PIN_SSTEP_LIST_MODES,   /* --list-play-modes */
    PIN_SSTEP_WHERE,        /* --where: the deck's state, timecode and camera, printed */
    PIN_SSTEP_SEEK,         /* --seek TC: wind and play to seek_tc, then pause (pin_locate.h) */
} pin_sstep_kind_t;

typedef enum {
    PIN_SITEM_STEP = 0,     /* an action */
    PIN_SITEM_INPUT,
    PIN_SITEM_STD,
    PIN_SITEM_CONTROL,
    PIN_SITEM_SYNC,         /* --sync-mode: value = pin_sync_mode_t */
} pin_sitem_kind_t;

typedef struct {
    char path[PIN_PATH_MAX];    /* exactly as given ("-" = stdout) */
    char base[PIN_PATH_MAX];    /* without a recognised extension */
    char ts_ext[8];             /* "m2t" when the name ended in .m2t (kept for a raw HDV file), else "" */
    int to_stdout;
    pin_format_t format[3];     /* by pin_kind_t */
    unsigned warn_mask;         /* kinds whose format fell back to the default because
                                   the extension does not suit them (1 << kind) */
    pin_aspect_t aspect;
    int split;
    char title[PIN_TEXT_MAX];
    int keep_raw;
    int overwrite;
    int deinterlace;            /* pin_capture_opts_t's format settings */
    int video_quality;
    int pcm_audio, timecode_track;
    int retry;                  /* --retry: pin_capture_opts_t.retry and its settings (0 = default) */
    int retry_attempts;
    int retry_window_s;
    int retry_preroll_s;
    int retry_trigger;
    int retry_mode;             /* pin_retry_mode_api_t */
    int retry_storage;          /* pin_retry_storage_t */
    int retry_ignore_s;         /* --retry-ignore: seconds, 0 = off */
    int retry_wind;             /* --retry-wind: pin_retry_back_t */
    int slow_play;           /* --double-speed */
    int retry_slow;          /* --retry-slow (0 with --double-speed: everything is slow then) */
    int slow_play_speed;     /* --slow-speed: 0 auto, else a speed menu item (pin_deck_speed_label) */
} pin_script_capture_t;

typedef struct {
    pin_sitem_kind_t kind;
    int step;                   /* index among the actions, -1 for settings */
    pin_input_t input;          /* INPUT */
    pin_std_t std;              /* STD */
    pin_control_t ctl;          /* CONTROL */
    int32_t value;              /* CONTROL; SYNC: pin_sync_mode_t */
    pin_sstep_kind_t step_kind; /* STEP */
    pin_script_capture_t cap;   /* STEP: CAPTURE */
    int wait_all;               /* STEP: WAIT: all conditions (--wait-all), else any */
    int nconds;                 /* STEP: WAIT */
    pin_script_cond_t conds[PIN_SCRIPT_MAX_CONDS];
    uint8_t mode_opcode;        /* STEP: MODE: 0xc3 PLAY, 0xc4 WIND */
    uint8_t mode_operand;
    pin_tc_t seek_tc;           /* STEP: SEEK */
} pin_script_item_t;

struct pin_script {
    char device[PIN_PATH_MAX];
    int has_device;
    char log_path[PIN_PATH_MAX];    /* --log: everything printed also goes into this file ("" none) */
    char raw_samples[PIN_PATH_MAX]; /* --write-raw-samples BASE ("" none): pin_session_set_raw_samples */
    int help;
    int debug;
    int exit_when_done;
    int version;                    /* --version: print the version, nothing else */
    int list_devices;               /* --list-devices: print the device list, nothing else */
    pin_script_settings_t initial;  /* settings given before the first action (all of them if none) */
    pin_script_item_t *items;
    int nitems, cap_items;
    int nsteps;
};

/* Parses argv (no program name). On a usage error returns PIN_ERR_ARG with a
 * one-line message naming the offending argument. */
pin_status_t pin_script_parse_args(int argc, const char *const *argv, pin_script_t **out,
                                   char *err, size_t err_cap);
void pin_script_destroy(pin_script_t *sc);
pin_script_t *pin_script_clone(const pin_script_t *sc);
/* Text of action `step` ("rew", "capture tape01.avi", "wait-any idle=00:01:00,nosignal=00:01:00"). */
pin_status_t pin_script_step_description(const pin_script_t *sc, int step, char *out, size_t cap);
const char *pin_script_help_text(void);

#ifdef __cplusplus
}
#endif

#endif /* PIN_SCRIPT_H */
