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

/* fw-dv-capture's pure parts (marvin_dvcap.h). */

#include "marvin_dvcap.h"

#include <stdlib.h>
#include <string.h>

/* --- the channel ------------------------------------------------------------------------------ */

unsigned marvin_dvcap_channel(int override, int have_opcr, uint32_t opcr, int *why)
{
    int w = MARVIN_DVCAP_CH_BROADCAST;
    unsigned ch = MARVIN_DVCAP_BROADCAST_CHANNEL;
    if (override >= 0 && override <= 63) {
        w = MARVIN_DVCAP_CH_OVERRIDE;
        ch = (unsigned)override;
    } else if (have_opcr && (opcr & 0x80000000u)) {
        w = MARVIN_DVCAP_CH_OPCR;
        ch = (opcr >> 16) & 0x3fu;
    }
    if (why)
        *why = w;
    return ch;
}

/* --- the capture summary ----------------------------------------------------------------------- */

void marvin_dvcap_summary(const marvin_dvcap_sum_in_t *in, int fmt, marvin_dvcap_sum_t *s)
{
    memset(s, 0, sizeof(*s));
    const marvin_dvrec_stats_t *r = in->rec;
    s->fmt = fmt;
    double t = in->data_secs > 0 ? in->data_secs : in->secs > 0 ? in->secs : 0;
    if (t > 0) {
        s->data_mb_s = (double)r->data_bytes / t / 1e6;
        s->usb_mb_s = (double)in->usb_bytes / t / 1e6;
        s->frames_s = (double)r->frames / t;
        s->ts_s = (double)r->ts_packets / t;
    }
    if (r->data_bytes) {
        uint64_t rec_over = 2 * r->records + (r->record_bytes > r->data_bytes ? r->record_bytes - r->data_bytes : 0);
        s->record_overhead_pct = 100.0 * (double)rec_over / (double)r->data_bytes;
        uint64_t usb = in->s1_packets * 512u;
        s->usb_overhead_pct = usb > r->data_bytes ? 100.0 * (double)(usb - r->data_bytes) / (double)r->data_bytes : 0;
    }
    if (fmt == MARVIN_DVREC_FMT_DV && r->records && t > 0) {
        uint64_t cycles = (uint64_t)(t * 8000.0 + 0.5);
        s->empty_est = cycles > r->records ? cycles - r->records : 0;
    }
    s->lost_1394_blocks = r->blocks_lost;
    s->lost_usb_packets = in->s1_lost;
    s->lost_usb_records = in->s1_dropped;
    s->lost_1394_packets = r->packets_lost;
    s->lost_frames = r->frames_lost;
    s->breaks_unresolved = r->breaks_unresolved;
    s->damaged_packets = r->damaged_packets;
    s->edge_frames = r->edge_frames;
    s->no_data = r->records == 0 && !in->s1_lost && !in->s1_dropped && !in->s1_framing_errors && !r->bad_records &&
                 !r->dbc_breaks;
    s->clean = !r->dbc_breaks && !in->s1_lost && !in->s1_dropped && !in->s1_framing_errors && !r->bad_records &&
               !r->byte_order && !r->partial_frames && !r->dif_bad_ids && !r->ts_sync_errors && !r->ts_partial &&
               !r->compact_without_cip && !r->unknown_type && !r->full_prev_bad && !r->damaged_packets &&
               !r->packets_lost && !r->frames_lost && !r->breaks_unresolved && !in->ir_resyncs && in->ir_restarts <= in->ir_restarts_end &&
               r->records > 0;
}

