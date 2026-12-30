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
 * parsed into a script that marvin_script_run.c (the sequencer) executes.
 *
 * This file is the hardware-free half: the parser (marvin_script_parse_args),
 * timecode/duration parsing, the extension -> format table and the help text.
 * marvin_script_eval.[ch] holds the wait-condition evaluation. marvin_api.c wraps
 * these as the public marvin_script_* functions (marvin_api.h).
 */

#ifndef MARVIN_SCRIPT_H
#define MARVIN_SCRIPT_H

#include "../api/marvin_api.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MARVIN_SCRIPT_MAX_CONDS 8

/* HH:MM:SS:FF. sep is the character before FF (':' or ';' for drop-frame). */
typedef struct {
    int h, m, s, f;
    char sep;
} marvin_tc_t;

/* Parses "HH:MM:SS:FF" (two digits each; minutes/seconds 0..59, frames 0..29;
 * ';' or ':' before the frames). Returns 1 on success, else 0 and, if why is
 * not NULL, a short reason. */
int marvin_tc_parse(const char *s, marvin_tc_t *out, char *why, size_t why_cap);
/* "HH:MM:SS:FF" with the original separator. */
void marvin_tc_format(const marvin_tc_t *tc, char *out, size_t cap);
/* <0, 0, >0 like strcmp, field by field (h, m, s, f). */
int marvin_tc_compare(const marvin_tc_t *a, const marvin_tc_t *b);
/* Length in seconds; fps <= 0 means 25. */
double marvin_tc_seconds(const marvin_tc_t *tc, double fps);

typedef enum {
    MARVIN_COND_IDLE = 0,   /* tc = how long the deck has to stay still (state) */
    MARVIN_COND_NOSIGNAL,   /* tc = how long without a signal (state) */
    MARVIN_COND_SIGNAL,     /* tc = how long with a signal, unbroken (state) */
    MARVIN_COND_TIMECODE,   /* tc = the deck timecode to reach (latches) */
    MARVIN_COND_WALLCLOCK,  /* tc = time since the wait started (latches) */
    MARVIN_COND_CAPTURED,   /* tc = length of the open capture's file, frames / fps (latches) */
    MARVIN_COND_TAPE_END,   /* the deck left PLAY by itself (marvin_tapeend.h; latches); no value */
} marvin_cond_kind_t;

typedef struct {
    marvin_cond_kind_t kind;
    marvin_tc_t tc;
} marvin_script_cond_t;

/* Parses a duration: "HH:MM:SS" or "HH:MM:SS:FF" (frames 0 for the short form), or plain: "80s", "1m30s",
 * "2h", "1h2m3s" (h, m, s in that order) or a bare number of seconds ("80"); at most 99:59:59. In the
 * colon forms minutes or seconds over 59 fail with a "did you mean" hint. Returns 1 on success, else 0 and, if why is not NULL, a short reason. */
int marvin_dur_parse(const char *s, marvin_tc_t *out, char *why, size_t why_cap);

/* Parses one wait condition: idle[=DUR], signal[=DUR], nosignal[=DUR],
 * timecode=HH:MM:SS:FF, wallclock=DUR, captured=DUR (see docs/cli.md). */
int marvin_script_cond_parse(const char *tok, marvin_script_cond_t *out, char *why, size_t why_cap);
/* Canonical text: "idle=00:01:00", "nosignal=00:00:30", "timecode=00:14:30:00",
 * "wallclock=00:00:30", "captured=04:00:00:12" (":FF" only when frames are not 0). */
void marvin_script_cond_text(const marvin_script_cond_t *c, char *out, size_t cap);

/* File extension -> formats. out[] is indexed by marvin_kind_t (analog, DV, HDV);
 * a kind the extension cannot be used for gets its default format and its bit
 * set in *unsupported_mask (1 << kind). Returns 0 if the extension is not one
 * of dv avi mov ts m2t mkv (outputs untouched), else 1. ext is without the dot. */
int marvin_script_ext_formats(const char *ext, marvin_format_t out[3], unsigned *unsupported_mask);
/* Copies path to base without its extension if it is one of the known ones;
 * returns the extension (without the dot, lower case in ext_out) or "". */
void marvin_script_split_ext(const char *path, char *base, size_t base_cap, char *ext_out, size_t ext_cap);

