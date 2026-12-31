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
 * AV/C deck control (AV/C Tape Recorder/Player subunit, docs/reference/deck-control.md)
 * for marvin_session.c and MarvinFpgaTool. Two flavours, matching "Deck control
 * during capture":
 *
 *   - marvin_deck_cmd_sync() uses the blocking marvin_hw_1394.h calls directly.
 *     Only safe when nothing else is driving the link's transactions --
 *     i.e. while READY, not streaming.
 *   - marvin_deck_async_t is a small state machine built on
 *     p1394_avc_begin()/p1394_avc_poll() (marvin_hw_1394.h) so a command can
 *     be driven from the capture loop's tick hook (marvin_hw_fpkt.h) while a
 *     capture is running: begin() fires the command, poll() is called every
 *     tick and returns once it's done (retrying a NOT_IMPLEMENTED/busy
 *     response up to 5 times at 0.7 s, for a camera whose mechanism is still
 *     changing mode).
 *
 * docs/reference/deck-control.md has the AV/C opcodes this wraps.
 */

#ifndef MARVIN_DECK_H
#define MARVIN_DECK_H

#include "../api/marvin_api.h"
#include "../core/marvin_hw_1394.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int hour, minute, second, frame;
    int drop_frame;
    int valid;
} marvin_deck_timecode_t;

/* Fills *out from an AV/C response's transport opcode/mode byte pair
 * (resp[2], resp[3] after a TRANSPORT STATE or PLAY/WIND command/response;
 * the AV/C tape subunit spec's transport state table). */
marvin_deck_state_t marvin_deck_state_from_avc(uint8_t transport_op, uint8_t mode);

/* Builds the raw AV/C command bytes for cmd into out (caller-sized, >= 8
 * bytes). Returns the length. */
unsigned marvin_deck_build_cmd(marvin_deck_cmd_t cmd, uint8_t *out);

/* Blocking, retries NOT_IMPLEMENTED up to 5x/0.7s. Only call while nothing
 * else drives the link's transactions (i.e. not while a capture loop runs). Returns MARVIN_OK with *resp_len/resp filled (resp may be NULL
 * to discard), MARVIN_ERR_DECK if the camera rejected it or never answered,
 * MARVIN_ERR_NO_CAMERA if node is 0. */
marvin_status_t marvin_deck_cmd_sync(marvin_hw_1394_t *link, uint16_t node, marvin_deck_cmd_t cmd,
                                uint8_t *resp, unsigned resp_max, int *resp_len);

/* Parses a TIME CODE status response (0c/0b 20 51 71 FF SS MM HH, BCD).
 * Returns 0 with *out filled (valid = 1), -1 if it is not a usable answer
 * (wrong response, or the deck has no readable time code right now). */
int marvin_deck_parse_timecode(const uint8_t *resp, int resp_len, marvin_deck_timecode_t *out);

/* Parses an ABSOLUTE TRACK NUMBER status response (0c/0b 20 52 71 LL MM HH ff): 23 bits (dv_subcode_track_signed()) and, in bit 0, the blank
 * flag. Returns 0, or -1 without a number. */
int marvin_deck_parse_track(const uint8_t *resp, int resp_len, uint32_t *atn, int *bf);

/* "HH:MM:SS:FF", or "HH:MM:SS;FF" for drop-frame time code. The drop-frame flag (bit 6 of the
 * frame byte in the DV TC pack, the deck's TIME CODE answer and the HDV GOP header) only means
 * that at 29.97 / 59.94 Hz; at 25 / 50 Hz some decks set it all the time, so ntsc_rate = 0
 * ignores it. */
void marvin_deck_format_timecode(char *out, size_t cap, int hour, int minute, int second, int frame,
                                 int drop_frame, int ntsc_rate);

/* --- async, driven from the stream loop's tick hook ---------------------- */

typedef enum {
    MARVIN_DECK_ASYNC_IDLE = 0,
    MARVIN_DECK_ASYNC_RUNNING,
    MARVIN_DECK_ASYNC_DONE,
    MARVIN_DECK_ASYNC_FAILED,
} marvin_deck_async_status_t;

