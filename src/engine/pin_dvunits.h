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
 * The session's units from our dv image's isochronous records (stream type 1): whole DV frames and
 * whole HDV pictures, the way the session engine takes them (pin_session.c: write, then on_unit),
 * plus what was lost in transit. Replaces dv_reassembler (the vendor EP 0x88 stream, removed
 * 2026-12-19) with the same output contract:
 *
 *   DV   pin_dvrec assembles frames by DIF block ID (hardware-proven bit-exact, docs/reference/fpga-dv.md#hardware-results);
 *        missing blocks are zero-filled. The first frame after a (re)start is dropped
 *        when it is partial (the stream was joined in the middle of it); a partial frame at the end
 *        (pin_dvunits_finish) is dropped too, so a file never ends on half a frame.
 *   HDV  the TS packets go into pictures: a picture is everything from one video PES start (the
 *        video PID from the PAT / PMT, hdv_aux.h) to the next. What comes before the first picture
 *        (PAT, PMT, SDT, audio) is one unit that is no picture (write only, no on_unit), as the
 *        session expects. The picture in progress at the end, or when the stream changes to DV, is
 *        dropped; a picture that grows past PIN_DVUNITS_PIC_MAX is dropped. Pictures that move to
 *        another video PID (two GOP starts on it in a row) make it the tracked one.
 *   loss DBC breaks (1394 side) go to on_loss with the data blocks and, for DV, the whole frames
 *        lost; records lost on USB are reported with pin_dvunits_usb_loss().
 *
 * Pure (no USB): fed by the live link (pin_dvlink.h) and by the replay of a dv image USB dump.
 * Not thread-safe: one thread feeds it.
 */

#ifndef PIN_DVUNITS_H
#define PIN_DVUNITS_H

#include "pin_dvrec.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PIN_DVUNITS_PIC_MAX (4u << 20)   /* an HDV picture is well under 1 MB */

typedef enum {
    PIN_DVUNITS_FMT_UNKNOWN = 0,
    PIN_DVUNITS_FMT_DV,
    PIN_DVUNITS_FMT_HDV,
} pin_dvunits_fmt_t;

typedef struct {
    /* every unit, first (a non-zero return is counted as a write error) */
    int (*write)(const uint8_t *data, size_t len, void *user);
    /* then each DV frame and each HDV picture again (not the non-picture HDV unit) */
    void (*on_unit)(pin_dvunits_fmt_t fmt, const uint8_t *data, size_t len, void *user);
    /* data lost in transit: blocks = CIP data blocks (DV: 480 bytes, HDV: 24), frames = whole DV
     * frames that never arrived. May be NULL. */
    void (*on_loss)(unsigned long blocks, unsigned long frames, void *user);
    void *user;
} pin_dvunits_out_t;

typedef struct {
    uint64_t dv_frames, dv_partial, dv_dropped_partial;
    uint64_t hdv_pictures, hdv_aux_units, hdv_dropped, hdv_pid_switches;
    uint64_t format_switches, usb_losses, write_errors;
} pin_dvunits_stats_t;

typedef struct pin_dvunits pin_dvunits_t;

pin_dvunits_t *pin_dvunits_new(const pin_dvunits_out_t *out);
void pin_dvunits_free(pin_dvunits_t *u);

/* One record of stream type 1 (pin_fpkt_record_fn's arguments; other streams are ignored). */
void pin_dvunits_record(pin_dvunits_t *u, unsigned stream, unsigned rtype, const uint8_t *payload, unsigned len);
/* pin_fpkt_record_fn signature, user = the pin_dvunits_t. */
void pin_dvunits_on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *payload, unsigned len);

/* Records of stream 1 were lost on USB (pin_fpkt lost / dropped / framing errors grew). */
void pin_dvunits_usb_loss(pin_dvunits_t *u);

/* The IR context was (re)started: the frame in progress closes (dropped if partial), the next
 * partial first frame is dropped as a join. */
void pin_dvunits_ir_restart(pin_dvunits_t *u);

/* End of a stream or pass: a complete frame in progress is emitted, a partial one / the HDV picture
 * in progress dropped. */
void pin_dvunits_finish(pin_dvunits_t *u);
/* finish, then a fresh start (a tape that starts over: nothing glued across). */
void pin_dvunits_restart(pin_dvunits_t *u);
/* A fresh start without emitting anything and without calling any callback. */
void pin_dvunits_discard(pin_dvunits_t *u);

pin_dvunits_fmt_t pin_dvunits_format(const pin_dvunits_t *u);
const pin_dvunits_stats_t *pin_dvunits_stats(const pin_dvunits_t *u);
const pin_dvrec_stats_t *pin_dvunits_rec_stats(const pin_dvunits_t *u);

#ifdef __cplusplus
}
#endif

#endif /* PIN_DVUNITS_H */