typedef enum {
    MARVIN_SSTEP_REW = 0, MARVIN_SSTEP_FF, MARVIN_SSTEP_PLAY, MARVIN_SSTEP_PAUSE, MARVIN_SSTEP_STOP,
    MARVIN_SSTEP_CAPTURE, MARVIN_SSTEP_WAIT, MARVIN_SSTEP_EJECT,
    MARVIN_SSTEP_MODE,      /* --play-mode NAME, --avc-play / --avc-wind OPERAND: mode_opcode, mode_operand
                               (opcode 0: --play-mode slow, the session finds the mode) */
    MARVIN_SSTEP_LIST_MODES, /* --list-play-modes */
    MARVIN_SSTEP_WHERE,      /* --where: the deck's state, timecode and camera, printed */
    MARVIN_SSTEP_SEEK,       /* --seek TC: wind and play to seek_tc, then pause (marvin_locate.h) */
} marvin_sstep_kind_t;

typedef enum {
    MARVIN_SITEM_STEP = 0,  /* an action */
    MARVIN_SITEM_INPUT,
    MARVIN_SITEM_STD,
    MARVIN_SITEM_CONTROL,
    MARVIN_SITEM_SYNC,      /* --sync-mode: value = marvin_sync_mode_t */
} marvin_sitem_kind_t;

typedef struct {
    char path[MARVIN_PATH_MAX]; /* exactly as given ("-" = stdout) */
    char base[MARVIN_PATH_MAX]; /* without a recognised extension */
    char ts_ext[8];             /* "m2t" when the name ended in .m2t (kept for a raw HDV file), else "" */
    int to_stdout;
    marvin_format_t format[3];  /* by marvin_kind_t */
    unsigned warn_mask;         /* kinds whose format fell back to the default because
                                   the extension does not suit them (1 << kind) */
    marvin_aspect_t aspect;
    int split;
    char title[MARVIN_TEXT_MAX];
    int keep_raw;
    int overwrite;
    int deinterlace;            /* marvin_capture_opts_t's format settings */
    int video_quality;
    int pcm_audio, timecode_track;
    int retry;                  /* --retry: marvin_capture_opts_t.retry and its settings (0 = default) */
    int retry_attempts;
    int retry_window_s;
    int retry_preroll_s;
    int retry_trigger;
    int retry_mode;             /* marvin_retry_mode_api_t */
    int retry_storage;          /* marvin_retry_storage_t */
    int retry_ignore_s;         /* --retry-ignore: seconds, 0 = off */
    int retry_wind;             /* --retry-wind: marvin_retry_back_t */
    int slow_play;           /* --double-speed */
    int retry_slow;          /* --retry-slow (0 with --double-speed: everything is slow then) */
    int slow_play_speed;     /* --slow-speed: 0 auto, else a speed menu item (marvin_deck_speed_label) */
} marvin_script_capture_t;

typedef struct {
    marvin_sitem_kind_t kind;
    int step;                   /* index among the actions, -1 for settings */
    marvin_input_t input;       /* INPUT */
    marvin_std_t std;           /* STD */
    marvin_control_t ctl;       /* CONTROL */
    int32_t value;              /* CONTROL; SYNC: marvin_sync_mode_t */
    marvin_sstep_kind_t step_kind; /* STEP */
    marvin_script_capture_t cap; /* STEP: CAPTURE */
    int wait_all;                /* STEP: WAIT: all conditions (--wait-all), else any */
    int nconds;                  /* STEP: WAIT */
    marvin_script_cond_t conds[MARVIN_SCRIPT_MAX_CONDS];
    uint8_t mode_opcode;        /* STEP: MODE: 0xc3 PLAY, 0xc4 WIND */
    uint8_t mode_operand;
    marvin_tc_t seek_tc;        /* STEP: SEEK */
} marvin_script_item_t;

struct marvin_script {
    char device[MARVIN_PATH_MAX];
    int has_device;
    char log_path[MARVIN_PATH_MAX];  /* --log: everything printed also goes into this file ("" none) */
    char raw_samples[MARVIN_PATH_MAX]; /* --write-raw-samples BASE ("" none): marvin_session_set_raw_samples */
    int help;
    int debug;
    int exit_when_done;
    int version;                      /* --version: print the version, nothing else */
    int list_devices;                 /* --list-devices: print the device list, nothing else */
    marvin_script_settings_t initial; /* settings given before the first action (all of them if none) */
    marvin_script_item_t *items;
    int nitems, cap_items;
    int nsteps;
};

/* Parses argv (no program name). On a usage error returns MARVIN_ERR_ARG with a
 * one-line message naming the offending argument. */
marvin_status_t marvin_script_parse_args(int argc, const char *const *argv, marvin_script_t **out,
                                         char *err, size_t err_cap);
void marvin_script_destroy(marvin_script_t *sc);
marvin_script_t *marvin_script_clone(const marvin_script_t *sc);
/* Text of action `step` ("rew", "capture tape01.avi", "wait-any idle=00:01:00,nosignal=00:01:00"). */
marvin_status_t marvin_script_step_description(const marvin_script_t *sc, int step, char *out, size_t cap);
const char *marvin_script_help_text(void);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_SCRIPT_H */