typedef struct {
    marvin_hw_1394_t *link;
    uint16_t node;
    uint8_t cmd[8];
    unsigned cmd_len;
    int attempt;
    double next_send_at;      /* monotonic seconds: (re)send at or after this */
    int in_flight;            /* sent, its answer not in yet */
    marvin_deck_async_status_t status;
    uint8_t resp[512];
    int resp_len;             /* < 1: MARVIN_DECK_NO_ANSWER / NOT_TAKEN / NOT_SENT (or 0, still RUNNING) */
    int retry_limit;          /* NOT_IMPLEMENTED / REJECTED answers sent again; 0 = the defaults */
} marvin_deck_async_t;

typedef enum { MARVIN_DECK_QUERY_STATE = 0, MARVIN_DECK_QUERY_TIMECODE, MARVIN_DECK_QUERY_TRACK, MARVIN_DECK_QUERIES } marvin_deck_query_t;

/* How often a transport command answered NOT_IMPLEMENTED (08) is sent again. */
#define MARVIN_DECK_RETRIES 5
/* The same for one REJECTED (0a): "the target's present state does not permit execution" (AV/C General
 * 4.1, 9.1). A Samsung camcorder says it to every transport command while its mechanism changes mode,
 * 4.6 s after a REW and about 7 s after a reverse search ran into the start of the tape. */
#define MARVIN_DECK_REJECT_RETRIES 12

typedef enum {
    MARVIN_DECK_ANSWER_DONE = 0, /* answered (ACCEPTED, STABLE, ...) */
    MARVIN_DECK_ANSWER_RETRY,    /* a transport command got NOT_IMPLEMENTED or REJECTED: send it again */
    MARVIN_DECK_ANSWER_FAILED,   /* still so after the retries, a REJECTED query, too short */
} marvin_deck_answer_t;

/* What an AV/C answer (resp, resp_len bytes; < 0 none) to cmd means, on the attempt-th retry
 * (0 = the first send). */
marvin_deck_answer_t marvin_deck_judge_answer(const uint8_t *cmd, unsigned cmd_len, const uint8_t *resp,
                                              int resp_len, int attempt);
/* The same with its own limit of retries (0 = MARVIN_DECK_RETRIES / MARVIN_DECK_REJECT_RETRIES). */
marvin_deck_answer_t marvin_deck_judge_answer_n(const uint8_t *cmd, unsigned cmd_len, const uint8_t *resp,
                                                int resp_len, int attempt, int limit);

/* The rewind a capture waits for (to the tape start, before pass 1 or between passes) has
 * finished: the deck reports STOPPED, no command is in flight or queued, and the REW was
 * answered (cmd_done_s, set only for a transport command the deck accepted) at or after
 * rewind_start_s and more than 3 s ago (a status answer right after REW can still say the
 * old "stopped"). */
/* What a deck supports, asked once per camera (the session logs it): AV/C SPECIFIC INQUIRY of the
 * tape subunit's control commands (answered IMPLEMENTED / NOT IMPLEMENTED, never acted on: AV/C
 * General 4.1, 8.3.2) and a few status queries. */
typedef struct {
    const char *name;       /* "PLAY reverse search fastest (4f)" */
    uint8_t cmd[8];
    unsigned len;
} marvin_deck_probe_t;

#define MARVIN_DECK_PROBE_MAX 54  /* room for the answers (marvin_session_priv.h probe_res) */
/* What a deck that can search to a place by itself is told: TIME CODE (4.28) or ABSOLUTE TRACK NUMBER (4.3) search, 8 bytes. tc_frames counts
 * nominal frames (30 or 25 a second, as marvin_retry_tc_frames()). The deck winds there, pauses, and only then answers (Sony DSR-1500). */
void marvin_deck_build_cue_tc(int64_t tc_frames, int nominal, uint8_t cmd[8]);
void marvin_deck_build_cue_track(int32_t atn, int bf, uint8_t cmd[8]);
int marvin_deck_probe_count(void);
const marvin_deck_probe_t *marvin_deck_probe(int i);
/* The answer as words ("yes", "no", "rejected", "no answer", or a status answer decoded: "DVC
 * cassette, not protected"). ok: the async query was DONE. */
