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
 * Full definition of `struct pin_session` (pin_api.h only forward-declares
 * pin_session_t as opaque). Shared between pin_session.c (which owns the
 * worker thread and every state transition) and pin_preview.c (which needs
 * to reach into the same struct for its own mutex/fields without going
 * through the public pin_preview_* API from inside the engine). Nothing
 * outside src/engine and src/api/pin_api.c includes this header.
 */

#ifndef PIN_SESSION_PRIV_H
#define PIN_SESSION_PRIV_H

#include "pin_retry.h"
#include "pin_drop_log.h"
#include "pin_playdir.h"
#include "pin_tapeend.h"
#include "pin_devbuf.h"
#include "../api/pin_api.h"
#include "../core/pinnacle_device.h"
#include "../core/pinnacle_lock.h"
#include "../core/pinnacle_1394.h"
#include "../core/pinnacle_analog.h"
#include "../core/pinnacle_bringup.h"
#include "pin_asrc.h"
#include "pin_dvlink.h"
#include "pin_dvunits.h"
#include "../sinks/pin_sink.h"
#include "../sinks/pin_writer.h"
#include "pin_deck.h"
#include "pin_scene.h"
#include "pin_split.h"
#include "pin_holdback.h"
#include "pin_fmtwatch.h"
#include "pin_tapesys.h"
#include "hdv_aux.h"
#include "pin_estimate.h"
#include "pin_naming.h"
#include "pin_preview.h"
#include "pin_hdv_audio.h"
#include "pin_audio_resample.h"
#include "pin_monbuf.h"
#include "pin_closer.h"
#include "dv_slow.h"
#include "pin_slowtry.h"

#include <pthread.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- worker command mailbox ---------------------------------------------
 * One command at a time: the API calls return once it is posted, not done. A
 * command posted while another still waits for the worker first waits a moment
 * for the worker to take that one (post_cmd() in pin_session.c), and is refused
 * with PIN_ERR_STATE if it does not; it never overwrites it. A new input
 * replaces an input switch that has not been taken yet (only the last one
 * matters), and closing replaces anything.
 */
typedef enum {
    PIN_CMD_NONE = 0,
    PIN_CMD_SET_INPUT,
    PIN_CMD_CAPTURE_START,
    PIN_CMD_CAPTURE_STOP,
    PIN_CMD_DECK,
    PIN_CMD_CLOSE,
} pin_cmd_kind_t;

typedef struct {
    pin_cmd_kind_t kind;
    pin_input_t input;
    pin_capture_opts_t capture;
    int overwrite;
    pin_deck_cmd_t deck_cmd;
    pin_stop_deck_t stop_deck;    /* CAPTURE_STOP: who stops the deck */
    uint8_t deck_raw[8];          /* DECK: a command given as AV/C bytes (pin_session_deck_bytes()), */
    unsigned deck_raw_len;        /* 0 = deck_cmd */
    int deck_raw_retries;
    int pending;
} pin_cmd_t;

/* Frames with errors that went into the file close to each other (one log line). */
typedef struct {
    uint64_t frames, video, audio, missing, worst;  /* damaged DIF blocks; the most in one frame */
    unsigned empty, good;       /* nearly empty frames; good frames since the last with errors */
    char from[40], to[40];      /* "at <timecode>" */
} err_run_t;

struct pin_session {
    /* PIN_PATH_MAX, not PIN_NAME_MAX: a "replay:<file>" id embeds a whole
     * file path, which can exceed PIN_NAME_MAX (64) easily. This is purely
     * an internal buffer size -- the frozen pin_device_info_t.id field
     * really is PIN_NAME_MAX, so a long replay path shown by pin_enumerate()
     * is still truncated there (see pin_api.c's pin_enumerate()); only the
     * id string passed directly to pin_open(), which the ABI leaves
     * unbounded (a plain `const char *`), needs to survive intact here. */
    char device_id[PIN_PATH_MAX];
    int opened_by_id;             /* pin_open() was given the unit's id (pin_devsel_is_explicit_id):
                                     nothing looks at the other units (no probe, no open) */
    pinnacle_device_t dev;
    pinnacle_lock_t *lock;
    int lock_deferred;            /* the lock is taken by the worker once another holder in this
                                     process has let the unit go (pin_handover.h) */