void marvin_dvcap_summary_print(FILE *fp, const marvin_dvcap_sum_in_t *in, const marvin_dvcap_sum_t *s)
{
    const marvin_dvrec_stats_t *r = in->rec;
    const char *f = s->fmt == MARVIN_DVREC_FMT_DV ? "DV" : s->fmt == MARVIN_DVREC_FMT_MPEG2TS ? "HDV (MPEG-2 TS)"
                  : s->fmt < 0 ? "none (no CIP seen)" : "other";
    fprintf(fp, "fw-dv-capture: %.1f s (data for %.1f s), format %s; %llu records (%llu compact, %llu full, %llu full after a bad "
            "status), %llu format change(s)\n", in->secs, in->data_secs > 0 ? in->data_secs : in->secs, f, (unsigned long long)r->records,
            (unsigned long long)r->compact, (unsigned long long)r->full, (unsigned long long)r->full_prev_bad,
            (unsigned long long)r->format_changes);
    fprintf(fp, "fw-dv-capture: data %llu bytes (%.3f MB/s), USB %.3f MB/s; frames %llu (%.2f / s; partial %llu, "
            "%llu blocks missing), TS packets %llu (%.0f / s)\n", (unsigned long long)r->data_bytes, s->data_mb_s,
            s->usb_mb_s, (unsigned long long)r->frames, s->frames_s, (unsigned long long)r->partial_frames,
            (unsigned long long)r->missing_blocks, (unsigned long long)r->ts_packets, s->ts_s);
    fprintf(fp, "fw-dv-capture: 1394 side: %llu DBC break(s), %llu data block(s) lost; %llu packet(s) with a bad "
            "xferStatus\n", (unsigned long long)r->dbc_breaks, (unsigned long long)r->blocks_lost,
            (unsigned long long)r->full_prev_bad);
    if (r->dbc_breaks || r->damaged_packets)
        fprintf(fp, "fw-dv-capture: 1394 side, resolved past the 8-bit DBC: %llu packet(s), %llu whole frame(s) lost; "
                "%llu break(s) not resolved; %llu damaged packet(s) dropped (%llu DIF block(s)); %llu frame(s) closed "
                "early\n", (unsigned long long)r->packets_lost, (unsigned long long)r->frames_lost,
                (unsigned long long)r->breaks_unresolved, (unsigned long long)r->damaged_packets,
                (unsigned long long)r->damaged_blocks, (unsigned long long)r->frame_splits);
    if (r->edge_frames)
        fprintf(fp, "fw-dv-capture: edges (not loss): %llu partial frame(s) at the join / cut (%llu joined mid-frame, "
                "%llu cut at the stop or the source's end; %llu blocks)\n", (unsigned long long)r->edge_frames,
                (unsigned long long)r->edge_join, (unsigned long long)r->edge_cut,
                (unsigned long long)r->edge_missing_blocks);
    if (r->bus_resets)
        fprintf(fp, "fw-dv-capture: bus resets (not loss: a reset stops the stream until the connection is made "
                "again): %llu reset(s), %llu gap(s) after them, %llu packet(s) / ~%llu whole frame(s) not received in "
                "them, %llu frame(s) cut by a gap (%llu blocks)\n", (unsigned long long)r->bus_resets,
                (unsigned long long)r->reset_gaps, (unsigned long long)r->reset_packets,
                (unsigned long long)r->reset_frames_missed, (unsigned long long)r->reset_frames,
                (unsigned long long)r->reset_missing_blocks);
    if (in->ir_resyncs || in->ir_restarts)
        fprintf(fp, "fw-dv-capture: IR: %llu parser resync(s) in the image (FW3226 FIFO overflows / cut packets), "
                "%llu host IR restart(s) (%llu silent after the source ended: an edge, not loss)\n",
                (unsigned long long)in->ir_resyncs, (unsigned long long)in->ir_restarts,
                (unsigned long long)in->ir_restarts_end);
    fprintf(fp, "fw-dv-capture: USB side: stream 1 %llu packet(s) lost, %llu record(s) dropped by the FPGA, %llu "
            "framing error(s); %llu loss event(s), %llu compact record(s) with the DBC unknown\n",
            (unsigned long long)in->s1_lost, (unsigned long long)in->s1_dropped,
            (unsigned long long)in->s1_framing_errors, (unsigned long long)r->usb_losses,
            (unsigned long long)r->compact_unknown_dbc);
    if (s->fmt == MARVIN_DVREC_FMT_DV)
        fprintf(fp, "fw-dv-capture: empty packets skipped by the image: ~%llu (estimated: 8000 cycles / s - data "
                "packets)\n", (unsigned long long)s->empty_est);
    fprintf(fp, "fw-dv-capture: framing overhead: %.3f %% records (2-byte headers + full CIPs), %.3f %% with the "
            "USB packets (%llu x 512 bytes, %llu pad bytes)\n", s->record_overhead_pct, s->usb_overhead_pct,
            (unsigned long long)in->s1_packets, (unsigned long long)in->s1_pad_bytes);
    fprintf(fp, "fw-dv-capture: damage: %llu bad record(s), %llu byte-swapped CIP(s), %llu bad DIF ID(s), %llu "
            "DV50 block(s), %llu TS sync error(s), %llu compact record(s) before a CIP\n",
            (unsigned long long)r->bad_records, (unsigned long long)r->byte_order, (unsigned long long)r->dif_bad_ids,
            (unsigned long long)r->dif_unsupported, (unsigned long long)r->ts_sync_errors,
            (unsigned long long)r->compact_without_cip);
}