void marvin_deck_probe_answer(int i, int ok, const uint8_t *resp, int resp_len, char *out, size_t cap);
/* Probe index of LOAD MEDIUM eject (its answer is the status's deck_can_eject). */
#define MARVIN_DECK_PROBE_EJECT 0
#define MARVIN_DECK_PROBE_SLOW 1  /* PLAY slow forward 1 (marvin_slowtry.h) */

int marvin_deck_rewind_finished(marvin_deck_state_t deck, int cmd_in_flight, double cmd_done_s,
                                double rewind_start_s, double now_s);

/* How long the deck rests between the end of a rewind and the PLAY that follows it: a camera
 * (Panasonic NV-GS17) accepted a PLAY sent at once and then stopped again 2 s later. */
#define MARVIN_DECK_REWIND_REST_S 2.5
/* 1 once the deck has rested that long. finished is marvin_deck_rewind_finished()'s answer now;
 * *rest_start_s is when it was first true (the caller sets it to 0 when the rewind starts). A
 * deck that moves again starts the rest over. */
int marvin_deck_rewind_rested(marvin_deck_state_t deck, int finished, double *rest_start_s, double now_s);

/* The response code of an AV/C answer as a word: "ACCEPTED", "REJECTED", "NOT IMPLEMENTED",
 * "IMPLEMENTED" (0c: STABLE, the answer to a SPECIFIC INQUIRY of a command it has), "INTERIM",
 * ...; "no answer" for resp_len < 1. */
const char *marvin_deck_answer_name(const uint8_t *resp, int resp_len);

/* resp_len of a command without an answer (all < 1), by what became of it. */
#define MARVIN_DECK_NO_ANSWER  -1   /* the deck took it and did not answer: it may have acted on it */
#define MARVIN_DECK_NOT_TAKEN  -2   /* never delivered: the deck answered "busy" every time */
#define MARVIN_DECK_NOT_SENT   -3   /* never delivered: no acknowledge (the deck is gone), or an error here */
/* What the deck did with a command that failed, for "the deck %s PLAY": "refused", "did not answer",
 * "stayed busy and did not take", "could not be reached with". */
const char *marvin_deck_fail_text(int resp_len);

/* Same, for a status query (TRANSPORT STATE, TIME CODE, ABSOLUTE TRACK NUMBER) instead of a command. */
void marvin_deck_async_start_query(marvin_deck_async_t *a, marvin_hw_1394_t *link, uint16_t node,
                                 marvin_deck_query_t q, double now_s);

/* A command given as its AV/C bytes (len <= 8; a transport command such as PLAY with a reverse
 * search operand: 00 20 c3 4f), NOT_IMPLEMENTED retried up to retry_limit times (0 =
 * MARVIN_DECK_RETRIES): a deck that does not have an operand says so at once and every time, so
 * a probe needs few retries. */
void marvin_deck_async_start_bytes(marvin_deck_async_t *a, marvin_hw_1394_t *link, uint16_t node,
                                   const uint8_t *cmd, unsigned len, int retry_limit, double now_s);

/* Failed TRANSPORT STATE polls, for the log: a failed poll keeps the last state shown, so a run of
 * them must not pass without a trace, but a line per poll (1 Hz) would fill the log. */
typedef struct {
    int fails;                /* failed polls in a row so far */
} marvin_deck_pollfail_t;

/* Is cmd (cmd_len bytes) the TRANSPORT STATE status query (01 20 d0 7f)? */
int marvin_deck_is_state_query(const uint8_t *cmd, unsigned cmd_len);
/* One poll's outcome (failed: refused or not answered). Returns 1 when this failure starts a
 * run (log it), -n when an answer ends a run of n failures (log the recovery with n), else 0. */
int marvin_deck_pollfail_note(marvin_deck_pollfail_t *p, int failed);

/* Call every tick (after the stream loop has fed new EP 0x84 bytes into
 * link via p1394_parse_ep84()). Advances the retry state machine; returns
 * the current status. Once DONE or FAILED, a->resp/resp_len holds the last
 * response (if any) and the caller should not poll again until the next
 * command is started. */
marvin_deck_async_status_t marvin_deck_async_poll(marvin_deck_async_t *a, double now_s);

#ifdef __cplusplus
}
#endif

#endif /* MARVIN_DECK_H */