    pthread_t worker_thread;
    int worker_started;
    volatile int worker_stop;     /* ask the whole session to shut down */
    volatile int loop_stop;       /* ask just the current stream/analog loop to return */

    pthread_mutex_t mtx;          /* guards everything below except *_atomic-documented fields */
    const char *volatile mtx_where; /* pin_session_lock()'s caller holding mtx now, NULL: none */
    double mtx_t0;                /* when it took it */

    pin_cmd_t cmd;
    pthread_cond_t cmd_posted;    /* worker wakes when a command lands */
    pthread_cond_t cmd_idle;      /* signalled when cmd.kind goes back to NONE */

    /* status */
    pin_state_t state;
    pin_status_t last_error;
    char error_text[PIN_PATH_MAX]; /* full text for the error event; the status snapshot gets a truncated copy */
    pin_input_t input;
    pin_kind_t stream_kind;
    int signal, is_60hz, width, height, dar_num, dar_den;
    pin_std_t detected_std;
    pin_deck_state_t deck;
    int deck_busy;
    char timecode[16];
    char rec_datetime[32];
    int tape_percent;
    int scene;
    char current_file[PIN_PATH_MAX];
    double elapsed_s, idle_s;
    uint64_t frames, frames_dropped, frames_damaged, lost_blocks, ts_errors;
    double captured_s;          /* playing time of the video units that went into a file */
    uint64_t bytes_written, writer_backlog, writer_backlog_max;
    uint64_t write_dropped;     /* video units the writer queue refused, see pin_status_snapshot_t */
    uint64_t clip_write_dropped;  /* the same for the open file */
    uint64_t frames_unlocked;     /* analog: frames written while the decoder was unlocked (no signal,
                                     snow: pin_status_snapshot_t.frames_unlocked) */
    uint64_t clip_frames_unlocked; /* the same for the open file */
    int video_unlocked;           /* analog: the latest frame came while the decoder was unlocked */
    /* analog, why a slot shows the frame before (pin_status_snapshot_t, "Frame counters by cause") */
    uint64_t frames_unlocked_rep;   /* the frame before repeated: policy, or no usable frame (in frames_unlocked) */
    uint64_t frames_lost_transfer;  /* no frame for the slot, data was lost on the way meanwhile */
    uint64_t hdv_lost;              /* HDV: pictures data was lost of on the way (DV: drops.n[PIN_DROP_TRANSIT]) */
    FILE *rescue;                   /* the output file failed with tape still held for a retry: that goes here (rescue_open()) */
    char rescue_path[PIN_PATH_MAX]; /* ... "" none in this capture */
    uint64_t rescue_units;
    int rescue_failed;
    int finishing;                  /* finish_file() lets the held tape go with the lock released in between:
                                       nothing that arrives now belongs to the capture any more */
    uint64_t test_units;            /* test seam PIN_TEST_RETRY_DAMAGE: pictures the capture got so far */
    uint64_t audio_fill_total;      /* audio samples filled for lost records */
    uint64_t audio_jumps_total;     /* audio gaps too long to fill */
    uint64_t ana_seen_fill, ana_seen_jumps; /* the stream's counters at the last tick */
    /* the totals stop counting when a capture ends (pin_status_snapshot_t.counters_frozen) until
     * the next capture or input switch; counters_t0 = when they last started */
    int counters_frozen;
    int counters_reset;             /* they last started at pin_reset_counters() */
    double counters_t0;
    int64_t capture_end_time;       /* time(NULL) when the last capture ended */
    /* frames and frames with errors per bucket of PIN_ERRWIN_BUCKET frames, the newest at errwin_head */
#define PIN_ERRWIN_BUCKET 125
#define PIN_ERRWIN_BUCKETS 73
    uint32_t errwin_f[PIN_ERRWIN_BUCKETS], errwin_e[PIN_ERRWIN_BUCKETS];
    uint32_t errwin_ev[PIN_ERRWIN_BUCKETS], errwin_ea[PIN_ERRWIN_BUCKETS];  /* DV / HDV: video, audio errors */
    unsigned errwin_head;
    uint64_t audio_write_dropped; /* audio blocks it refused (analog), logged at the end */
    /* error stats (see dv_error.h / hdv_error.h): total = since capture start
     * (or session start while not capturing), clip = since the current file
     * opened. frames / frames_dropped above are the totals' other two. */
    uint64_t frames_error;
    uint64_t clip_frames, clip_frames_error, clip_frames_dropped;
    /* DV / HDV: of frames_error those with video errors and those with audio errors (some have both) */
    uint64_t frames_error_v, frames_error_a, clip_frames_error_v, clip_frames_error_a;
    /* DV: blocks and bad blocks per drum head, [video, audio][head A, head B] (dv_error.h) */
    uint64_t head_blocks[2][2], head_bad[2][2], clip_head_blocks[2][2], clip_head_bad[2][2];
    /* HDV to MOV / MKV: the files' own counts (sink_hdvmux: frames re-encoded or with audio
     * silenced, frames repeated for lost pictures) of the files closed so far; the open file's
     * are asked from its sink. Its units are not "with error" at arrival. */
    uint64_t sinkf_error, sinkf_error_v, sinkf_error_a, sinkf_repeated;
    uint64_t err_video_blocks, err_audio_blocks, err_missing_blocks;
    /* why frames were dropped, for the log (log_drop(), the summary at a capture's end); reset
     * with the counters above */
    pin_drop_counts_t drops;
    pin_playdir_t playdir;      /* DV/HDV: is the deck playing forward (its own rewind at the tape end is not tape) */
    unsigned drop_lines;        /* log lines written about drops since then (capped) */
    int dv_prev_tape_err;       /* DV: the last frame to arrive had tape errors (STA / audio) */
    unsigned err_lines;         /* log lines about error frames written since then (capped) */
    err_run_t err_run;          /* the frames with errors that went into the file last, not logged yet */
    uint64_t cnt_log_frames, cnt_log_err, cnt_log_drop; /* counters at the last "counters" line */
    double cnt_log_t;           /* when that line was written */
    uint64_t bytes_closed;     /* bytes of this capture's finished files (bytes_written is the open one) */
    uint64_t files_closed;      /* this capture's files handed to the closer that got a video unit */
    int hdv_loss_pending;       /* HDV: the DBC said data was lost since the last picture; the next
                                   picture to arrive held it (dv_on_loss()) */
    pin_rate_window_t rate_win; /* last 10 minutes of (time, total bytes) for the measured rate */
    double rate_saved_s;        /* when the FFV1 rate was last saved to the settings */
    double rate_save_bph;       /* an FFV1 rate to save, written off the lock (rate_flush()); 0 none */
    double ffv1_learned_bph;    /* core.ffv1_bytes_per_hour, 0 = none */
    int ffv1_learned_loaded;
    int hdv_err_reset;          /* restart the HDV continuity tracking at the next unit */
    /* HDV format, from what the stream says (hdv_error_analyze()); the sinks get these,
     * 1080i 16:9 top field first is assumed only until they are known */
    int hdv_seq_w, hdv_seq_h;   /* last HDV sequence header seen (0 = none yet) */
    int hdv_fps_num, hdv_fps_den;   /* its frame rate (with the sequence extension's) */
    int hdv_dar_num, hdv_dar_den;   /* its display aspect ratio (0 = none or reserved code) */
    int hdv_seqext_seen;        /* a sequence extension was seen: */
    int hdv_progressive;        /* its progressive_sequence */
    int hdv_bff;                /* the last interlaced picture was bottom field first */
    float audio_peak_db[2], audio_rms_db[2];
    float audio_peak_acc[2]; /* linear peak since the last status read (valid if audio_peak_acc_n) */
    int audio_peak_acc_n;    /* blocks metered since the last status read */
    double audio_meter_t;   /* monotonic seconds of the last metered block; 0 = none yet */