/* --- the raw IR mode decoder -------------------------------------------------------------------- */

static uint32_t bswap32(uint32_t v)
{
    return v >> 24 | (v >> 8 & 0xff00u) | (v << 8 & 0xff0000u) | v << 24;
}

static int header_ok(uint32_t q)
{
    return ((q >> 4) & 0xfu) == 0xa && (q >> 16) <= MARVIN_DVCAP_RAW_MAX_LEN;
}

void marvin_dvcap_raw_init(marvin_dvcap_raw_t *d, marvin_dvcap_raw_packet_fn fn, void *user)
{
    memset(d, 0, sizeof(*d));
    d->on_packet = fn;
    d->user = user;
    d->st.len_min = ~0u;
}

static void deliver(marvin_dvcap_raw_t *d, int truncated)
{
    marvin_dvcap_raw_packet_t *p = &d->cur;
    marvin_dvcap_raw_stats_t *s = &d->st;
    p->truncated = truncated;
    p->payload = d->buf;
    p->payload_len = d->nbuf < p->len ? d->nbuf : p->len;
    p->cip_rc = p->cip_rc_swapped = -2;
    memset(&p->cip, 0, sizeof(p->cip));
    p->fill_at = -1;
    p->fill_quadlets = 0;
    p->fill_value = 0;
    for (unsigned i = 0, run = 0; i + 4 <= p->payload_len; i += 4) {
        uint32_t q = d->buf[i] | (uint32_t)d->buf[i + 1] << 8 | (uint32_t)d->buf[i + 2] << 16 |
                     (uint32_t)d->buf[i + 3] << 24;
        int like = !(q >> 21) && ((q >> 16) & 0x1fu);   /* b31 clear, 30:21 zero, an event code */
        uint32_t prev = i ? (d->buf[i - 4] | (uint32_t)d->buf[i - 3] << 8 | (uint32_t)d->buf[i - 2] << 16 |
                             (uint32_t)d->buf[i - 1] << 24) : ~q;
        run = like ? (q == prev ? run + 1 : 1) : 0;
        if (p->fill_at < 0 && run == MARVIN_DVCAP_FILL_RUN) {
            p->fill_at = (int)(i - 4 * (MARVIN_DVCAP_FILL_RUN - 1));
            p->fill_value = q;
        }
        if (p->fill_at >= 0 && run >= MARVIN_DVCAP_FILL_RUN && q == p->fill_value)
            p->fill_quadlets = run;
    }
    if (p->payload_len >= 8) {
        uint8_t sw[8];
        marvin_dvrec_cip_t c2;
        for (int i = 0; i < 8; i++)
            sw[i] = d->buf[(i & ~3) + 3 - (i & 3)];
        p->cip_rc = marvin_dvrec_cip_parse(d->buf, &p->cip);
        p->cip_rc_swapped = marvin_dvrec_cip_parse(sw, &c2);
        if (p->cip_rc != 0 && p->cip_rc_swapped == 0)
            p->cip = c2;
    }
    if (truncated) {
        s->truncated++;
    } else {
        s->packets++;
        s->events[p->event & 0x1f]++;
        if (p->fill_at >= 0) {
            if (!s->fill_packets)
                s->first_fill = p->fill_value;
            s->fill_packets++;
            s->fill_quadlets += p->fill_quadlets;
        }
        if (!p->run)
            s->run_clear++;
        s->channels |= 1ull << (p->channel & 63);
        s->tags |= 1u << (p->tag & 3);
        if (s->packets == 1) {
            s->first_header = p->header;
            s->first_trailer = p->trailer;
        }
        if (p->len == 8)
            s->len_hist[0]++;
        else if (p->len == 488)
            s->len_hist[1]++;
        else if (p->len > 8 && (p->len - 8) % 192 == 0)
            s->len_hist[2]++;
        else
            s->len_hist[3]++;
        if (p->len <= 8) {
            s->empty++;
        } else {
            s->data++;
            if (p->len < s->len_min)
                s->len_min = p->len;
            if (p->len > s->len_max)
                s->len_max = p->len;
            if (s->data == 1) {
                s->first_data_header = p->header;
                s->first_data_trailer = p->trailer;
                memcpy(s->first_cip, d->buf, 8);
            }
            if (p->cip_rc == 0)
                s->cip_wire++;
            else if (p->cip_rc_swapped == 0)
                s->cip_swapped++;
            else
                s->cip_bad++;
            if (p->payload_len >= 16 && (p->cip_rc == 0 || p->cip_rc_swapped == 0) && p->cip.fmt == MARVIN_DVREC_FMT_DV) {
                const uint8_t *b = d->buf + 8;
                uint8_t sw[3] = { b[3], b[2], b[1] };
                if (marvin_dvrec_dif_index(b, NULL) >= 0)
                    s->dif_ok_wire++;
                if (marvin_dvrec_dif_index(sw, NULL) >= 0)
                    s->dif_ok_swapped++;
            }
        }
        /* DBC: empty packets carry the DBC of the next data block, so it runs on across them */
        if (p->cip_rc == 0 || p->cip_rc_swapped == 0) {
            if (d->have_prev_dbc && p->cip.dbc != d->prev_dbc_next)
                s->dbc_breaks++;
            unsigned blocks = p->len > 8 ? (p->len - 8) / p->cip.block_bytes : 0;
            d->prev_dbc_next = (p->cip.dbc + blocks) & 0xffu;
            d->have_prev_dbc = 1;
        }
        if (d->have_prev_cycle && p->cycle != (d->prev_cycle + 1) % 8000u)
            s->cycle_jumps++;
        d->prev_cycle = p->cycle;
        d->have_prev_cycle = 1;
        p->index = s->packets - 1;
    }
    if (d->on_packet)
        d->on_packet(d->user, p);
    d->state = 0;
    d->nbuf = 0;
}

