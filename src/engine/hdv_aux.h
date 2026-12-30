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
 * Minimal, hardware-free MPEG2-TS (HDV) per-picture metadata parser.
 *
 * Two things are solidly specified and implemented with confidence:
 *
 *   - The MPEG-2 GOP header time_code (ISO/IEC 13818-2 section 6.2.2.6,
 *     the same bit layout ffmpeg's libavcodec/mpeg12dec.c decode_gop_header
 *     uses): 4 bytes right after the 00 00 01 B8 start code, packed as
 *     drop_frame_flag(1) hours(5) minutes(6) marker_bit(1) seconds(6)
 *     pictures(6) closed_gop(1) broken_link(1), MSB first, with 5 stuffing
 *     bits ('11111') padding out to 32 bits.
 *   - TS adaptation-field discontinuity_indicator (ISO/IEC 13818-1 2.4.3.4).
 *
 *
 * And the HDV2 (1080i) video auxiliary stream, AUX-V (IEC 61834-11 8.3.6, 8.7.10; PID 0x811,
 * stream_type 0xA1): the tape's title timecode, the recording date and time and the mark of a
 * recording's first pictures, one pack for every three pictures. A Canon HV10 has them there while
 * its GOP headers say 00:00:00:00 (seen on a tape of 2008, docs/reference/hdv.md "AUX-V").
 */

#ifndef HDV_AUX_H
#define HDV_AUX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HDV_TS_PACKET_SIZE 188
#define HDV_TS_SYNC_BYTE 0x47

/* The PID of the HDV2 AUX-V stream (IEC 61834-11 Table 60), for when no PMT names it. */
#define HDV_AUX_PID_DEFAULT 0x0811

typedef struct {
    int drop_frame;
    int hours, minutes, seconds, pictures;
    int closed_gop;
    int broken_link;
    int found; /* a GOP header was located and decoded */
} hdv_gop_time_t;

typedef struct {
    int pat_found;
    int pmt_pid;      /* -1 if not found */
    int pmt_found;
    int video_pid;     /* -1 if not found; stream_type 0x02 (MPEG2 video) */
    int aux_pid;        /* AUX-V, stream_type 0xA1 (0xA0 is AUX-A, the sound's); -1 if no PMT
                          * names it: HDV_AUX_PID_DEFAULT */
    int audio_pid;      /* -1 if not found; stream_type 0x03 (MPEG-1 Layer II)
                          * or 0x04 (MPEG-2 audio) -- HDV carries MPEG-1 Layer
                          * II ("mp2"), decodable by the same fixed-point/
                          * float mp2 decoder either way. */
} hdv_pid_map_t;

/* The latest PAT and PMT of a stream, one TS packet each (as HDV sends them),
 * kept to start a file with: a transport stream needs both in front of its
 * first picture to decode from its first packet. Zeroed = none seen yet. */
typedef struct {
    uint8_t pat[HDV_TS_PACKET_SIZE];
    uint8_t pmt[HDV_TS_PACKET_SIZE];
    int pat_valid, pmt_valid;
    int pmt_pid; /* from the PAT's first program; 0 = none yet */
} hdv_psi_t;

/* Takes the PAT (PID 0, table_id 0) and the PMT (the PAT's PMT PID, table_id
 * 2) from a run of TS packets, keeping the latest of each: only a section
 * that starts in its packet (payload_unit_start) and fits in it. A PAT that
 * points to another PMT PID drops the PMT held until one on that PID comes. */
void hdv_psi_scan(hdv_psi_t *psi, const uint8_t *ts_packets, size_t n_packets);

/* MPEG-2 CRC-32, the one a PSI section ends with (ISO/IEC 13818-1 Annex A: polynomial
 * 0x04C11DB7, initial value 0xFFFFFFFF, MSB first, no final XOR). A section followed by its own
 * CRC gives 0. */
uint32_t hdv_crc32_mpeg(const uint8_t *data, size_t len);

#define HDV_SDT_PID 0x0011
/* original_network_id of the SDT: 0xFF01, in the private range (ETSI TS 101 162), as ffmpeg's
 * TS muxer uses. */
#define HDV_SDT_NETWORK_ID 0xFF01
/* Bytes of service provider and service name together that fit in one TS packet: the payload
 * (184) less the pointer_field and the SDT's own 25 bytes. Each name counts its 0x15 prefix. */
#define HDV_SDT_TEXT_ROOM (HDV_TS_PACKET_SIZE - 4 - 1 - 25)
/* Both names are the title, so each gets half: 79 bytes, the 0x15 and 78 of the title. */
#define HDV_SDT_TEXT_MAX (HDV_SDT_TEXT_ROOM / 2)

/* The title of a raw HDV transport stream, the way TS files carry one: a DVB SDT (Service
 * Description Table, ETSI EN 300 468 5.2.3) in one TS packet on PID 0x11, describing the first
 * program of psi's PAT (service_id = its program_number, transport_stream_id = the PAT's) with a
 * service descriptor (0x48; service_type 0x01, digital television) whose provider and name are both
 * the title: VLC shows the provider as the window title. They are UTF-8, written with the 0x15
 * "UTF-8" selector of EN 300 468 Annex A; a longer title is cut at a character boundary to fit
 * HDV_SDT_TEXT_MAX. Version 0, running. ffprobe shows them as the
 * program's service_provider / service_name tags, MediaInfo as "Service provider" / "Service
 * name" in its Menu section (MediaInfo reads an SDT only after a PAT: put it behind the PAT/PMT).
 * cc: the packet's continuity counter (only its low 4 bits count). Fills out and returns 1, or
 * returns 0 when psi has no PAT with a program or title is empty. */