    pin_std_t requested_std;
    pin_aspect_t aspect_override;

    /* what the session is doing / waiting for, for pin_status_snapshot_t.detail */
    char step_text[PIN_TEXT_MAX]; /* current bring-up step (PREPARING, or re-scanning) */
    int progress_pct;             /* of that step, or -1 */
    double prepare_start_s;       /* when PREPARING began (progress bar runs on elapsed time) */
    int camera_present;           /* DV/HDV: 1 answered on the bus, 0 none, -1 n/a or unknown */
    int reconnecting;             /* DV/HDV: re-scanning the bus after a topology change */
    int dv_rescan;                /* DV/HDV: worker should leave the read loop and re-scan */
    double stream_start_s;        /* DV/HDV: when the current bus pass began */
    int dv_rescan_retries;        /* camera on the bus but silent: bounded re-scans */
    /* analog picture controls and line-in gain as the user set them. Applied by
     * the worker thread only (do_run_analog / analog_tick): the command channel
     * is one request/reply pipe, so concurrent I2C from a UI thread can swap
     * replies with the worker's own. They also survive an input switch. */
    pinnacle_picture_t want_picture;
    int want_gain_db10;
    int ctl_dirty_picture, ctl_dirty_gain;
    int ctl_dirty_policy;         /* PIN_CTL_UNLOCKED changed: the worker hands the source the policy */
    int analog_restart;           /* analog: the standard changed; restart video at the target */
    pinnacle_std_t analog_target_std;
    /* analog: the analog source is open (its image running, decoder and codec initialised) and
     * the device was left in that state: an input switch to the other analog input only
     * needs the decoder input changed. Cleared whenever the image may have changed. */
    int analog_valid;
    /* the software decoder options (PIN_CTL_DECODER .. PIN_CTL_COUNT - 1 as the user set them),
     * kept for the analog source (araw) */
    int sw_opts[PIN_CTL_COUNT - PIN_CTL_DECODER];
    int decoder_restart;          /* analog: the decoder choice changed; bring the input up again */