static void gap(marvin_dvcap_raw_t *d)
{
    d->st.gaps++;
    if (d->state != 0)
        deliver(d, 1);
    d->have_prev_dbc = 0;
    d->have_prev_cycle = 0;
}

void marvin_dvcap_raw_gap(marvin_dvcap_raw_t *d)
{
    gap(d);
    d->have_off = 0;
}

void marvin_dvcap_raw_feed(marvin_dvcap_raw_t *d, uint32_t off, uint32_t q)
{
    marvin_dvcap_raw_stats_t *s = &d->st;
    off &= MARVIN_DVCAP_RAW_BUF - 1;
    s->quadlets++;
    int wrapped = 0;
    if (d->have_off && off != d->next_off) {
        /* a header at the buffer start: the FW3226 took the next descriptor (re-read per packet) */
        if (!(off == 0 && d->state == 0))
            gap(d);
    } else if (d->have_off && off == 0 && d->state != 0) {
        wrapped = 1;   /* the packet goes on in the next descriptor's buffer */
    }
    d->have_off = 1;
    d->next_off = (off + 4) & (MARVIN_DVCAP_RAW_BUF - 1);

    if (d->state == 0) {
        int sw = 0;
        if (!header_ok(q)) {
            if (!header_ok(bswap32(q))) {
                s->bad_headers++;
                return;
            }
            sw = 1;
        }
        marvin_dvcap_raw_packet_t *p = &d->cur;
        memset(p, 0, sizeof(*p));
        uint32_t h = sw ? bswap32(q) : q;
        p->off = off;
        p->header = q;
        p->header_swapped = sw;
        p->len = h >> 16;
        p->tag = (h >> 14) & 3u;
        p->channel = (h >> 8) & 0x3fu;
        p->tcode = (h >> 4) & 0xfu;
        p->sy = h & 0xfu;
        if (sw)
            s->header_swapped++;
        if (off == 0)
            s->at_buffer_start++;
        d->need = (p->len + 3) / 4;
        d->nbuf = 0;
        d->state = d->need ? 1 : 2;
        return;
    }
    if (wrapped)
        s->descriptor_wraps++;
    if (d->state == 1) {
        d->buf[d->nbuf++] = (uint8_t)q;
        d->buf[d->nbuf++] = (uint8_t)(q >> 8);
        d->buf[d->nbuf++] = (uint8_t)(q >> 16);
        d->buf[d->nbuf++] = (uint8_t)(q >> 24);
        if (--d->need == 0)
            d->state = 2;
        return;
    }
    marvin_dvcap_raw_packet_t *p = &d->cur;
    uint32_t t = p->header_swapped ? bswap32(q) : q;
    p->trailer = q;
    p->xfer_status = t >> 16;
    p->event = p->xfer_status & 0x1fu;
    p->run = (p->xfer_status >> 15) & 1u;
    p->timestamp = t & 0xffffu;
    p->cycle = t & 0x1fffu;
    deliver(d, 0);
}

