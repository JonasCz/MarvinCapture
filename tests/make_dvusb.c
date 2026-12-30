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
 * make_dvusb -- builds a "dv image USB dump" (src/engine/marvin_dvsynth.h: magic "MCDVUSB1", then
 * units of 1 byte endpoint index + one 512-byte packet, in arrival order): the USB stream our own dv
 * FPGA image sends while its isochronous receive runs (docs/reference/stream-format.md, records of
 * docs/reference/fpga-dv.md#ir-records), made from plain DV and MPEG-2 TS files by
 * marvin_dvsynth, so the replay tests can drive the session without a recording of the device.
 *
 * usage: make_dvusb [options] <out.bin> <in.dv|in.ts>[@N]...
 *
 * The inputs are wrapped one after the other into one continuous stream, each by its content: a
 * file that starts with the TS sync byte 0x47 is an MPEG-2 TS (HDV, every 188-byte packet must
 * start with 0x47); one that starts with a DIF header block is DV, whole frames, each frame 144,000
 * or 120,000 bytes by the DSF bit of its own header block (so PAL and NTSC can follow each other,
 * even within one file). "@N" after a name takes only its first N TS packets or DV frames.
 *
 * DV: 6 DIF blocks per isochronous packet and an empty CIP-only packet after every 15 (which the
 * image drops: no record). HDV: 0 to 3 source packets per isochronous packet, repeating 2 3 2 0 2 3
 * 2 1 (about a 25 Mbit/s stream at 8000 cycles a second), SPH = a cycle time stamp. DBC continuous
 * across all inputs, from 0x40; SID 1. Packets alternate EP 0x82 / EP 0x86 and arrive in runs of 8
 * per endpoint (as 4 KB bulk transfers complete), so the host's two-way merge is exercised.
 *
 * Options (defaults in brackets):
 *   --no-junk        accepted for make_ep88's command line; nothing to leave out (an own image's
 *                    stream always starts with the "start" packet, sequence 0)
 *   --xfer N         packets per endpoint per transfer, 0 = each at once [8]
 *   --ep-mode M      0 alternate, 1 EP 0x82 only, 2 alternate with random "full" [0]
 *   --drop-iso A:N   1394-side loss: data packets A .. A+N-1 (from 0) never reach the image
 *   --drop-usb A:N   USB-side loss: USB packets A .. A+N-1 (from 0) never arrive
 *   --damage A:N     data packets A .. A+N-1 recorded with a bad xferStatus (type 3 after)
 *
 * The output depends on the inputs and options only (no clock, no random seed), so the same inputs
 * always give the same dump.
 */

#include "marvin_dvsynth.h"
#include "marvin_fpkt.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DIF_BLOCK 80
#define DV_FRAME_PAL 144000
#define DV_FRAME_NTSC 120000
#define TS_PACKET 188
#define HDV_MAX_PER_PACKET 3

static const unsigned hdv_pattern[] = { 2, 3, 2, 0, 2, 3, 2, 1 };

static FILE *out;
static unsigned long long units;
static unsigned long hdv_step;

static void die(const char *what, const char *path)
{
    fprintf(stderr, "make_dvusb: %s%s%s\n", what, path ? ": " : "", path ? path : "");
    exit(1);
}

static void on_packet(void *user, unsigned ep, const uint8_t *pkt)
{
    (void)user;
    uint8_t e = (uint8_t)ep;
    if (fwrite(&e, 1, 1, out) != 1 || fwrite(pkt, 1, MARVIN_FPKT_SIZE, out) != MARVIN_FPKT_SIZE)
        die("write failed", NULL);
    units++;
}

static int is_dif_frame_start(const uint8_t *p)
{
    return p[0] == 0x1F && p[1] == 0x07 && p[2] == 0x00; /* header block, Dseq 0 */
}

static void wrap_dv(marvin_dvsynth_t *s, FILE *in, const char *path, unsigned long limit)
{
    static uint8_t frame[DV_FRAME_PAL];
    unsigned long frames = 0, pal_frames = 0;
    while (frames < limit) {
        size_t n = fread(frame, 1, DIF_BLOCK, in);
        if (n == 0)
            break;
        if (n != DIF_BLOCK || !is_dif_frame_start(frame)) {
            fprintf(stderr, "make_dvusb: %s: frame %lu does not start with a DIF header block\n", path, frames);
            exit(1);
        }
        int pal = (frame[3] & 0x80) != 0; /* DSF: 625/50 */
        size_t len = pal ? DV_FRAME_PAL : DV_FRAME_NTSC;
        if (fread(frame + DIF_BLOCK, 1, len - DIF_BLOCK, in) != len - DIF_BLOCK) {
            fprintf(stderr, "make_dvusb: %s: frame %lu is cut short\n", path, frames);
            exit(1);
        }
        if (marvin_dvsynth_dv_frame(s, frame, len) != 0)
            die("marvin_dvsynth_dv_frame failed", path);
        frames++;
        pal_frames += (unsigned long)pal;
    }
    if (frames == 0)
        die("no DV frames in", path);
    fprintf(stderr, "make_dvusb: %s: %lu DV frame(s), %lu PAL, %lu NTSC\n", path, frames, pal_frames,
            frames - pal_frames);
}