    /* our firmware and the mode's FPGA image on the unit (pinnacle_bringup.h; worker thread) */
    pinnacle_bringup_t bu;
    int bu_open;
    /* the DV / HDV link over the dv image (worker thread; NULL while not in DV) */
    pin_dvlink_t *dvlink;
    /* the analog source (pin_asrc.h): the registered ops (NULL: no analog input in this build) and
     * the open source's state */
    const pin_asrc_ops_t *asrc;
    void *asrc_ctx;
    int analog_raw;               /* the open source runs araw (else acap) */
    int analog_sw_at_open;        /* PIN_CTL_DECODER when the source was opened (a change: a new bring-up) */
    int analog_bff;               /* PIN_CTL_FIELD_ORDER when the source was opened (likewise) */
    int analog_full;              /* PIN_CTL_SW_FULL_FRAME when the source was opened (likewise; matters with araw) */
    /* at open: araw is offered on this unit (pinnacle_mode_image) and the software decoder library
     * is loaded (-1: not looked for yet); with the decoder choice, the input and the standard they say which image the
     * user's choices ask for (analog_image_current_locked()) */
    int analog_araw_offered, analog_swdec_loaded;
    pin_anacap_policy_t conceal;  /* the concealment policy (settings [Analog], pin_set_analog_conceal) */
    pin_anacap_stats_t analog_stats; /* the source's counters, copied by the worker (analog_tick) */
    int analog_stats_valid;
    int analog_gain_live;            /* the software decoder's automatic video gain, dB * 10 (analog_tick) */
    int analog_gain_valid;           /* analog_gain_live is current (software decoder, auto gain, running) */
    int analog_peak_now, analog_peak_recent; /* the software decoder's levels; 0 = none (analog_tick) */
    pin_asrc_hostbuf_t analog_hb;    /* the source's host buffer (analog_tick), valid when .valid */
    /* the unit's own buffers over the last 5 minutes of frames (pin_devbuf.h; fed by analog_tick and the
     * dv loop about once a second): kind 0 none, 1 analog, 2 dv; pos a frame position that never goes
     * back (count = the stream counter it follows, which may restart) */
    pin_devbuf_t devbuf;
    int devbuf_kind, devbuf_60hz;
    uint64_t devbuf_pos, devbuf_count;
    double devbuf_t;
    pin_rate_window_t usb_rate;     /* (time, bytes read from the unit) of the stream, fed with devbuf */
    pinnacle_analog_config_t analog_cfg;   /* as the source was opened / last changed */
    unsigned analog_width, analog_height;