void marvin_dvcap_raw_finish(marvin_dvcap_raw_t *d)
{
    if (d->state != 0)
        deliver(d, 1);
}

const char *marvin_dvcap_event_name(unsigned code)
{
    static const char *const n[32] = {
        [0x00] = "evt_no_status", [0x02] = "evt_long_packet", [0x03] = "evt_missing_ack",
        [0x04] = "evt_underrun", [0x05] = "evt_overrun", [0x06] = "evt_descriptor_read",
        [0x07] = "evt_data_read", [0x08] = "evt_data_write", [0x09] = "evt_bus_reset",
        [0x0a] = "evt_timeout", [0x0b] = "evt_tcode_err", [0x0e] = "evt_unknown", [0x0f] = "evt_flushed",
        [0x11] = "ack_complete", [0x12] = "ack_pending", [0x14] = "ack_busy_X", [0x15] = "ack_busy_A",
        [0x16] = "ack_busy_B", [0x1b] = "ack_tardy", [0x1d] = "ack_data_error", [0x1e] = "ack_type_error",
    };
    return code < 32 && n[code] ? n[code] : "?";
}

void marvin_dvcap_raw_packet_print(FILE *fp, const marvin_dvcap_raw_packet_t *p)
{
    fprintf(fp, "  #%llu @%03x hdr %08x%s (len %u, tag %u, ch %u, tcode %x, sy %x)", (unsigned long long)p->index,
            p->off, p->header, p->header_swapped ? " [byte-swapped]" : "", p->len, p->tag, p->channel, p->tcode, p->sy);
    if (p->truncated) {
        fprintf(fp, " TRUNCATED after %u bytes\n", p->payload_len);
        return;
    }
    fprintf(fp, " trl %08x (run %u, evt %02x %s, cycle %u.%04u)", p->trailer, p->run, p->event,
            marvin_dvcap_event_name(p->event), p->timestamp >> 13, p->cycle);
    if (p->payload_len >= 8)
        fprintf(fp, " CIP %s%s dbs %u fn %u dbc %u fmt %02x fdf %02x syt %04x", p->cip_rc == 0 ? "ok"
                : p->cip_rc_swapped == 0 ? "ok byte-reversed" : "BAD", "", p->cip.dbs, p->cip.fn, p->cip.dbc,
                p->cip.fmt, p->cip.fdf, p->cip.syt);
    if (p->fill_at >= 0)
        fprintf(fp, " CUT+FILL at byte %d (%u x %08x)", p->fill_at, p->fill_quadlets, p->fill_value);
    fprintf(fp, " |");
    for (unsigned i = 0; i < p->payload_len && i < 16; i++)
        fprintf(fp, " %02x", p->payload[i]);
    fprintf(fp, "%s\n", p->payload_len > 16 ? " .." : "");
}