int hdv_sdt_packet(const hdv_psi_t *psi, const char *title, unsigned cc,
                   uint8_t out[HDV_TS_PACKET_SIZE]);

/* How many of n_packets TS packets are on pid. */
size_t hdv_ts_count_pid(const uint8_t *ts_packets, size_t n_packets, int pid);

/* Copies the TS packets that are not on pid to out (room for n_packets), in their order;
 * returns how many. A titled raw TS leaves the stream's own SDT out this way (marvin_session.c). */
size_t hdv_ts_drop_pid(const uint8_t *ts_packets, size_t n_packets, int pid, uint8_t *out);

/* Scans PAT (PID 0) and, once found, the PMT, across as many TS packets as
 * given. Safe to call repeatedly with more packets as they arrive (pass a *map
 * already zeroed with pid -1 the first time). The first PAT and PMT are taken
 * as they come; a later one only with a correct CRC: a PAT that names another
 * PMT PID makes the map wait for that PMT, and each PMT sets the audio and AUX
 * PIDs it names. The video PID, once found, stays (the caller resets the map
 * when the pictures move to another PID). Parsing is best-effort and never
 * fails hard on garbage input. */
void hdv_scan_pat_pmt(const uint8_t *ts_packets, size_t n_packets, hdv_pid_map_t *map);

/* Extracts the elementary-stream bytes for the given PID from a run of TS
 * packets ("one picture" worth, or any short run) and looks for an MPEG-2
 * GOP header (00 00 01 B8) in them. *discontinuity_seen is OR'd with 1 if
 * any adaptation_field discontinuity_indicator is set on a packet of that
 * PID (the caller can pass a fresh int or an accumulator). Returns 0 on
 * success (regardless of whether a GOP header was found -- check
 * gop_out->found), -1 on invalid arguments. */
int hdv_parse_picture(const uint8_t *ts_packets, size_t n_packets, int video_pid,
                       hdv_gop_time_t *gop_out, int *discontinuity_seen);

/* Counts TS packets (any PID) with adaptation_field discontinuity_indicator
 * set. */
unsigned hdv_ts_discontinuity_count(const uint8_t *ts_packets, size_t n_packets);

/* A GOP time_code that is not 00:00:00:00. Cameras that do not record a timecode write
 * zeros in every GOP header (the Canon HDV does), which says nothing about the tape. */
int hdv_gop_time_nonzero(const hdv_gop_time_t *g);

/* What an AUX-V video frame pack says about the pictures it comes with (a Pack-V: up to three
 * pictures, the first an I or a P). */
typedef struct {
    int64_t dts;        /* of its first picture, 33 bits: which pictures it belongs to */
    int rec_start;      /* the first pictures of a recording */
    /* the title timecode: of the picture shown first, so with a GOP's first pack the same picture
     * as the GOP header's */
    int tc_valid, hours, minutes, seconds, frames, drop_frame;
    int date_valid, day, month, year;
    int time_valid, hour, minute, second;       /* the recording time, the camera's local time */
} hdv_auxv_t;

/* One AUX-V PES packet, whole: 1 and *out, or 0 (another packet, cut short, or values that cannot
 * be). A part (timecode, date, time) that the camera marked as not valid, or that is no such
 * value, is not valid in *out. */
int hdv_auxv_parse(const uint8_t *pes, size_t len, hdv_auxv_t *out);

/* Reads the AUX-V packs from TS packets. A pack is sent 3 to 4 frames before the DTS of the first picture it is
 * about; that picture began to arrive before it (a Canon HV10: 1 to 6 pictures earlier, as big pictures are sent
 * well ahead). So a picture finds its pack, by its DTS, some pictures later. Zeroed = empty. */
#define HDV_AUXV_KEEP 16
typedef struct {
    uint8_t pes[512];
    size_t len;
    int on;                     /* a PES is being put together */
    int cc;                     /* its last continuity counter */
    hdv_auxv_t pack[HDV_AUXV_KEEP];
    unsigned n;                 /* packs read so far */
} hdv_auxv_reader_t;

/* pid: the map's aux_pid (< 0: HDV_AUX_PID_DEFAULT). A packet lost or with an error drops its PES. */
void hdv_auxv_feed(hdv_auxv_reader_t *r, const uint8_t *ts_packets, size_t n_packets, int pid);
/* The pack of the pictures that begin with the one of this DTS (mod 2^33), or NULL. */
const hdv_auxv_t *hdv_auxv_find(const hdv_auxv_reader_t *r, int64_t dts);

/* Offset of the first MPEG-2 sequence header (00 00 01 B3) in an elementary stream
 * chunk, or (size_t)-1 if there is none. A decoder fed from before it only complains. */
size_t hdv_find_sequence_header(const uint8_t *es, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* HDV_AUX_H */