    /* capture pipeline (only valid while CAPTURING) */
    pin_capture_opts_t capture_opts;
    pin_writer_t *writer;
    unsigned writer_gen;            /* counts writers started; never 0 once one is */
    unsigned repeat_gen;            /* analog: the writer that took frame repeat_index (0 none) */
    uint32_t repeat_index;
    /* analog: frames and audio samples the current writer took, to level the file's two streams
     * when it ends (level_analog_file(), pin_av_level.h) */
    uint64_t av_frames, av_samples;
    pin_sink_t *sink;             /* the writer's consumer writes to this one (its user pointer) */
    pin_closer_t *closer;         /* finishes the files handed over (pin_closer.h) */
    pin_format_t active_format;
    unsigned scene_index;         /* 1-based */
    uint64_t unit_index;
    pin_scene_detector_t scene_det;
    hdv_auxv_reader_t auxv;       /* scene_feed_hdv(): AUX-V of the units as they go to the file */
    int hdv_aux_pid;              /* its PID by the last PMT, -1 not named */
    int auxv_wait;                /* the record auxv_rec of unit auxv_idx waits for its pack */
    pin_scene_record_t auxv_rec;
    long auxv_idx;
    int auxv_tc;                  /* > 0: AUX-V has the timecode (GOPs without it left) */
    int scene_det_ready;
    unsigned opts_scene_split_window;
    int hdv_await_gop;       /* HDV capture: nothing written until a GOP (sequence header) arrives */
    int hdv_gate_lossy;      /* the pictures that gate drops are lost ones (after a format change),
                                not from before the capture's or pass's start */
    int stream_kind_known;   /* first frame/GOP seen: DV-vs-HDV (or analog) is settled */
    int capture_want_start;  /* CAPTURE_START arrived before stream_kind_known, or is
                                 waiting on rewind_before_capture; deferred */
    int rewind_before_capture; /* "Play and capture" with rewind_first: REWINDING now,
                                   start_capture_now() once BOT (deck stopped) is seen */
    pin_capture_opts_t output_hint; /* pin_set_output_hint(): format/path while READY, for
                                        est_seconds_left before a capture actually starts */
    int have_output_hint;
    double est_left_shown;     /* est_seconds_left reported last (< 0 none): pin_est_steady_left() */
    /* Free-space lookups run off the session lock (pin_freeprobe.h): one for pin_session_get_status(),
     * one for capture_guard(), which asks about different directories. */
    struct pin_freeprobe *free_status, *free_guard;
    int free_status_first;     /* get_status() found no result yet: it waits briefly, outside the lock */
    /* not yet committed raw units (DV frames, HDV pictures, PAT/PMT), so a confirmed scene cut
     * can be back-dated to its first frame (pin_holdback.h; zeroed = not initialised) */
    pin_holdback_t hold;
    hdv_psi_t hdv_psi_out;   /* HDV with retry: the latest PAT/PMT committed (the order the file
                                gets units in; units arrive up to minutes earlier, pin_retry.h) */
    hdv_psi_t hdv_psi;       /* HDV: the latest PAT/PMT the stream sent (dv_write_cb()), to start
                                a file with (capture start, scene cut) */
    unsigned hdv_sdt_cc;     /* titled raw HDV TS: continuity counter of the title's SDT packets
                                (PID 0x11, hdv_emit_psi()) */
    uint8_t *hdv_unit_buf;   /* titled raw HDV TS: a unit without the stream's own SDT packets */
    size_t hdv_unit_cap;     /* (commit_unit_fi()); bytes allocated */
    pin_split_t split;       /* content-split lookahead (zeroed = not initialised) */
    /* DV / HDV: the stream's format with its cool-down (pin_fmtwatch.h); the status fields
     * (stream_kind, detected_std, width, height, dar, hdv_*) follow its confirmed format */
    pin_fmtwatch_t fmtw;
    pin_tapesys_t tapesys;   /* DV: a tape of the other system in the camera, told once per tape */
    long unit_seq;           /* DV / HDV units seen: their index for the watcher, the scene
                                detector and the hold-back FIFO */
    pin_kind_t file_kind;    /* the kind the open file was opened for: units of another kind
                                (a DV <-> HDV change not confirmed, or after its cut) never reach it */
    int fmt_numbered;        /* no scene split: a format change started a numbered file this pass */
    int fmt_stop;            /* standard output saw DV <-> HDV: capture_guard() ends the capture */
    char fmt_stop_text[PIN_TEXT_MAX];
    int scene_cut_deferred;  /* a confirmed scene cut waits for a pending format change */
    long scene_cut_at;       /* its index */
    double capture_start_s, last_data_s;
    int capture_began;       /* start_capture_now() opened the first file of this capture */
    int opening_first_file;  /* start_capture_now() is opening that first file */
    /* a file could not be opened inside a cut (scene split, size or format cut, which run in
     * the hold-back / split callbacks): the capture is ended by capture_guard() once those
     * callbacks have returned, not from inside them (open_failed()) */
    int open_fail_pending;
    pin_status_t open_fail_status;
    char open_fail_text[PIN_TEXT_MAX];
    int open_fail_defer;     /* such a cut is opening the next file */
    int disk_slow_pending;   /* a file handed over mid-capture had overflowed its queue: the capture
                                goes on in a new file with a hole before it (capture_guard() ends it) */
    double disk_check_s;     /* capture_guard(): last free-space check */
    uint64_t file_limit;     /* the output drive's largest file (FAT32: PIN_FAT32_FILE_MAX), 0 = none
                                or standard output: a file goes on in the next one before it
                                (capture_unit()), an analog capture stops (capture_guard()) */
    uint64_t cut_run_bytes;  /* bytes of the units since the last one a file may start with */
    uint64_t cut_last_run;   /* ... and between the two before: a DV frame, an HDV GOP */
    /* test seams, read as a capture starts (test_seams_read() in pin_session.c), 0 = off */
    uint64_t test_free_space;
    uint64_t test_writer_queue;
    uint64_t test_open_fail;      /* PIN_TEST_OPEN_FAIL: the n-th file open of a capture fails */
    unsigned files_opened;        /* file opens of this capture (for that seam) */
    /* how the last capture ended (pin_status_snapshot_t.stop_*) */
    pin_stop_reason_t stop_reason;
    double stop_captured_s;
    char stop_text[PIN_PATH_MAX];       /* the whole sentence, with full paths (the event's text) */
    char stop_text_short[PIN_TEXT_MAX]; /* the same, fitted to pin_status_snapshot_t.stop_text */
    int stop_no_video;       /* the capture ended without a single video unit written */
    char saved_file[PIN_PATH_MAX];      /* the last file it saved, "" = none (pin_status_snapshot_t.saved_file) */
    pin_status_snapshot_t end_status;   /* the status at that moment (pin_get_capture_end_status()) */
    int have_end_status;
    unsigned close_failed;   /* files of this capture whose close failed (collected from the closer) */
    pin_status_t close_fail_status;  /* the first of them */
    char close_fail_path[PIN_PATH_MAX];
    uint64_t units_total;    /* video units written by this capture's closed files */
    int file_announced;      /* PIN_EVT_FILE_OPENED was sent for the open file (it is created
                                by its first video unit, see sink_lazy.c) */
    int encoder_behind_logged; /* the open file's sink said its encoder fell behind (logged once) */
    char naming_base[PIN_PATH_MAX]; /* extension-stripped */
    char naming_ext[16];