static void wrap_ts(marvin_dvsynth_t *s, FILE *in, const char *path, unsigned long limit)
{
    uint8_t ts[HDV_MAX_PER_PACKET * TS_PACKET];
    unsigned long packets = 0;
    int eof = 0;
    while (!eof) {
        unsigned want = hdv_pattern[hdv_step++ % (sizeof(hdv_pattern) / sizeof(hdv_pattern[0]))];
        unsigned got = 0;
        while (got < want) {
            uint8_t *p = ts + (size_t)got * TS_PACKET;
            size_t n = packets < limit ? fread(p, 1, TS_PACKET, in) : 0;
            if (n == 0) {
                eof = 1;
                break;
            }
            if (n != TS_PACKET || p[0] != 0x47) {
                fprintf(stderr, "make_dvusb: %s: TS packet %lu is %s\n", path, packets,
                        n != TS_PACKET ? "cut short" : "out of sync (no 0x47)");
                exit(1);
            }
            got++;
            packets++;
        }
        if (got > 0 || (want == 0 && !eof))
            if (marvin_dvsynth_hdv_packet(s, ts, got, NULL) != 0)
                die("marvin_dvsynth_hdv_packet failed", path);
    }
    if (packets == 0)
        die("no TS packets in", path);
    fprintf(stderr, "make_dvusb: %s: %lu TS packet(s)\n", path, packets);
}

static void range_arg(const char *v, uint64_t *at, unsigned *n)
{
    char *end;
    unsigned long long a = strtoull(v, &end, 10);
    if (*end != ':')
        die("expected A:N", v);
    unsigned long c = strtoul(end + 1, &end, 10);
    if (*end)
        die("expected A:N", v);
    *at = a;
    *n = (unsigned)c;
}

int main(int argc, char **argv)
{
    marvin_dvsynth_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.out = on_packet;
    cfg.xfer_packets = 8;
    cfg.sid = 1;
    cfg.dbc_start = 0x40;
    cfg.empty_every = 15;

    int arg = 1;
    while (arg < argc && strncmp(argv[arg], "--", 2) == 0) {
        const char *o = argv[arg++];
        if (strcmp(o, "--no-junk") == 0)
            continue;
        if (arg >= argc)
            die("missing value for", o);
        const char *v = argv[arg++];
        if (strcmp(o, "--xfer") == 0)
            cfg.xfer_packets = (unsigned)strtoul(v, NULL, 10);
        else if (strcmp(o, "--ep-mode") == 0)
            cfg.ep_mode = (unsigned)strtoul(v, NULL, 10);
        else if (strcmp(o, "--drop-iso") == 0)
            range_arg(v, &cfg.drop_iso_at, &cfg.drop_iso_n);
        else if (strcmp(o, "--drop-usb") == 0)
            range_arg(v, &cfg.drop_usb_at, &cfg.drop_usb_n);
        else if (strcmp(o, "--damage") == 0)
            range_arg(v, &cfg.damage_at, &cfg.damage_n);
        else
            die("unknown option", o);
    }
    if (argc - arg < 2) {
        fprintf(stderr, "usage: %s [--no-junk] [--xfer N] [--ep-mode M] [--drop-iso A:N] [--drop-usb A:N] "
                        "[--damage A:N] <out.bin> <in.dv|in.ts>[@N]...\n", argv[0]);
        return 2;
    }

    out = fopen(argv[arg], "wb");
    if (!out)
        die("cannot create", argv[arg]);
    setvbuf(out, NULL, _IOFBF, 1u << 20);
    if (fwrite(MARVIN_DVUSB_MAGIC, 1, MARVIN_DVUSB_MAGIC_LEN, out) != MARVIN_DVUSB_MAGIC_LEN)
        die("write failed", argv[arg]);
    marvin_dvsynth_t *s = marvin_dvsynth_new(&cfg);
    if (!s)
        die("out of memory", NULL);

    for (int i = arg + 1; i < argc; i++) {
        /* name@N: the first N TS packets / DV frames only */
        char path[4096];
        unsigned long limit = (unsigned long)-1;
        snprintf(path, sizeof(path), "%s", argv[i]);
        char *at = strrchr(path, '@');
        if (at && at[1] && strspn(at + 1, "0123456789") == strlen(at + 1)) {
            limit = strtoul(at + 1, NULL, 10);
            *at = 0;
        }
        FILE *in = fopen(path, "rb");
        if (!in)
            die("cannot open", path);
        int c = fgetc(in);
        if (c == EOF)
            die("empty input", path);
        rewind(in);
        if (c == 0x47)
            wrap_ts(s, in, path, limit);
        else if (c == 0x1F)
            wrap_dv(s, in, path, limit);
        else
            die("neither DV (DIF header block) nor MPEG-2 TS (0x47)", path);
        fclose(in);
    }
    marvin_dvsynth_flush(s);
    const marvin_dvsynth_stats_t *st = marvin_dvsynth_stats(s);
    fprintf(stderr, "make_dvusb: %s: %llu USB packets (%llu on EP 0x82, %llu on EP 0x86), %llu records "
                    "(%llu full), %llu isochronous packets (%llu empty)\n",
            argv[arg], units, (unsigned long long)st->usb_out[0], (unsigned long long)st->usb_out[1],
            (unsigned long long)st->records, (unsigned long long)(st->full + st->full_prev_bad),
            (unsigned long long)st->iso_packets, (unsigned long long)st->empty_packets);
    marvin_dvsynth_free(s);
    if (fclose(out) != 0)
        die("write failed", argv[arg]);
    return 0;
}