int marvin_dvcap_raw_report(FILE *fp, const marvin_dvcap_raw_stats_t *s)
{
    int ok = s->packets > 0;
    fprintf(fp, "raw IR: %llu quadlets, %llu packets (%llu empty, %llu data), %llu truncated by a gap, %llu gap(s), "
            "%llu quadlet(s) skipped looking for a header\n", (unsigned long long)s->quadlets,
            (unsigned long long)s->packets, (unsigned long long)s->empty, (unsigned long long)s->data,
            (unsigned long long)s->truncated, (unsigned long long)s->gaps, (unsigned long long)s->bad_headers);
    if (!s->packets) {
        fprintf(fp, "raw IR: no packet: nothing to answer (camera playing? channel? 99 / 9a?)\n");
        return 0;
    }
    fprintf(fp, "raw IR: channels");
    for (unsigned c = 0; c < 64; c++)
        if (s->channels >> c & 1)
            fprintf(fp, " %u", c);
    fprintf(fp, ", tags");
    for (unsigned t = 0; t < 4; t++)
        if (s->tags >> t & 1)
            fprintf(fp, " %u", t);
    fprintf(fp, "; dataLength: 8 (empty) %llu, 488 (DV) %llu, 8 + n x 192 (HDV) %llu, other %llu",
            (unsigned long long)s->len_hist[0], (unsigned long long)s->len_hist[1], (unsigned long long)s->len_hist[2],
            (unsigned long long)s->len_hist[3]);
    if (s->data)
        fprintf(fp, " (data %u-%u)", s->len_min, s->len_max);
    fprintf(fp, "\n");
    /* Q1: header and trailer layout */
    fprintf(fp, "Q1 header / trailer: first header %08x, trailer %08x; first data packet header %08x, trailer %08x; "
            "%llu header(s) only byte-swapped; %llu trailer(s) without run (b31)\n", s->first_header, s->first_trailer,
            s->first_data_header, s->first_data_trailer, (unsigned long long)s->header_swapped,
            (unsigned long long)s->run_clear);
    if (s->header_swapped || s->run_clear) {
        fprintf(fp, "    -> NOT as assumed (header a value: dataLength 31:16, tcode 7:4 = a; trailer xferStatus 31:16 "
                "with run)\n");
        ok = 0;
    } else {
        fprintf(fp, "    -> as assumed (header a value, trailer = xferStatus 31:16 with run + timeStamp 15:0)\n");
    }
    /* Q2: payload byte order */
    fprintf(fp, "Q2 payload byte order: data packets' CIP ok as written (AD[7:0] first) %llu, ok byte-reversed per "
            "quadlet %llu, neither %llu; DV DIF IDs ok as written %llu, byte-reversed %llu; first CIP %02x %02x %02x "
            "%02x %02x %02x %02x %02x\n", (unsigned long long)s->cip_wire, (unsigned long long)s->cip_swapped,
            (unsigned long long)s->cip_bad, (unsigned long long)s->dif_ok_wire, (unsigned long long)s->dif_ok_swapped,
            s->first_cip[0], s->first_cip[1], s->first_cip[2], s->first_cip[3], s->first_cip[4], s->first_cip[5],
            s->first_cip[6], s->first_cip[7]);
    if (s->cip_swapped > s->cip_wire) {
        fprintf(fp, "    -> SWAPPED: each payload quadlet arrives byte-reversed (the image's parser reads CIPs in wire "
                "order; noByteSwapData or dv_ir must change)\n");
        ok = 0;
    } else if (s->cip_bad || !s->data) {
        fprintf(fp, "    -> %s\n", s->data ? "MIXED / BAD CIPs: look at the packets" : "no data packet: unknown");
        ok = 0;
    } else {
        fprintf(fp, "    -> wire order as assumed\n");
    }
    /* Q3: event codes */
    fprintf(fp, "Q3 xferStatus event codes:");
    for (unsigned e = 0; e < 32; e++)
        if (s->events[e])
            fprintf(fp, " %02x %s %llu;", e, marvin_dvcap_event_name(e), (unsigned long long)s->events[e]);
    fprintf(fp, "\n");
    if (s->events[0x11] != s->packets) {
        fprintf(fp, "    -> not all ack_complete: the image's type-3 rule (previous packet bad if != 11) %s\n",
                s->events[0x11] ? "flags the others" : "would flag EVERY packet");
        ok = 0;
    } else {
        fprintf(fp, "    -> every packet ack_complete (11), as the image assumes for good packets\n");
    }
    /* Q5: descriptor re-reads */
    fprintf(fp, "Q5 descriptors: %llu of %llu packets start at the buffer start, %llu continued across the 4 KB "
            "buffer end\n", (unsigned long long)s->at_buffer_start, (unsigned long long)s->packets,
            (unsigned long long)s->descriptor_wraps);
    fprintf(fp, "    -> %s\n", s->at_buffer_start == s->packets && s->packets > 1
            ? "every packet at offset 0: the FW3226 re-reads the descriptor per packet (harmless)"
            : "packed buffer-fill (packets back to back), as OHCI 1.1 describes");
    fprintf(fp, "continuity (as written): %llu DBC break(s), %llu timeStamp cycle jump(s) (one packet per cycle "
            "expected)\n", (unsigned long long)s->dbc_breaks, (unsigned long long)s->cycle_jumps);
    /* Q4: what the FW3226 writes when its IR FIFO overflows */
    fprintf(fp, "Q4 overflow: %llu packet(s) cut and filled (%llu fill quadlet(s)%s", (unsigned long long)s->fill_packets,
            (unsigned long long)s->fill_quadlets, s->fill_packets ? ", first " : ")\n");
    if (s->fill_packets) {
        fprintf(fp, "%08x: xferStatus %04x, event %02x %s, run clear)\n", s->first_fill, s->first_fill >> 16,
                (s->first_fill >> 16) & 0x1fu, marvin_dvcap_event_name((s->first_fill >> 16) & 0x1fu));
        fprintf(fp, "    -> the FW3226's IR FIFO overflowed: the packet keeps its dataLength, its tail is the repeated "
                "quadlet (look at the trailer and the next header in the dump: where the parser must resync)\n");
        ok = 0;
    }
    return ok;
}