    /* DV/HDV link + deck, valid once PREPARING for DV has completed */
    pinnacle_1394_t link;
    pin_deck_async_t deck_async;
    double last_transport_poll_s;
    pin_deck_pollfail_t state_pollfail; /* failed TRANSPORT STATE polls in a row (for the log) */
    int poll_tc_next;             /* the next 1 Hz poll asks TIME CODE instead of TRANSPORT STATE */
    int tc_after_wind;            /* one more TIME CODE poll after the tape stopped winding */
    int hdv_tc_live;              /* where the HDV stream has shown a timecode since it began: 0
                                     nowhere (the deck's TIME CODE poll supplies it instead),
                                     HDV_TC_GOP a non-zero one in a GOP header, HDV_TC_AUXV in
                                     AUX-V, which then is the one used (the Canon HDV writes
                                     00:00:00:00 in every GOP header) */
#define HDV_TC_GOP 1
#define HDV_TC_AUXV 2
    int deck_can_eject;           /* pin_status_snapshot_t.deck_can_eject */
    int eject_asked;              /* the deck probe (pin_deck_probe()) started for eject_node */
    int probe_next;               /* the next probe to send */
    int probe_inflight;           /* a probe is the command in flight */
    char probe_res[PIN_DECK_PROBE_MAX][48]; /* the answers, for the log once all are in */
    uint16_t eject_node;
    int deck_q_valid;             /* a command waiting for the in-flight one (deck_send()) */
    uint8_t deck_q_cmd[8];        /* ... its AV/C bytes */
    unsigned deck_q_len;
    int deck_q_retries;           /* ... its NOT_IMPLEMENTED retry limit (0 = the default) */
    /* pin_session_deck_bytes(): the deck's answer to the last command given as bytes */
    unsigned raw_seq;             /* requests so far (the ticket of the last one) */
    unsigned raw_done_seq;        /* the request answered (or given up) last */
    int raw_waiting;              /* the worker sent it (or queued it): its answer is still to come */
    uint8_t raw_cmd[8];
    unsigned raw_len;
    uint8_t raw_resp[16];         /* the answer's first bytes */
    int raw_resp_len;             /* < 1: none */
    double deck_cmd_done_s;       /* when the last transport command was answered */
    int rewind_done;              /* CAPTURE_START: the rewind-to-start has finished */
    int start_play_sent;          /* CAPTURE_START: PLAY already sent for this capture */
    double capture_req_s;         /* CAPTURE_START: when it came; the no-signal time of a capture
                                     waiting to begin counts from it (idle_since()) */
    double start_play_s;          /* when (maybe_begin_capture()): the no-signal timeout of a
                                     capture still waiting for its first frame counts from it */
    int rewind_failed;            /* the deck refused or did not answer that rewind's REW */