/* --- the raw dump file --------------------------------------------------------------------------- */

void marvin_dvcap_dump_quadlet(FILE *fp, uint32_t off, uint32_t q)
{
    fprintf(fp, "%03x %08x\n", off & 0xfffu, q);
}

void marvin_dvcap_dump_gap(FILE *fp)
{
    fprintf(fp, "gap\n");
}

int marvin_dvcap_dump_parse(const char *line, uint32_t *off, uint32_t *q)
{
    while (*line == ' ' || *line == '\t')
        line++;
    if (*line == 0 || *line == '\n' || *line == '\r' || *line == '#')
        return 0;
    if (!strncmp(line, "gap", 3))
        return 2;
    char *e;
    unsigned long o = strtoul(line, &e, 16);
    if (e == line || (*e != ' ' && *e != '\t') || o > 0xfff)
        return -1;
    const char *v = e;
    while (*v == ' ' || *v == '\t')
        v++;
    unsigned long x = strtoul(v, &e, 16);
    if (e == v || e - v > 8 || (*e && *e != '\n' && *e != '\r' && *e != ' '))
        return -1;
    *off = (uint32_t)o;
    *q = (uint32_t)x;
    return 1;
}

/* --- the IR watchdog ---------------------------------------------------------------------------- */

#define WD_CTX_RUN  0x8000u
#define WD_CTX_DEAD 0x0800u
#define WD_SETTLED_MS 10000u

void marvin_dvcap_wd_init(marvin_dvcap_wd_t *w, int self_resync, uint64_t now_ms)
{
    memset(w, 0, sizeof(*w));
    w->silent_ms0 = 300;
    w->gap_ms = 2000;
    w->max_restarts = 20;
    w->self_resync = self_resync;
    w->silent_ms = w->silent_ms0;
    w->t_quiet = now_ms;
}

static int wd_silent(const marvin_dvcap_wd_t *w, const marvin_dvcap_wd_in_t *in)
{
    return in->had_data && !in->quiet && in->now_ms - w->t_quiet >= w->silent_ms;
}

int marvin_dvcap_wd_wants_ctl(const marvin_dvcap_wd_t *w, const marvin_dvcap_wd_in_t *in)
{
    if (in->regs_ok && (in->s99 & 0x01))
        return 1;
    int moving = (in->regs_ok && w->have_regs && in->p9a != w->p9a) || in->records != w->records;
    return !moving && wd_silent(w, in);
}

int marvin_dvcap_wd_poll(marvin_dvcap_wd_t *w, const marvin_dvcap_wd_in_t *in, int *refused)
{
    if (refused)
        *refused = 0;
    if (w->silent_ms == 0)
        w->silent_ms = w->silent_ms0;
    w->last_resyncs = 0;
    int moving = in->records != w->records;
    if (in->regs_ok) {
        if (w->have_regs) {
            if (in->p9a != w->p9a)
                moving = 1;
            if (w->self_resync && in->r9b != w->r9b) {
                w->last_resyncs = (uint8_t)(in->r9b - w->r9b);
                w->resyncs += w->last_resyncs;
            }
        }
        w->p9a = in->p9a;
        w->r9b = in->r9b;
        w->have_regs = 1;
    }
    w->records = in->records;
    if (moving) {
        w->trailing_silent = 0;
        if (in->now_ms - w->t_restart >= WD_SETTLED_MS)
            w->silent_ms = w->silent_ms0;
    }
    w->desync_polls = (in->regs_ok && (in->s99 & 0x01)) ? w->desync_polls + 1 : 0;
    if (moving || !in->had_data || in->quiet)
        w->t_quiet = in->now_ms;

    int why = MARVIN_DVCAP_WD_NONE;
    if (w->desync_polls >= (w->self_resync ? 2 : 1))
        why = MARVIN_DVCAP_WD_DESYNC;
    else if (in->ctl_ok && ((in->ctl & WD_CTX_DEAD) || !(in->ctl & WD_CTX_RUN)))
        why = MARVIN_DVCAP_WD_DEAD;
    else if (in->ctl_ok && wd_silent(w, in))
        why = MARVIN_DVCAP_WD_SILENT;
    if (why == MARVIN_DVCAP_WD_NONE)
        return why;
    const unsigned used = why == MARVIN_DVCAP_WD_SILENT ? w->trailing_silent : w->restarts_desync + w->restarts_dead;
    if (used >= w->max_restarts || (w->t_restart && in->now_ms - w->t_restart < w->gap_ms)) {
        w->refused++;
        if (refused)
            *refused = 1;
        if (why == MARVIN_DVCAP_WD_SILENT)
            w->t_quiet = in->now_ms;   /* due again only after another silent period */
        return MARVIN_DVCAP_WD_NONE;
    }
    return why;
}

void marvin_dvcap_wd_restarted(marvin_dvcap_wd_t *w, int why, uint64_t now_ms, int regs_ok, uint8_t p9a, uint8_t r9b)
{
    w->restarts++;
    w->trailing_silent = why == MARVIN_DVCAP_WD_SILENT ? w->trailing_silent + 1 : 0;
    if (why == MARVIN_DVCAP_WD_SILENT) {
        w->restarts_silent++;
        if (w->silent_ms < 8000)
            w->silent_ms *= 2;
    } else if (why == MARVIN_DVCAP_WD_DEAD) {
        w->restarts_dead++;
    } else {
        w->restarts_desync++;
    }
    w->t_restart = now_ms;
    w->t_quiet = now_ms;
    w->desync_polls = 0;
    w->have_regs = regs_ok;
    w->p9a = p9a;
    w->r9b = r9b;
}

const char *marvin_dvcap_wd_reason(int why)
{
    switch (why) {
    case MARVIN_DVCAP_WD_DESYNC: return "parser desync (99 b0)";
    case MARVIN_DVCAP_WD_DEAD: return "IR context dead / not running";
    case MARVIN_DVCAP_WD_SILENT: return "silent IR context (no record, no packet)";
    default: return "none";
    }
}

unsigned marvin_dvcap_wd_end_restarts(const marvin_dvcap_wd_t *w, uint64_t records)
{
    return records == w->records ? w->trailing_silent : 0;
}