    /* Retry of bad sections (pin_retry.h): the engine while a capture with retry runs */
    struct pin_retry *retry;
    size_t writer_cap;            /* the open writer queue's capacity (bytes) */
    pin_retry_cc_fix_t *retry_cc;  /* HDV continuity counters where reads join */
    int retry_cmd_inflight;       /* a transport command the retry sent is not answered yet: */
    uint8_t retry_cmd[8];
    unsigned retry_cmd_len;
    int retry_cmd_failed;         /* ... a pin_retry_cmd_result_t: what became of it (pin_retry_deck_t.cmd_failed) */
    int retry_state;              /* a pin_retry_deck_state_t: the last TRANSPORT STATE answer ... */
    double retry_state_t;         /* ... and when it came (0: none yet) */
    double retry_fwd_s;           /* when the retry's forward search / FF went out (0: not winding forward) */
    int retry_paused;             /* pin_retry_stats_t.paused was reported; 2: .waiting */
    uint64_t retry_disk_free;     /* room left on the output drive (capture_guard()), UINT64_MAX: not known */
    double retry_rew_s;           /* when the retry's REW went out (0: not winding) */
    double retry_busy_s;          /* last dv_tick() while it wound / re-read (time limit pause) */
    int retry_phase;              /* last phase reported (PIN_EVT_RETRY) */
    /* DV played in slow motion (pin_capture_opts_t.slow_play, dv_slow.h) */
    dv_slow_t slow;               /* the thread that delivers the units only */
    double slow_speed;            /* the speed it measured, 0 not known (kept for the next capture) */
    int slow_said;                /* the speed and the kind of sound were logged for this capture */
    pin_slowtry_t slow_try;       /* which slow motion this deck does best; kept for the camera */
    pin_slowstart_t slow_start;   /* whether it starts from stop; kept for the camera */
    int slow_start_trial;         /* ... for slow_try's mode, else for one given as bytes */
    double slow_frame_s;          /* when the last DV frame came */
    int deck_wound;               /* our last transport command was a WIND one (STOP 60, REW 65, FF 75): which */
    unsigned slow_manual;         /* the slow PLAY operand the user chose (speed menu, --play-mode slow-fwd-N), for a
                                   * retry's PLAY too; 0: slow_try's */
    int deck_search;              /* ... or a PLAY search or reverse */
    int slow_play_button;         /* pin_session_set_slow_play(): PLAY plays in slow motion */
    unsigned slow_fixed_sent;     /* ... or one of slow_manual's: its operand, 0 not */
    double slow_sent_s;           /* when a slow operand last went out */
    int slow_wait_log;            /* ... and its effect is not logged yet: 1 not slow yet, 2 since slow_began_s */
    double slow_began_s;
    int slow_reenc;               /* tape frames in a row the deck re-encoded, in the slow mode the user chose */
    int slow_route;               /* retry_slow: DV frames go through `slow`, from a slow PLAY until the tape
                                   * plays at normal speed again */
    int slow_to_normal;           /* ... the normal PLAY after it went out */
    unsigned slow_play_sent;      /* the last PLAY of ours was a slow one: its operand, 0 not */
    int deck_slow_play;          /* pin_status_snapshot_t.deck_slow_play */
    uint32_t deck_speed_missing; /* pin_status_snapshot_t.deck_speed_missing */
    double slow_tick_s;           /* slow_clock(): its last call, 0 none */
    int retry_trace;              /* units after a retry's PLAY still to log (debug) */
    pin_retry_learned_t retry_learned; /* learned on this deck (the model and what the log tells of it), kept across captures */
    char retry_learned_cam[130];  /* the camera it was learned on ("vendor model") */
    pin_retry_stats_t retry_stats; /* the last capture's, once it ended */
    int deck_tc_valid;            /* the deck's last TIME CODE answer, as frames */
    int64_t deck_tc_frames;       /* (at the rate known then; --seek takes deck_tc) */
    pin_deck_timecode_t deck_tc;  /* the same answer as the deck gave it */
    double deck_tc_s;
    pin_tapeend_t tapeend;        /* did the deck leave PLAY by itself (the end of the tape)? */
    int seek_active;              /* a script's --seek runs: ask TIME CODE every 0.2 s while no pictures come */
    double rewind_wait_start_s;   /* when the current rewind was started */
    double rewind_rest_s;         /* when it was seen finished (pin_deck_rewind_rested()); 0: not yet */

    /* replay (virtual device) */
    int is_replay;
    char replay_path[PIN_PATH_MAX];

    /* --write-raw-samples: araw's raw samples also into files (pin_rawsamples.h); made at the
     * first analog open with a base, closed by pin_session_close */
    char raw_samples_base[PIN_PATH_MAX];
    struct pin_rawsamples *raw_samples;

    /* preview */
    pin_preview_t *preview;

    /* audio monitor (48 kHz s16 stereo) */
    pin_monbuf_t mon;          /* under mon_mtx */
    int mon_enabled;
    pthread_mutex_t mon_mtx;
    uint64_t mon_gaps_logged, mon_jumps_logged;
    double mon_log_t;

    /* DV/HDV audio feeding the meters + monitor ring above (analog feeds
     * them directly from analog_audio_cb(); see dv_on_unit() for DV/HDV).
     * DV: dv_audio_extract() is cheap enough to run inline on whatever
     * thread dv_on_unit() runs on (the USB read loop, or a replay thread),
     * so it only needs a resampler's persistent state, not a thread of its
     * own. HDV needs libavcodec's mp2 decoder, which is not cheap enough
     * for that thread, hence pin_hdv_audio_t's own thread + queue. */
    pin_resampler_t dv_audio_rs;
    pin_hdv_audio_t *hdv_audio;

    /* events */
#define PIN_EVQ_CAP 2048   /* (a retry writes its flight record at once: hundreds of lines) */
    pin_event_t evq[PIN_EVQ_CAP];
    unsigned evq_head, evq_count;
    pthread_mutex_t evq_mtx;

    /* script sequencer (pin_script_run.c) */
    pthread_t script_thread;
    int script_thread_valid;    /* script_thread must be joined */
    int script_running;         /* the thread has not finished */
    int script_cancel;          /* pin_script_cancel() was called */
    /* counts capture_report_end() calls: lets the sequencer tell "my capture ended" */
    unsigned capture_end_seq;
};

/* Pushes an event to s's queue (s may be NULL: process-wide, handled by
 * pin_log's sink in pin_api.c). Drops the oldest LOG event first if full,
 * else the oldest event of any kind. */
void pin_session_push_event(pin_session_t *s, pin_event_kind_t kind, int32_t a, const char *text);

/* Locked accessors used by pin_api.c and pin_preview.c. */
/* The session lock, timed: taking it after a wait of 0.5 s or more, and letting it go after
 * holding it that long, is logged with where (diagnostics for a GUI that stops responding:
 * its UI thread's calls wait for this lock). */
void pin_session_lock_at(pin_session_t *s, const char *where);
#define pin_session_lock(s) pin_session_lock_at((s), __func__)
void pin_session_unlock(pin_session_t *s);

double pin_session_now(void);

#ifdef __cplusplus
}
#endif

#endif /* PIN_SESSION_PRIV_H */
