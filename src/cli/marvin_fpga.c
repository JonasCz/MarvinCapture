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

/* MarvinFpgaTool: developer tool for our own FPGA images (docs/reference/fpga-tool.md): load an image (after
 * the lint gate), read and write the common and image registers, receive the packet stream from
 * EP 0x82 + EP 0x86 (docs/handoff/stream-format.md) with per-stream statistics, the test-source
 * rate test with forced host stalls, and the pin monitor (fpga/pinmon/README.md).
 *
 * The USB thread runs pinnacle_fpkt_read_loop() and only reaps, copies and resubmits; the loop's
 * worker thread (cfg ring_bytes, --ring-mb) feeds pin_fpkt (CRC, merge, records) and writes the
 * files; the main thread prints the status once a second. --ring-mb 0 puts it all back on the USB
 * thread (the round-13 behaviour, for an A/B). */

#include "avi_writer.h"
#include "marvin_fpga_dvout.h"   /* FW_DV_OUT_DESIGN (load gates) */
#include "pin_acap.h"
#include "pin_acapout.h"
#include "pin_acapdiag.h"
#include "pin_aplay.h"
#include "pin_deck.h"
#include "pin_devsel.h"
#include "pin_u32_unwrap.h"
#include "pin_dvcap.h"
#include "pin_dvrec.h"
#include "pin_fpkt.h"
#include "pin_fs.h"
#include "pin_i2cdec.h"
#include "pin_images.h"
#include "pin_log.h"
#include "pin_pci.h"
#include "pin_thread_boost.h"
#include "pinnacle_analog.h"
#include "pinnacle_bootee.h"
#include "pinnacle_cfg.h"
#include "pinnacle_cfg_vendor.h"
#include "pinnacle_enum.h"
#include "pinnacle_fpkt.h"
#include "pinnacle_fpkt_vendor.h"
#include "pinnacle_fx2ram.h"
#include "pinnacle_fx2ram_files.h"
#include "pinnacle_fx2fw.h"
#include "pinnacle_fx2fw_restore.h"
#include "fx2fw_proto.h"
#include "pinnacle_lock.h"
#include "pinnacle_mode.h"
#include "pinnacle_pciprobe.h"
#include "pinnacle_1394.h"
#include "p1394_transport.h"
#include "p1394_transport_tunnel.h"
#include "p1394_transport_i2c_fx2fw.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define EXIT_OK 0
#define EXIT_USAGE 1
#define EXIT_DEVICE 2
#define EXIT_NODATA 5  /* ran, but no data arrived at all (nothing lost or damaged: no source, no signal) */
#define EXIT_CHECK 4   /* ran, but the data was not as expected (CRC errors, loss, bad test records) */

static volatile int g_stop;
static const char *g_script;   /* fw-stream --script FILE */
static int g_debug;
static const char *g_argv0;

static void on_signal(int sig) { (void)sig; g_stop = 1; }

static void log_sink(pin_log_level_t level, const char *msg, void *user)
{
    (void)user;
    if (level == PIN_LOG_DEBUG && !g_debug)
        return;
    fwrite(msg, 1, strlen(msg), stderr);
}

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int64_t wall_ms_(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static unsigned g_ring_mb = 64;   /* --ring-mb (fw-1394 / fw-dv-capture's reader; run_stream takes opts) */

static void sleep_ms(unsigned ms)
{
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static void usage(void)
{
    fprintf(stderr,
"MarvinFpgaTool: developer tool for our own FPGA images (docs/reference/fpga-tool.md).\n"
"\n"
"Usage: MarvinFpgaTool [-d ID] [--debug] COMMAND [options]\n"
"\n"
"Commands (regs, rd, wr, stream, rate, pinmon, trace work on the image that is running now;\n"
"they first switch its streams off, then select alt 3):\n"
"  load IMAGE.rbf [--force] [--design N] [--dev-image]\n"
"                 load an image: refused unless it is one this build ships (its SHA-256 is in the\n"
"                 image manifest, src/core/pin_images_manifest.c) for its design, and unless\n"
"                 IMAGE.rbf.lint (scripts/re/lint_rbf.py) holds its CRC-32; --force loads a listed\n"
"                 image without the .lint. --dev-image: an unlisted image, only with a passing\n"
"                 .lint. Checks register 00 = 0x4D and the design id (--design, else the file name\n"
"                 or the manifest; hex: 1 dv, 2 acap, 3 aplay, 4 araw, d pinmon, e test/pciprobe).\n"
"                 pciprobe*.rbf or --design e: only with a .lint within pciprobe's pads\n"
"  image-check IMAGE.rbf [--design N] [--force] [--dev-image]\n"
"                 the gates of load (manifest identity, .lint) without a device: exit 0 if load\n"
"                 would go on to the device\n"
"  regs           the common registers 00-17, decoded\n"
"  fifo-probe [--fill F,..] [--probe P,..]\n"
"                 pin monitor debug image (register 2c): in one process, for each fill setting\n"
"                 F of 2c (default 01,03,05,07): FIFO reset, 2c = F, streams on for 50 ms with no\n"
"                 reads queued, streams off, packets sent; then 2c = each P, register 06 (flags).\n"
"                 Ends with 2c = 0 and a FIFO reset\n"
"  cold-check     op 06 (is a design running?) and, if so, registers 00-07 at I2C 0xf0;\n"
"                 changes nothing (no alt setting, no write)\n"
"  reset ADDR, release ADDR\n"
"                 config op 03 / 04 for f0 (FPGA reset, FX2 PA3), 4a (SAA7113), 54 (ADV7179,\n"
"                 FX2 PD1) or f2 (codec) only; prints FX2 port D from the reply. f2 with aplay\n"
"                 running: refused unless register 20 b4 (AC-link) reads 0\n"
"  i2c-wr ADDR SUB BYTE.. , i2c-rd ADDR SUB [N]\n"
"                 I2C write / read (config ops 01 / 02, hex) for 4a (SAA7113) and 54 (ADV7179)\n"
"                 only: up to 59 bytes from sub-address SUB on; no alt change, no FPGA image needed.\n"
"                 aplay interlock: a write setting 4a 11 bit 3 (VPO on) is refused while aplay's\n"
"                 register 20 b1 (PIXOE) reads back set (read right before the write)\n"
"  rd REG [N]     N registers (default 1) from REG on (hex), one I2C read per 60\n"
"  wr REG BYTE..  write bytes (hex) from REG on (register 05 b2/b3 refused). aplay: register 20\n"
"                 b1 (PIXOE) is refused unless SAA7113 4a 11 bit 3 (VPO) reads back clear\n"
"  stream         receive packets: per-stream counters, records\n"
"      --secs N        stop after N seconds (default: Ctrl-C)\n"
"      --ctrl HEX      register 04 while streaming (default 01: streams on)\n"
"      --dump N        print the first N records of each stream (hex)\n"
"      --out FILE      write every record: u8 stream, u8 record type, u16 LE length, payload\n"
"      --raw FILE      write every transfer: u8 endpoint (0x82 / 0x86), 3 zero bytes, u32 LE\n"
"                      length, the bytes (input for the parse command)\n"
"  rate --len L --secs N [--rate US] [--stall MS:EVERY_MS]\n"
"                 test-source rate test: records of L bytes (4..1020, multiple of 4), one\n"
"                 every US microseconds (default 0 = flat out); every record is checked\n"
"                 (counter and contents). --stall: every EVERY_MS ms the host stops\n"
"                 resubmitting reads for MS ms (losses must be whole packets, counted)\n"
"  pinmon [--secs N] [--fsel PIN] [--i2c [--alt N]]\n"
"                 pin monitor image (design d): clock frequencies once a second, then per pad\n"
"                 the level, the share of time high and the edges per second. --fsel: the pad\n"
"                 the fourth frequency meter measures. --i2c: streams off, the snapshots are\n"
"                 polled over I2C (edge counts are then only 'toggling or not'); --alt N\n"
"                 selects alt setting N meanwhile (1: the DV setting, PCI reset released)\n"
"  trace --out FILE.vcd [--group G] [--div N] [--trig-pin P | --chan C] [--mode M] [--pre N]\n"
"        [--wait S] [--alt1 S]\n"
"                 pin monitor image: a triggered trace of the 36 pads of group G (0..3) as a\n"
"                 VCD file, 1024 samples, one every N+1 IFCLK (default 0: 33 ns); trigger on\n"
"                 pin P / channel C with mode now|rise|fall|edge|high|low (default now), N\n"
"                 samples before it (default 512); forced after S seconds (default 5).\n"
"                 --alt1 S: arm with the streams off, alt 1 for S seconds (PRST# released, no I2C\n"
"                 from the tool), alt 3, then collect (E9). Groups with 142/143: I2C decoded\n"
"  pci-status     pciprobe image (design e): control, status word, fault, switched-off reasons,\n"
"                 the bus lines now, tunnel counters (alt 3; no PCI cycle)\n"
"  pci-off        switch the PCI layer off (register 3b, then control 0)\n"
"  pci-scan [--no-par] [--repeat N] [--trhfa MS] [--trace FILE [--trig T] [--post N] [--change]]\n"
"                 PCI session (below): configuration reads with no AD pad high, then with each AD\n"
"                 pad (2..31, pad order) high alone, N times each; counts ok / target abort /\n"
"                 master abort and classifies the pads. Address parity is matched to the predicted\n"
"                 PAR (PAR is not driven; filler pad AD15/22/23/24, retry on target abort) unless\n"
"                 --no-par\n"
"  pci-discover [--mem [--lps]] [--out FILE] [--trhfa MS] [--trace FILE ...]\n"
"                 PCI session: the AD bit-order discovery (docs/handoff/phase1-pci.md section 7):\n"
"                 scan, register-number pads, all 64 register combinations, BAR0 sizing; --mem also\n"
"                 the memory stage (interrupt line, Command = memory enable, IntMaskClear, OHCI\n"
"                 registers read or written and restored). --lps (implies --mem) also powers the\n"
"                 link (HCControl LPS) for the link-core registers and PHY register reads through\n"
"                 PhyControl (PHY writes only: register 7 page select, register 4 Pwr_class bit 2,\n"
"                 both restored), then LPS off. Prints the map as qsf lines (--out FILE)\n"
"  pci OP.. [--par] [--no-retry] [--trhfa MS] [--trace FILE ...]\n"
"                 PCI session running the ops in order (hex, AD in pad order as on the pads):\n"
"                 cfgrd A, cfgwr A D[:BE], memrd A, memwr A D[:BE], status, delay N (IFCLK, hex, <= 1000000),\n"
"                 badpar-a / badpar-d (the next op's address / write data PAR inverted)\n"
"                 raw as typed; --par: the parity handling of pci-scan (the address used is printed)\n"
"  pci-trace [--out FILE]\n"
"                 the trace buffer as it is (text, or VCD for FILE.vcd)\n"
"                 PCI session = image check, streams off, layer off and unfaulted, alt 1 (the FX2\n"
"                 releases PRST#), --trhfa MS (default 1200), layer on; afterwards always: layer\n"
"                 off, alt 3 (PRST# asserted: the FW3226's state is lost). --trace FILE arms the\n"
"                 trace first (--trig tunnel,frame,fault,off; default tunnel; --post N samples after\n"
"                 the trigger, default 384; --change: only samples that differ) and writes it after\n"
"  fx2-verify [--image FILE] [--force]\n"
"                 FX2 RAM check, read-only (handoff 8.7 step 1): f8 probe, 8051 held (0xA0 CPUCS = 1),\n"
"                 the image's code range read back over 0xA0 and compared with the C2 EEPROM image,\n"
"                 CPUCS = 0. The vendor firmware then RE-ENUMERATES by itself (off USB, back in ~3 s\n"
"                 at the same port): the tool waits for it (up to 10 s), re-opens it and probes f8.\n"
"                 ANY FPGA IMAGE IS LOST (its start-up puts port D to inputs). Exit 0 when the\n"
"                 compare matched and the unit came back. Default image by PID:\n"
"                 docs/datasheets/fx2-eeprom/ee700.bin (0212) / ee500.bin (0213), looked up from\n"
"                 the current directory and the tool's upwards; --force: go on with a PID mismatch\n"
"                 or no f8 answer before\n"
"  fx2-dump FILE [--range START:LEN]\n"
"                 hold the 8051, read FX2 RAM (default 0000 to the end of the code RAM; hex,\n"
"                 START even, one RAM range: 0000-3fff or e000-e1ff), release, write it raw to FILE;\n"
"                 then follows the re-enumeration as fx2-verify (the FPGA image is lost)\n"
"  fx2-load FILE.ihx --yes [--expect HEX]\n"
"                 load our own FX2 firmware into RAM (steps 2-3): hold, write the Intel HEX\n"
"                 segments, read back and compare, release, print the f8 answer (--expect: must\n"
"                 be HEX). REPLACES THE RUNNING FX2 FIRMWARE until the unit is replugged (RAM only,\n"
"                 the EEPROM is never written); a failed write or read-back leaves the 8051 held:\n"
"                 replug. Refused without --yes\n"
"  fx2-restore-vendor --yes [--image FILE] [--force]\n"
"                 the vendor firmware back WITHOUT a replug: if ours runs, its POWER_DOWN first (rail off,\n"
"                 FPGA cleared, as a cold box) and the boot loader's I2C speed; then the 8051 held, the\n"
"                 unit's own EEPROM C2 image (by PID: ee700.bin 0212 / ee500.bin 0213; 510 / 710 / Deluxe:\n"
"                 refused, no dump) written to RAM, read back, released; follows the vendor's\n"
"                 re-enumeration and probes f8. Not a full replug: the FX2 itself is not reset (registers\n"
"                 the vendor firmware never writes keep their values; docs/reference/fpga-tool.md). --force: write\n"
"                 the image even if nothing answers the probe (a held / hung 8051)\n"
"      --chunk N       fx2-*: bytes per 0xA0 transfer (even, 2..4096, default 512)\n"
"  ee-dump FILE   read-only dump of the boot EEPROM (24LC64 at 0x51, 8 KB) of a 500/510/700/710\n"
"                 through the VENDOR firmware's own EEPROM read (op 80 02, 16 bytes per read; run it\n"
"                 right after a replug, before any takeover): read twice and compared, checked (C2\n"
"                 header, VID 2304, the unit's PID, CPUCS = 0, GUID at 1fe8 = the unit's), written to\n"
"                 FILE (never overwritten) and compared with docs/datasheets/fx2-eeprom/ee500|ee700.bin\n"
"                 when present. 510 / 710: the vendor op-80 code is first compared with ee700.bin\n"
"                 (refused without it; 500 / 700: when it is found), read with the 8051 held: the\n"
"                 release re-enumerates the unit (followed; any FPGA image is lost). Refused for our\n"
"                 firmware or a vendor f8 answer other than 65.\n"
"                 MovieBox Deluxe: its 128-byte ID EEPROM (0x50) through OUR full firmware (fw-load\n"
"                 --full --yes first; I2C_READ a0 with one address byte, 8 x 16 bytes), read twice,\n"
"                 checked (C0/C2 2304/0206 header, GUID 74-7f = the unit's); --i2c-speed 100|400 first\n"
"Our own FX2 firmware (fx2fw/, docs/handoff/fx2-own-firmware.md; RAM only, a replug restores the vendor's):\n"
"  fw-desc-check [--minimal|--full] [--ihx FILE]\n"
"                 read-only: the image's descriptors (PID / power patched from the device) against\n"
"                 what the device returns for GET_DESCRIPTOR\n"
"  fw-load [--minimal|--full] [--ihx FILE] [--alt N] [--no-guid] [--reload] --yes\n"
"                 takeover: vendor probe, GUID read (--no-guid: not), descriptor compare (refused on\n"
"                 a difference), hold / write / read back / release, SET_CONFIGURATION +\n"
"                 SET_INTERFACE N (default 0), probe. Default: the embedded minimal image.\n"
"                 --reload over our firmware: the GUID comes from its info block (refused if that\n"
"                 has none, unless --no-guid); an all-zero GUID is never stashed\n"
"  fw-probe       which firmware runs (f8): the vendor's or ours, with our probe fields\n"
"  fw-info        the host info block (GUID / PID / state stashed at the load)\n"
"  fw-echo BYTE.. EP1 round trip\n"
"  fw-ports       PORT_READ (IOA IOD OEA OED IOE OEE IOC)\n"
"  fw-port-write PORT MASK VALUE [..]   hex triples; port 0 IOA 1 IOD 2 OEA 3 OED (policy: board.h)\n"
"  fw-line LINE LEVEL                   LINE saa-ce|enc-rst|prst|codec-rst|fpga-blk or 0-4,\n"
"                                       LEVEL low|high|float (aplay: codec-rst only with reg 20 b4 = 0)\n"
"  fw-ifclk 30|48 [--invert]            (48 only while PRST# is held; PRST# never released at 48)\n"
"  fw-fifo-reset\n"
"  fw-i2c-wr ADDR BYTE..  /  fw-i2c-rd ADDR N [WBYTE..]   ADDR 4a, 54 or f0 (8-bit), hex; the first\n"
"                 byte written is the sub-address / register. aplay interlocks as i2c-wr / wr. f0: refused\n"
"                 unless an image of ours runs (CONF_DONE, register 00 = 4d), of the design\n"
"                 --expect-design NAME (or the script's expect-design) names; --any-design: no check\n"
"  fw-i2c-speed 100|400\n"
"  fw-stream [stream options] --alt 3 --pa3-low: as stream, registers through our firmware\n"
"  fw-aplay-out [--fill pad|lines] [--secs N] [--ctrl HEX] [--ep2-only] [--raw-video] [--transfers N] --alt 2\n"
"               --pa3-low\n"
"                 aplay OUT stream test (alt 2): pad records only (SLRD sweep) or generated lines + tone\n"
"                 (video lines coded as the app does; --raw-video: uncoded, for an A/B)\n"
"                 (RUN + --ctrl bits, interlocks apply); status every 200 ms, packet count compared\n"
"  fw-acap-capture [IMAGE.rbf] [--input composite|svideo] [--std pal|ntsc] [--coder on|off]\n"
"                 [--gain DB|agc] [--secs N] [--out BASE] [--yuv] [--test-pattern] [--transfers N]\n"
"                 analog capture with the acap / araw image in one process: loads IMAGE (or uses the\n"
"                 running one), alt 3, PA3 low, SAA7113 (BT.656, or ADC bypass for araw) and AC'97\n"
"                 set-up, streams. acap: BASE.avi (YUY2 + audio; --yuv: BASE.yuv UYVY) + BASE.wav;\n"
"                 araw: BASE.u8 (rawcap format, Y first) + BASE.wav + BASE.txt; the line coder (araw,\n"
"                 S-Video, default on) is switched on once the host knows the Y / C phase; araw:\n"
"                 SAA7113 fixed gain --gain (-3 dB default; agc = the vendor AGC). A stream that\n"
"                 stops (no records for 300 ms) ends the capture with RESULT CHECK\n"
"                 A/B and LONG-line options (acap-image.md section 14): --video-off (stubs only: the FD\n"
"                 bus nearly idle), --aclink-off (AC-link gate closed during the stream: no SYNC /\n"
"                 SDATA_OUT edges, no audio), --codec-hold (codec RESET# low while streaming: BIT_CLK\n"
"                 stopped, no codec activity at all), --i2c-speed 100|400 (FX2 I2C clock for the session),\n"
"                 --i2c-load N (N 8-byte register reads every 100 ms during the stream: I2C traffic as\n"
"                 an aggressor; default 0 = no I2C while streaming), --saa-reg RR=VV (hex, up to 8: SAA7113\n"
"                 writes after the set-up, read back; e.g. 11=04 VPO off). acap_diag image (register 3d b4)\n"
"                 only: --diag-inject 0..3|off (FD injector pattern: 0 all bits each idle cycle, 1 every\n"
"                 2nd, 2 FD0 / pad 7, 3 FD7 / pad 144), --diag-thresh N, --diag-trace FILE (the trace\n"
"                 ring around the first detection); prints the per-line evidence and statistics. acap_acd\n"
"                 image (register 3d b6, AC-link diagnostics) only: --acd-out FILE (per record: u16 LE first\n"
"                 sample index, u8 record byte 5 (b2:0 n, audio flags), n x (s16 L, s16 R), the 12 trailer\n"
"                 bytes; acap-image.md 16.5; scripts/hw/aclink-acd.py reads it)\n"
"  fw-fpga-load IMAGE.rbf [--design X] [--ep2] [--clocks N] [--pulse US] [--force] [--dev-image]\n"
"                 manifest and lint gates as load; PRST# asserted, the image's IFCLK (dv 30 MHz, acap / aplay\n"
"                 48 MHz), PS load, PRST# released only for dv. --design or the file name\n"
"                 (dv*, acap*, aplay*, araw*, pinmon*, pciprobe*) gives the image\n"
"  fw-fpga-status / fw-fpga-abort\n"
"  fw-alt N       SET_INTERFACE N (lasts only until the next tool invocation opens the unit)\n"
"  fw-1394 up | rom NODE [--len N] | avc NODE BYTE.. | idle SECS | reset\n"
"                 the host 1394 stack over the dv image, in this one process: alt 3, PA3 low, streams on\n"
"                 (stream 2 = the FW3226's DMA writes), link_init (GUID into PCI config 70/74), self-IDs and\n"
"                 topology. rom: NODE's config ROM (default 38 quadlets) and identity; avc: one FCP command\n"
"                 (hex bytes), the response or a timeout; idle: serve the bus SECS (owed write responses, bus\n"
"                 resets, keep-alive); reset: a bus reset. NODE 0-62, ffcN or other. Link, layer, streams off\n"
"                 at the end. Needs dv loaded (fw-fpga-load) and our full firmware\n"
"  fw-dv-capture [IMAGE.rbf] [--out PATH] [--secs N] [--play] [--node NODE] [--channel N] [--pause-ms N]\n"
"                [--transfers N] [--raw FILE] [--dump N] [--bus-reset-at SECS]\n"
"                 DV / HDV capture with the dv image (phase 2, IR) in one process: loads IMAGE (or uses the\n"
"                 running dv; another image running: the shipped dv is loaded, said so), link up as\n"
"                 fw-1394 up, the source (the first other node with an oMPR, or --node) connected on its\n"
"                 oPCR[0], IR on the oPCR's channel (else 63; --channel overrides),\n"
"                 --play: AV/C PLAY after the start, STOP at the end. Stream 1 -> pin_dvrec -> PATH.dv\n"
"                 (whole DIF frames, as the app's raw DV sink) / PATH.m2t (188-byte TS packets); a status\n"
"                 line a second, then the summary: frames, DBC breaks (1394 side) vs USB loss, empty packets\n"
"                 skipped, framing overhead, throughput. IR restarted by itself (bounded) on a lasting\n"
"                 desync or a silent context. Reads queued: 256 x 512 bytes per endpoint (~70 ms of DV).\n"
"                 --pause-ms N: the USB reads pause N ms once a second (stall test; 4 transfers queued\n"
"                 unless --transfers). --raw FILE: the image's raw IR mode instead (register 98 b2; --secs\n"
"                 default 0.2; with --pause-ms: an overflow dumped raw): every FW3226 write quadlet to FILE\n"
"                 and decoded (header / trailer layout, byte order, event codes, overflow fill; --dump N).\n"
"                 --bus-reset-at SECS: a bus reset from this process SECS after the start (the connection\n"
"                 is restored as after any reset; a second process opening the box would reset the image)\n"
"  fw-dv-out FILE... [--secs N] [--play] [--channel N] [--speed s100|s200|s400] [--stall-ms N] [--zero-len]\n"
"            [--no-debt] [--no-cycle-match] [--no-fcp-batch] [--image PATH] [--dev-image]\n"
"                 DV / HDV playout + virtual deck with the dvout image (phase 3, IT) in one process: loads\n"
"                 PATH (default fpga/dvout/out/dvout.rbf; 30 MHz, PRST# released), alt 2 (EP 0x02 + 0x06 OUT),\n"
"                 PA3 low, identity 01 = 5 / 'DO', 04 = 01, 55 = 03; link up over the tunnel with the I2C event\n"
"                 drain and the AV/C unit directory; the virtual deck (oMPR / oPCR[0], FCP, AV/C) plays the\n"
"                 FILEs. Transmits once a controller connects oPCR[0], or at once on a local broadcast\n"
"                 connection on --channel N (63: no IRM). Per start: IT reset, S = cycle timer + 2000, template,\n"
"                 prefill, context started with cycleMatch = S (late: again, bounded). --play: PLAY when the\n"
"                 stream runs; --secs N: stop N s after the start (default: the files end or Ctrl-C). A status\n"
"                 line a second (FPGA counters, first writeback vs S, drain, AV/C latency, ContextControl).\n"
"                 Test knobs: --stall-ms N (the OUT writer pauses N ms once a second: forced underruns),\n"
"                 --zero-len (underruns as zero-length packets), --no-debt, --no-cycle-match (start at once).\n"
"                 FCP batching (default): up to 5 tunnel entries per I2C write to the queue port;\n"
"                 --no-fcp-batch: one entry per write (the A/B of round-13 step 2ab). The engine is the\n"
"                 app's too (pin_dvplay_*, MarvinPlayoutDV). Threads: the link (drain, AV/C,\n"
"                 the per-second IT status) is pumped about every 1 ms beside the stream, the stream\n"
"                 never waits for it. A bus reset stops the stream; the virtual deck keeps running (frames\n"
"                 played meanwhile are not sent, counted in the summary). One INFO line per FCP\n"
"                 command (arrival -> write response -> FCP response), the AV/C latency in the status line\n"
"                 and the summary (max / avg / over the 100 ms budget). Status also: ev (drain fill, 9d),\n"
"                 target retries (3d). Fatal: the FW3226 writes no IT status (phase3 open question 3)\n"
"                 RESULT OK: no framing error, no block overrun, first data writeback = S, no underruns\n"
"                 (unless --stall-ms), writebacks clean; NO DATA (exit 5): nothing was transmitted\n"
"  dv-raw FILE [--dump N]  offline: decode a fw-dv-capture --raw dump\n"
"  fw-script FILE fw-* commands, one per line, in one process (no PA3 / image reset in between): fw-1394\n"
"                 lines share one link; `sleep MS` serves the bus while it is up; a line ending in ' !' goes\n"
"                 on after a failure. Not in a script: fw-load / -desc-check / -probe / -stream / -aplay-out /\n"
"                 -acap-capture / -dv-capture. `expect-design NAME` (dv, acap, aplay, araw, dvout, ...): the\n"
"                 running image is checked at once (refused: what runs, what is needed, how to load it) and\n"
"                 again before the next f0 line after fw-fpga-load / fw-power / fw-fpga-abort\n"

"  fw-power up|down|status|cycle [--off-ms N]   FPGA / analog power (PA1, active low; 500/510/700/710,\n"
"                 proto 1.3; the Deluxe has none). up = the vendor `0c 01` (resets / nCONFIG held, 250 ms\n"
"                 settle), down = `0c 00` (outputs safe, then the rail off); refused in a streaming alt or\n"
"                 during a load. cycle = down, N ms off (default 500, a guess), up: a hardware reset of the\n"
"                 FPGA and the analog section without a replug (the FPGA is unconfigured afterwards)\n"
"  Each invocation opens the unit with SET_CONFIGURATION: it starts in alt 0, and with our full\n"
"  firmware (0.3) PA3 is raised (FPGA I2C block held: no 0xf0 access; aplay clears RUN / PIXOE /\n"
"  AC-link). Only `fw-line fpga-blk low` and --pa3-low lower PA3 (vendor firmware: release f0 and\n"
"  its alt 2 / 3). For the fw-* commands that need our firmware:\n"
"      --alt N         SET_INTERFACE N right after the open, before the command\n"
"      --pa3-low       then LINE fpga-blk low (PA3 low), before the command\n"
"      --any-design    no running-image check before image register access (fw-i2c-* f0, fw-aplay-out,\n"
"                      fw-dv-capture, fw-stream): generic register access on any image\n"
"      --expect-design NAME  fw-i2c-rd / -wr f0, fw-stream: refuse unless that design runs\n"
"  parse RAWFILE [--dump N] [--out FILE] [--vcd FILE]\n"
"                 offline: run a --raw file through the parser and print the counters (and the\n"
"                 pin monitor's table; --vcd writes a whole trace found in it)\n"
"\n"
"Common stream options (stream, rate, pinmon, trace):\n"
"  --ep2-only          single-endpoint mode: register 05 b4 set, reads on EP 0x82 only\n"
"  --transfers N       transfers queued per endpoint (default 16; fw-acap-capture: the core's acap / araw\n"
"                      queue table, pinnacle_mode_usbq; 1..8192)\n"
"  --transfer-kb N     size of each (default 64, fw-acap-capture the table's; a transfer completes when\n"
"                      full or at a zero-length packet; dv: 512 B unless the firmware advertises ZEROLENIN)\n"
"  --ring-mb N         the USB thread hands the data to a worker through an N MiB ring (default 64; the\n"
"                      parsing, files and logging run there); 0 = all on the USB thread (the old way, A/B)\n"
"  --timeout MS        give up a missing packet after MS ms (default 1000)\n"
"Global:\n"
"  -d ID               device id or serial (default: the first free unit)\n"
"  --debug             debug log\n"
"\n"
"Exit codes: 0 ok, 1 usage, 2 device error, 4 the data was not as expected.\n");
}

/* ------------------------------------------------------------------ argument helpers */

/* The serial as on the box label ("...61702907": the IEEE GUID's low word in decimal; owner's rule,
 * pin_devsel_serial_text) from the GUID in IEEE order (hi = 00308d12, lo = 03ad82fb on the 500). */
static const char *sn_ieee(uint32_t hi, uint32_t lo, char *buf, size_t cap)
{
    char hex[17];
    snprintf(hex, sizeof(hex), "%08X%08X", (unsigned)hi, (unsigned)lo);
    pin_devsel_serial_text(hex, buf, cap);
    return buf;
}

/* ... from the 8 GUID bytes as stored / read from the FX2 (EUI-64 least significant byte first:
 * fb 82 ad 03 12 8d 30 00 on the 500); the Deluxe's fallback constant (ID EEPROM not read) gets " (not unique)" */
static const char *sn_stored(const uint8_t g[8], char *buf, size_t cap)
{
    char hex[17];
    snprintf(hex, sizeof(hex), "%02X%02X%02X%02X%02X%02X%02X%02X", g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7]);
    sn_ieee((uint32_t)g[7] << 24 | (uint32_t)g[6] << 16 | (uint32_t)g[5] << 8 | g[4],
            (uint32_t)g[3] << 24 | (uint32_t)g[2] << 16 | (uint32_t)g[1] << 8 | g[0], buf, cap);
    if (!pin_devsel_serial_unique(hex)) {
        size_t n = strlen(buf);
        snprintf(buf + n, cap > n ? cap - n : 0, " (not unique)");
    }
    return buf;
}

static int parse_hex(const char *s, unsigned max, unsigned *v)
{
    char *end = NULL;
    unsigned long x = strtoul(s, &end, 16);
    if (!*s || *end || x > max)
        return -1;
    *v = (unsigned)x;
    return 0;
}

typedef struct {
    int ep2_only;
    int raw_video;                /* fw-aplay-out: video lines uncoded (A/B against the line coding) */
    unsigned transfers, transfer_kb, timeout_ms;
    unsigned transfer_bytes;      /* 0: transfer_kb x 1024 */
    int have_transfer_kb;
    unsigned ring_mb;             /* the read loop's worker ring (MiB); 0 = cb on the USB thread */
    double secs;
    unsigned ctrl;
    unsigned dump;
    const char *out, *raw, *vcd;
    unsigned len, rate_us, stall_ms, stall_every;
    int have_len;
    const char *image;
    int force;
    int dev_image;                /* load / fw-fpga-load: an image not in the manifest (.lint must pass) */
    unsigned design;
    /* pinmon / trace */
    int i2c_only, alt;
    int fsel_pin;                 /* -1 = leave */
    unsigned group, div, chan, mode, pre;
    double wait_secs;
    const char *fill, *probe;     /* fifo-probe */
    int trig_pin;                 /* -1: --chan given (or none) */
    /* PCI (pciprobe) */
    unsigned trhfa_ms;            /* 0: default */
    int mem, change, noretry, lps;
    double alt1_secs;             /* trace: arm, then alt 1 for this long, back to alt 3, collect (E9) */
    int no_par, use_par;          /* pci-scan --no-par; pci --par */
    unsigned repeat;
    const char *trace;            /* --trace FILE: arm before the ops, write after */
    unsigned trig_mask, post;
    /* fx2-verify / fx2-dump / fx2-load */
    int yes, have_range, expect_version;
    unsigned chunk, range_start, range_len;
    /* fw-* (our own FX2 firmware) */
    int fw_variant;               /* -1 default (minimal), 0 --minimal, 1 --full */
    const char *ihx;
    int no_guid, reload, use_ep2, invert, alt_given, have_clocks, have_pulse, desc_only;
    int pa3_low;                  /* fw-*: LINE fpga-blk low after the open (and after --alt) */
    int any_design;               /* --any-design: no running-image check before image register access */
    unsigned expect_design;       /* --expect-design NAME: fw-i2c-rd / -wr f0 need that design (0: any of ours) */
    unsigned clocks, pulse;
    unsigned off_ms;              /* fw-power cycle --off-ms (0 = the core's default) */
    /* fw-acap-capture */
    const char *input, *coder, *std_name, *gain;
    int test_pattern, yuv;
    int video_off, aclink_off;    /* fw-acap-capture A/B: stubs only / AC-link gate closed while streaming */
    int codec_hold;               /* fw-acap-capture A/B: codec RESET# (PD3) held low while streaming */
    uint8_t saa_reg[8][2];        /* fw-acap-capture --saa-reg RR=VV: SAA7113 writes after the set-up */
    unsigned n_saa_reg;
    unsigned i2c_speed;           /* 100 / 400 kHz for the session (0 = leave) */
    unsigned i2c_load;            /* register reads per 100 ms during the stream (I2C as an aggressor) */
    int diag_inject;              /* acap_diag: injector pattern 0..3, -1 off */
    int diag_thresh;              /* acap_diag: register 39, -1 = the image's default */
    const char *diag_trace;       /* acap_diag: write the trace ring here */
    const char *acd_out;          /* acap_acd: per-record samples + AC-link trailer */
    /* fw-dv-capture */
    int play, channel;            /* channel -1 = from the oPCR / 63 */
    unsigned pause_ms;
    double bus_reset_at;          /* --bus-reset-at SECS: a bus reset from this process (0 = none) */
    int have_transfers, have_secs;
    const char *node;
} opts_t;

static int parse_trig(const char *v, unsigned *mask);

/* Parses the options after the command; positional arguments go to pos[]. */
static int parse_opts(int argc, char **argv, int i, opts_t *o, const char **pos, int *npos, int maxpos)
{
    for (; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
#define NEEDV() do { if (!v) { fprintf(stderr, "error: %s needs a value\n", a); return -1; } i++; } while (0)
        if (!strcmp(a, "--ep2-only")) o->ep2_only = 1;
        else if (!strcmp(a, "--raw-video")) o->raw_video = 1;
        else if (!strcmp(a, "--ring-mb")) { NEEDV(); o->ring_mb = (unsigned)atoi(v); }
        else if (!strcmp(a, "--transfers")) { NEEDV(); o->transfers = (unsigned)atoi(v); o->have_transfers = 1; }
        else if (!strcmp(a, "--transfer-kb")) { NEEDV(); o->transfer_kb = (unsigned)atoi(v); o->have_transfer_kb = 1; }
        else if (!strcmp(a, "--timeout")) { NEEDV(); o->timeout_ms = (unsigned)atoi(v); }
        else if (!strcmp(a, "--secs")) { NEEDV(); o->secs = atof(v); o->have_secs = 1; }
        else if (!strcmp(a, "--ctrl")) {
            NEEDV();
            if (parse_hex(v, 0xff, &o->ctrl)) { fprintf(stderr, "error: --ctrl HEX\n"); return -1; }
        } else if (!strcmp(a, "--dump")) { NEEDV(); o->dump = (unsigned)atoi(v); }
        else if (!strcmp(a, "--out")) { NEEDV(); o->out = v; }
        else if (!strcmp(a, "--raw")) { NEEDV(); o->raw = v; }
        else if (!strcmp(a, "--vcd")) { NEEDV(); o->vcd = v; }
        else if (!strcmp(a, "--len")) { NEEDV(); o->len = (unsigned)atoi(v); o->have_len = 1; }
        else if (!strcmp(a, "--rate")) { NEEDV(); o->rate_us = (unsigned)atoi(v); }
        else if (!strcmp(a, "--stall")) {
            NEEDV();
            if (sscanf(v, "%u:%u", &o->stall_ms, &o->stall_every) != 2 || !o->stall_ms ||
                o->stall_every <= o->stall_ms) {
                fprintf(stderr, "error: --stall MS:EVERY_MS (EVERY_MS > MS > 0)\n");
                return -1;
            }
        } else if (!strcmp(a, "--force")) o->force = 1;
        else if (!strcmp(a, "--dev-image")) o->dev_image = 1;
        else if (!strcmp(a, "--i2c")) o->i2c_only = 1;
        else if (!strcmp(a, "--alt")) { NEEDV(); o->alt = atoi(v); o->alt_given = 1; }
        else if (!strcmp(a, "--minimal")) o->fw_variant = 0;
        else if (!strcmp(a, "--full")) o->fw_variant = 1;
        else if (!strcmp(a, "--ihx")) { NEEDV(); o->ihx = v; }
        else if (!strcmp(a, "--no-guid")) o->no_guid = 1;
        else if (!strcmp(a, "--reload")) o->reload = 1;
        else if (!strcmp(a, "--pa3-low")) o->pa3_low = 1;
        else if (!strcmp(a, "--any-design")) o->any_design = 1;
        else if (!strcmp(a, "--expect-design")) {
            NEEDV();
            if (!(o->expect_design = pin_image_design_by_name(v))) {
                fprintf(stderr, "error: --expect-design NAME: dv, acap, aplay, araw, dvout, pinmon, pciprobe, an "
                        "image name or a hex id\n");
                return -1;
            }
        }
        else if (!strcmp(a, "--ep2")) o->use_ep2 = 1;
        else if (!strcmp(a, "--invert")) o->invert = 1;
        else if (!strcmp(a, "--clocks")) { NEEDV(); o->clocks = (unsigned)atoi(v); o->have_clocks = 1; }
        else if (!strcmp(a, "--pulse")) { NEEDV(); o->pulse = (unsigned)atoi(v); o->have_pulse = 1; }
        else if (!strcmp(a, "--off-ms")) { NEEDV(); o->off_ms = (unsigned)atoi(v); }
        else if (!strcmp(a, "--input")) { NEEDV(); o->input = v; }
        else if (!strcmp(a, "--coder")) { NEEDV(); o->coder = v; }
        else if (!strcmp(a, "--gain")) { NEEDV(); o->gain = v; }
        else if (!strcmp(a, "--std")) { NEEDV(); o->std_name = v; }
        else if (!strcmp(a, "--test-pattern")) o->test_pattern = 1;
        else if (!strcmp(a, "--video-off")) o->video_off = 1;
        else if (!strcmp(a, "--aclink-off")) o->aclink_off = 1;
        else if (!strcmp(a, "--codec-hold")) o->codec_hold = 1;
        else if (!strcmp(a, "--saa-reg")) {
            NEEDV();
            unsigned r, val;
            char tail;
            if (o->n_saa_reg >= 8 || sscanf(v, "%x=%x%c", &r, &val, &tail) != 2 || r > 0xff || val > 0xff) {
                fprintf(stderr, "error: --saa-reg RR=VV (hex, at most 8)\n");
                return -1;
            }
            o->saa_reg[o->n_saa_reg][0] = (uint8_t)r;
            o->saa_reg[o->n_saa_reg][1] = (uint8_t)val;
            o->n_saa_reg++;
        }
        else if (!strcmp(a, "--i2c-speed")) {
            NEEDV();
            o->i2c_speed = (unsigned)atoi(v);
            if (o->i2c_speed != 100 && o->i2c_speed != 400) { fprintf(stderr, "error: --i2c-speed 100|400\n"); return -1; }
        } else if (!strcmp(a, "--i2c-load")) { NEEDV(); o->i2c_load = (unsigned)atoi(v); }
        else if (!strcmp(a, "--diag-inject")) {
            NEEDV();
            if (!strcmp(v, "off")) o->diag_inject = -1;
            else if (v[0] >= '0' && v[0] <= '3' && !v[1]) o->diag_inject = v[0] - '0';
            else { fprintf(stderr, "error: --diag-inject 0..3|off\n"); return -1; }
        } else if (!strcmp(a, "--diag-thresh")) { NEEDV(); o->diag_thresh = atoi(v); }
        else if (!strcmp(a, "--diag-trace")) { NEEDV(); o->diag_trace = v; }
        else if (!strcmp(a, "--acd-out")) { NEEDV(); o->acd_out = v; }
        else if (!strcmp(a, "--play")) o->play = 1;
        else if (!strcmp(a, "--node")) { NEEDV(); o->node = v; }
        else if (!strcmp(a, "--channel")) {
            NEEDV();
            char *e;
            long ch = strtol(v, &e, 10);
            if (*e || ch < 0 || ch > 63) { fprintf(stderr, "error: --channel 0..63\n"); return -1; }
            o->channel = (int)ch;
        } else if (!strcmp(a, "--pause-ms")) {
            NEEDV();
            o->pause_ms = (unsigned)atoi(v);
            if (o->pause_ms < 1 || o->pause_ms > 500) { fprintf(stderr, "error: --pause-ms 1..500\n"); return -1; }
        }
        else if (!strcmp(a, "--bus-reset-at")) {
            NEEDV();
            o->bus_reset_at = atof(v);
            if (!(o->bus_reset_at > 0)) { fprintf(stderr, "error: --bus-reset-at SECS > 0\n"); return -1; }
        }
        else if (!strcmp(a, "--yuv")) o->yuv = 1;
        else if (!strcmp(a, "--fsel")) { NEEDV(); o->fsel_pin = atoi(v); }
        else if (!strcmp(a, "--group")) { NEEDV(); o->group = (unsigned)atoi(v); }
        else if (!strcmp(a, "--div")) { NEEDV(); o->div = (unsigned)atoi(v); }
        else if (!strcmp(a, "--chan")) { NEEDV(); o->chan = (unsigned)atoi(v); }
        else if (!strcmp(a, "--trig-pin")) { NEEDV(); o->trig_pin = atoi(v); }
        else if (!strcmp(a, "--mode")) {
            NEEDV();
            static const char *m[] = { "now", "rise", "fall", "edge", "high", "low" };
            o->mode = 99;
            for (unsigned k = 0; k < 6; k++)
                if (!strcmp(v, m[k]))
                    o->mode = k;
            if (o->mode == 99) { fprintf(stderr, "error: --mode now|rise|fall|edge|high|low\n"); return -1; }
        }
        else if (!strcmp(a, "--pre")) { NEEDV(); o->pre = (unsigned)atoi(v); }
        else if (!strcmp(a, "--wait")) { NEEDV(); o->wait_secs = atof(v); }
        else if (!strcmp(a, "--fill")) { NEEDV(); o->fill = v; }
        else if (!strcmp(a, "--script")) { NEEDV(); g_script = v; }
        else if (!strcmp(a, "--probe")) { NEEDV(); o->probe = v; }
        else if (!strcmp(a, "--trhfa")) { NEEDV(); o->trhfa_ms = (unsigned)atoi(v); }
        else if (!strcmp(a, "--mem")) o->mem = 1;
        else if (!strcmp(a, "--lps")) { o->lps = 1; o->mem = 1; }
        else if (!strcmp(a, "--alt1")) { NEEDV(); o->alt1_secs = atof(v); }
        else if (!strcmp(a, "--change")) o->change = 1;
        else if (!strcmp(a, "--no-retry")) o->noretry = 1;
        else if (!strcmp(a, "--no-par")) o->no_par = 1;
        else if (!strcmp(a, "--par")) o->use_par = 1;
        else if (!strcmp(a, "--repeat")) { NEEDV(); o->repeat = (unsigned)atoi(v); }
        else if (!strcmp(a, "--trace")) { NEEDV(); o->trace = v; }
        else if (!strcmp(a, "--post")) { NEEDV(); o->post = (unsigned)atoi(v); }
        else if (!strcmp(a, "--trig")) {
            NEEDV();
            if (parse_trig(v, &o->trig_mask)) { fprintf(stderr, "error: --trig tunnel,frame,fault,off|none\n"); return -1; }
        }
        else if (!strcmp(a, "--yes")) o->yes = 1;
        else if (!strcmp(a, "--image")) { NEEDV(); o->image = v; }
        else if (!strcmp(a, "--chunk")) {
            NEEDV();
            o->chunk = (unsigned)atoi(v);
            if (o->chunk < 2 || o->chunk > PINNACLE_FX2RAM_CHUNK_MAX || (o->chunk & 1)) {
                fprintf(stderr, "error: --chunk N (even, 2..4096)\n");
                return -1;
            }
        } else if (!strcmp(a, "--expect")) {
            NEEDV();
            unsigned x;
            if (parse_hex(v, 0xff, &x)) { fprintf(stderr, "error: --expect HEX (one byte)\n"); return -1; }
            o->expect_version = (int)x;
        } else if (!strcmp(a, "--range")) {
            NEEDV();
            char *colon = strchr(v, ':');
            char head[16];
            if (!colon || (size_t)(colon - v) >= sizeof(head)) { fprintf(stderr, "error: --range START:LEN (hex)\n"); return -1; }
            memcpy(head, v, (size_t)(colon - v));
            head[colon - v] = 0;
            if (parse_hex(head, 0xffff, &o->range_start) || parse_hex(colon + 1, 0x10000, &o->range_len) ||
                !o->range_len) {
                fprintf(stderr, "error: --range START:LEN (hex)\n");
                return -1;
            }
            o->have_range = 1;
        }
        else if (!strcmp(a, "--design")) {
            NEEDV();
            if (parse_hex(v, 0xf, &o->design) && !(o->design = pin_image_design_by_name(v))) {
                fprintf(stderr, "error: --design HEX (1..e) or a design name (dv, acap, aplay, araw, dvout, ...)\n");
                return -1;
            }
        } else if (a[0] == '-' && a[1] == '-') {
            fprintf(stderr, "error: unknown option %s (--help)\n", a);
            return -1;
        } else {
            if (*npos >= maxpos) {
                fprintf(stderr, "error: too many arguments at %s\n", a);
                return -1;
            }
            pos[(*npos)++] = a;
        }
#undef NEEDV
    }
    return 0;
}

/* ------------------------------------------------------------------ device */

typedef struct {
    pinnacle_lock_t *lock;
    pinnacle_device_t dev;
    pinnacle_fpkt_t f;
    int open;
    pinnacle_fx2fw_t *fw;         /* fw-stream: register access through our firmware (I2C op) */
} devctx_t;

/* register access for run_stream: the vendor config ops, or our firmware's I2C op (fw-stream) */
static int rs_wr(devctx_t *d, uint8_t reg, uint8_t v)
{
    if (!d->fw)
        return pinnacle_fpkt_write_reg(&d->f, reg, v) == PINNACLE_OK ? 0 : -1;
    uint8_t b[2] = { reg, v };
    int acked = 0;
    return pinnacle_fx2fw_i2c_write(d->fw, PINNACLE_FPKT_I2C, b, 2, &acked) == PINNACLE_FX2FW_OK && acked == 2 ? 0 : -1;
}

static int rs_rd(devctx_t *d, uint8_t reg, uint8_t *v, unsigned n)
{
    if (!d->fw)
        return pinnacle_fpkt_read(&d->f, reg, v, n) == PINNACLE_OK ? 0 : -1;
    return pinnacle_fx2fw_i2c_read(d->fw, PINNACLE_FPKT_I2C, &reg, 1, v, (int)n) == PINNACLE_FX2FW_OK ? 0 : -1;
}

static int dev_open(devctx_t *d, const char *want)
{
    memset(d, 0, sizeof(*d));
    char id[PINNACLE_ENUM_ID_MAX] = "", err[512];
    pin_device_info_t info;
    if (pin_devsel_choose(PINNACLE_OUT_DV, want, id, sizeof(id), &info, err, sizeof(err)) != 0) {
        fprintf(stderr, "error: %s\n", err);
        return -1;
    }
    pinnacle_status_t st = pinnacle_lock_acquire(id, &d->lock);
    if (st != PINNACLE_OK) {
        fprintf(stderr, "error: the device %s is %s\n", id, st == PINNACLE_ERR_BUSY ? "in use" : "not lockable");
        return -1;
    }
    if ((st = pinnacle_open_by_id(&d->dev, id)) != PINNACLE_OK) {
        fprintf(stderr, "error: cannot open %s: %s\n", id, pinnacle_strerror(st));
        pinnacle_lock_release(d->lock);
        return -1;
    }
    d->open = 1;
    fprintf(stderr, "Device: %s (%s)\n", d->dev.model ? d->dev.model->name : info.name, id);
    return 0;
}

static void dev_close(devctx_t *d)
{
    if (d->open)
        pinnacle_close(&d->dev);
    if (d->lock)
        pinnacle_lock_release(d->lock);
    memset(d, 0, sizeof(*d));
}

static int dev_attach(devctx_t *d, unsigned design)
{
    pinnacle_status_t st = pinnacle_fpkt_attach(&d->f, &d->dev, design);
    char why[240], run[48];
    if (st != PINNACLE_OK) {
        /* pinnacle_fpkt_attach fills magic / design before it refuses another design */
        uint8_t id[2] = { d->f.magic, d->f.design };
        if (d->f.magic && pin_image_running_check(1, 1, id, design, why, sizeof(why)) != PIN_RUNNING_OK)
            fprintf(stderr, "error: refused: %s (--design): load the right image first (load IMAGE.rbf)\n", why);
        else if (st == PINNACLE_ERR_NOT_READY)
            /* not the core's "needs a power cycle": these commands ask the vendor firmware's op 06, which
             * our firmware answers 00 (seen on a 510 with dv running: fw-i2c-rd f0 read 4d 01) */
            fprintf(stderr, "error: no image reported running (op 06). With our FX2 firmware this command does not "
                    "apply: use the fw-* commands (fw-probe, fw-i2c-rd f0 N 00 --any-design, fw-stream)\n");
        else
            fprintf(stderr, "error: no own image running (load one first): %s\n", pinnacle_strerror(st));
        return -1;
    }
    pin_image_design_text(d->f.design, run, sizeof(run));
    fprintf(stderr, "Image: %s, format %u, HDL revision %u\n", run, d->f.version, d->f.revision);
    return 0;
}

/* ------------------------------------------------------------------ load / regs / rd / wr */

static void print_pads(const char *name, const uint8_t *p, unsigned n)
{
    fprintf(stderr, "  %-7s", name);
    if (!n)
        fprintf(stderr, " (none)");
    for (unsigned i = 0; i < n; i++)
        fprintf(stderr, "%s%u", i ? "," : " ", p[i]);
    fprintf(stderr, "\n");
}

/* 1 if the image file name says it is the pin monitor (pinmon*.rbf) */
static int named_pinmon(const char *path)
{
    const char *b = path;
    for (const char *q = path; *q; q++)
        if (*q == '/' || *q == '\\')
            b = q + 1;
    return !strncmp(b, "pinmon", 6);
}

static int named_prefix(const char *path, const char *prefix)
{
    const char *b = path;
    for (const char *q = path; *q; q++)
        if (*q == '/' || *q == '\\')
            b = q + 1;
    return !strncmp(b, prefix, strlen(prefix));
}

/* pciprobe (design e) drives PCI pads: it is loaded only with a passing .lint whose pad lists are
 * within its own (pin_pci_lint_pciprobe_ok), --force or not. Returns 0 to go on. */
static int pciprobe_lint_ok(const char *image)
{
    pin_fpkt_lint_t lt;
    char why[200];
    int lr = pin_fpkt_lint_read(image, &lt);
    if (lr != PIN_FPKT_LINT_OK) {
        fprintf(stderr, "error: not loaded as pciprobe: %s (--force does not apply to PCI images)\n",
                pin_fpkt_lint_text(lr));
        return -1;
    }
    if (!pin_pci_lint_pciprobe_ok(&lt, why, sizeof(why))) {
        fprintf(stderr, "error: not loaded as pciprobe: %s\n", why);
        return -1;
    }
    fprintf(stderr, "Pad lists are within pciprobe's own (fpga/pciprobe/pads.sh)\n");
    return 0;
}

/* The dv image (design 1) drives PCI pads and FD: same rule, its own lists (pin_pci_lint_dv_ok). */
static int dv_lint_ok(const char *image)
{
    pin_fpkt_lint_t lt;
    char why[200];
    int lr = pin_fpkt_lint_read(image, &lt);
    if (lr != PIN_FPKT_LINT_OK) {
        fprintf(stderr, "error: not loaded as the dv image: %s (--force does not apply to PCI images)\n",
                pin_fpkt_lint_text(lr));
        return -1;
    }
    if (!pin_pci_lint_dv_ok(&lt, why, sizeof(why))) {
        fprintf(stderr, "error: not loaded as the dv image: %s\n", why);
        return -1;
    }
    fprintf(stderr, "Pad lists are within the dv image's own (fpga/dv/pads.sh)\n");
    return 0;
}

/* The image's identity (pin_images.h): one this build ships, listed in the manifest for o->design
 * (0: any; o->design then becomes the listed one). No revisions: app, firmware and bitstreams ship
 * together. An unlisted image only with --dev-image and a passing .lint (--force does not apply to
 * it); an image listed for another design is refused either way. Returns 0 to go on. */
static int image_identity(opts_t *o)
{
    const pin_image_entry_t *m = NULL;
    char why[600];
    int r = pin_image_verify_file(o->image, o->design, &m, why, sizeof(why));
    if (r == PIN_IMAGE_OK) {
        fprintf(stderr, "Image identity: %s (design %x), sha256 %.16s..., listed in this build's manifest\n",
                m->name, m->design, m->sha256);
        o->design = m->design;
        return 0;
    }
    fprintf(stderr, "error: %s\n", why);
    if (r == PIN_IMAGE_UNREADABLE || r == PIN_IMAGE_OTHER_DESIGN)
        return -1;
    if (!o->dev_image) {
        fprintf(stderr, "Not loaded. (Developers: --dev-image loads an unlisted image if its .lint passes.)\n");
        return -1;
    }
    pin_fpkt_lint_t lt;
    int lr = pin_fpkt_lint_read(o->image, &lt);
    if (lr != PIN_FPKT_LINT_OK) {
        fprintf(stderr, "error: not loaded: --dev-image needs a passing .lint: %s (--force does not apply)\n",
                pin_fpkt_lint_text(lr));
        return -1;
    }
    fprintf(stderr, "--dev-image: loading it as a development image (not in the manifest; its .lint passes)\n");
    o->force = 0;
    return 0;
}

/* The lint result and its pad lists; for a pin monitor image (--design d or pinmon*.rbf) also the
 * pin monitor's own rule. Returns 0 to go on with the load. */
static int lint_report(const opts_t *o, int pinmon)
{
    pin_fpkt_lint_t lt;
    int lr = pin_fpkt_lint_read(o->image, &lt);
    fprintf(stderr, "Image file: %s (CRC-32 %08x): %s\n", o->image, lt.image_crc, pin_fpkt_lint_text(lr));
    if (lr == PIN_FPKT_LINT_NO_IMAGE)
        return -1;
    if (lr == PIN_FPKT_LINT_OK) {
        if (lt.has_lists) {
            fprintf(stderr, "Pads the image may drive (from the .lint):\n");
            print_pads("allow", lt.allow, lt.nallow);
            print_pads("od", lt.od, lt.nod);
            print_pads("pullup", lt.pullup, lt.npullup);
        } else {
            fprintf(stderr, "The .lint has no pad lists (old format)\n");
        }
    } else if (!o->force) {
        fprintf(stderr, "error: not loaded. Run scripts/re/lint_rbf.py on it first (or --force)\n");
        return -1;
    }
    if (pinmon && lr == PIN_FPKT_LINT_OK && (lt.has_lists || !o->force)) {
        char why[200];
        if (!pin_fpkt_lint_pinmon_ok(&lt, why, sizeof(why))) {
            fprintf(stderr, "error: not loaded as the pin monitor: %s\n", why);
            return -1;
        }
        fprintf(stderr, "Pad lists are within the pin monitor's own\n");
    }
    return 0;
}

static int cmd_load(devctx_t *d, const opts_t *o)
{
    int lint = 0, why = 0;
    unsigned design = o->design;   /* main() made it d for a pinmon*.rbf and ran lint_report() */
    unsigned flags = (o->force ? PINNACLE_FPKT_FORCE : 0u) | (o->dev_image ? PINNACLE_FPKT_DEV_IMAGE : 0u);
    pinnacle_status_t st = pinnacle_fpkt_open(&d->f, &d->dev, o->image, design, flags, &lint, &why);
    if (st != PINNACLE_OK) {
        fprintf(stderr, "error: %s\n",
                why == PINNACLE_FPKT_OPEN_IMAGE ? "not a bitstream this build of MarvinCapture ships"
                : why == PINNACLE_FPKT_OPEN_LINT ? pin_fpkt_lint_text(lint)
                : why == PINNACLE_FPKT_OPEN_ALLOW ? "the .lint allows more pads than the pin monitor's"
                : why == PINNACLE_FPKT_OPEN_NOT_OWN ? "the image is loaded but is not one of ours (register 00)"
                : why == PINNACLE_FPKT_OPEN_DESIGN ? "the image is loaded but has another design id"
                : pinnacle_strerror(st));
        return EXIT_DEVICE;
    }
    fprintf(stderr, "Loaded: design %x, format %u, HDL revision %u (streams off)\n", d->f.design, d->f.version,
            d->f.revision);
    if (d->f.design == PIN_FPKT_DESIGN_TEST && design != PIN_FPKT_DESIGN_TEST && pciprobe_lint_ok(o->image) != 0) {
        fprintf(stderr, "error: a design e image is running whose .lint is not pciprobe's; its PCI layer is off "
                        "after loading. Load another image, and use --design e next time\n");
        return EXIT_CHECK;
    }
    if (d->f.design == PIN_FPKT_DESIGN_DV && design != PIN_FPKT_DESIGN_DV && dv_lint_ok(o->image) != 0) {
        fprintf(stderr, "error: a design 1 image is running whose .lint is not the dv image's; its PCI layer is "
                        "off after loading. Load another image, and use --design 1 next time\n");
        return EXIT_CHECK;
    }
    if (d->f.design == PIN_FPKT_DESIGN_PINMON && design != PIN_FPKT_DESIGN_PINMON) {
        /* not checked before the load (no --design d, another name): check now, streams are off */
        pin_fpkt_lint_t lt;
        char why2[200];
        if (pin_fpkt_lint_read(o->image, &lt) != PIN_FPKT_LINT_OK || !pin_fpkt_lint_pinmon_ok(&lt, why2, sizeof(why2))) {
            fprintf(stderr, "error: this is the pin monitor, but its .lint does not confirm its pads (%s). Its "
                    "streams are off; load another image, and use --design d next time\n",
                    lt.has_lists ? why2 : "no pad lists");
            return EXIT_CHECK;
        }
    }
    return EXIT_OK;
}

static int cmd_regs(devctx_t *d)
{
    uint8_t r[0x18];
    if (pinnacle_fpkt_read(&d->f, 0x00, r, sizeof(r)) != PINNACLE_OK) {
        fprintf(stderr, "error: register read failed\n");
        return EXIT_DEVICE;
    }
#define U32(o) ((uint32_t)r[o] | (uint32_t)r[(o) + 1] << 8 | (uint32_t)r[(o) + 2] << 16 | (uint32_t)r[(o) + 3] << 24)
    static const char *flagname[] = { "FLAGB", "FLAGA", "FLAGC", "?" };
    printf("00 magic      %02x%s\n", r[0], r[0] == PIN_FPKT_MAGIC ? " (own image)" : " (NOT an own image)");
    printf("01 design     %02x\n", r[1]);
    printf("02 version    %02x\n", r[2]);
    printf("03 revision   %02x\n", r[3]);
    printf("04 control    %02x: streams %s, test source %s, image bits %x\n", r[4], (r[4] & 1) ? "on" : "off",
           (r[4] & 2) ? "on" : "off", r[4] >> 4);
    printf("05 fx2        %02x: full = %s, flags active-%s, strobes active-%s, %s\n", r[5], flagname[r[5] & 3],
           (r[5] & 4) ? "low" : "high", (r[5] & 8) ? "low" : "high", (r[5] & 0x10) ? "EP2 only" : "EP2 + EP6");
    printf("06 flags      %02x: A%d B%d C%d D%d%s\n", r[6], r[6] & 1, (r[6] >> 1) & 1, (r[6] >> 2) & 1,
           (r[6] >> 3) & 1, (r[6] & 0x10) ? ", a stream OVERFLOWED" : "");
    printf("07 test len   %02x: %u bytes\n", r[7], r[7] ? r[7] * 4u : 4u);
    if (r[8])
        printf("08 test rate  %02x: one record every %u us\n", r[8], r[8]);
    else
        printf("08 test rate  00: flat out\n");
    printf("0c packets    %u\n", U32(0x0c));
    printf("10 dropped    %u\n", U32(0x10));
    printf("14 uptime     %u IFCLK cycles (%.3f s at 30 MHz)\n", U32(0x14), U32(0x14) / 30e6);
#undef U32
    return EXIT_OK;
}

static int cmd_rd(devctx_t *d, unsigned reg, unsigned n)
{
    uint8_t buf[256];
    for (unsigned done = 0; done < n;) {
        unsigned k = n - done > PINNACLE_FPKT_MAX_IO ? PINNACLE_FPKT_MAX_IO : n - done;
        if (pinnacle_fpkt_read(&d->f, (uint8_t)(reg + done), buf + done, k) != PINNACLE_OK) {
            fprintf(stderr, "error: register read failed\n");
            return EXIT_DEVICE;
        }
        done += k;
    }
    for (unsigned i = 0; i < n; i++)
        printf("%s%02x%s", i % 16 == 0 ? "" : " ", buf[i], i % 16 == 15 || i + 1 == n ? "\n" : "");
    return EXIT_OK;
}

/* ------------------------------------------------------------------ streaming */

typedef struct {
    pin_fpkt_t *p;
    pthread_mutex_t mu;
    FILE *out, *raw;
    unsigned dump;
    unsigned dumped[PIN_FPKT_STREAMS];
    int write_error;
    /* rate test */
    int rate_mode;
    unsigned want_len;
    int have_counter;
    uint32_t counter;
    uint64_t test_records, test_bad, test_missing, test_wrong_len, other_records;
    uint64_t payload_bytes;
    /* pin monitor */
    void (*on_record_extra)(void *ctx, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len);
    void *extra_ctx;
} sctx_t;

static void on_record(void *user, unsigned stream, unsigned rtype, const uint8_t *payload, unsigned len)
{
    sctx_t *c = user;
    c->payload_bytes += len;
    if (c->dump && c->dumped[stream] < c->dump) {
        c->dumped[stream]++;
        printf("stream %u record %u len %u:", stream, rtype, len);
        for (unsigned i = 0; i < len && i < 32; i++)
            printf(" %02x", payload[i]);
        printf("%s\n", len > 32 ? " .." : "");
    }
    if (c->out) {
        uint8_t h[4] = { (uint8_t)stream, (uint8_t)rtype, (uint8_t)len, (uint8_t)(len >> 8) };
        if (fwrite(h, 1, 4, c->out) != 4 || fwrite(payload, 1, len, c->out) != len)
            c->write_error = 1;
    }
    if (c->rate_mode) {
        if (stream != PIN_FPKT_ST_TEST || rtype != 1) {
            c->other_records++;
            return;
        }
        uint32_t cnt = 0;
        c->test_records++;
        if (len != c->want_len)
            c->test_wrong_len++;
        if (!pin_fpkt_test_record_ok(payload, len, &cnt)) {
            c->test_bad++;
            if (len < 4)
                return;
        }
        if (c->have_counter && cnt != c->counter + 1)
            c->test_missing += (uint32_t)(cnt - c->counter - 1);
        c->counter = cnt;
        c->have_counter = 1;
    }
    if (c->on_record_extra)
        c->on_record_extra(c->extra_ctx, stream, rtype, payload, len);
}

static int on_data(void *user, unsigned ep, const uint8_t *data, size_t len)
{
    sctx_t *c = user;
    pthread_mutex_lock(&c->mu);
    if (c->raw) {
        uint8_t h[8] = { ep ? 0x86 : 0x82, 0, 0, 0, (uint8_t)len, (uint8_t)(len >> 8), (uint8_t)(len >> 16),
                         (uint8_t)(len >> 24) };
        if (fwrite(h, 1, 8, c->raw) != 8 || fwrite(data, 1, len, c->raw) != len)
            c->write_error = 1;
    }
    pin_fpkt_feed(c->p, ep, data, len, mono_ms());
    pthread_mutex_unlock(&c->mu);
    return 0;
}

static void on_tick(void *user)
{
    sctx_t *c = user;
    pthread_mutex_lock(&c->mu);
    pin_fpkt_poll(c->p, mono_ms());
    pthread_mutex_unlock(&c->mu);
}

typedef struct {
    devctx_t *d;
    sctx_t *c;
    pinnacle_fpkt_loop_cfg_t cfg;
    pinnacle_fpkt_loop_stats_t stats;
    pinnacle_status_t st;
    volatile int done;          /* the read loop returned (the thread can be joined at once) */
} usb_arg_t;

static void *usb_main(void *arg)
{
    usb_arg_t *u = arg;
    u->st = pinnacle_fpkt_read_loop(&u->d->f, &u->cfg, on_data, u->c, &g_stop, &u->stats);
    if (u->stats.no_device)
        fprintf(stderr, "USB reader: the unit is gone (unplugged or powered off)\n");
    if (u->stats.stuck_transfers || u->stats.cancel_failed)
        fprintf(stderr, "USB reader: %u transfer(s) never completed after their cancellation, %u cancel error(s)\n",
                u->stats.stuck_transfers, u->stats.cancel_failed);
    u->done = 1;
    return NULL;
}

static const char *stream_name(unsigned s)
{
    static const char *n[] = { "status", "iso", "async", "video", "audio", "raw", "monitor", "test" };
    return s < 8 ? n[s] : "reserved";
}

/* Prints the counters; returns 1 if anything is wrong (CRC errors, loss, framing). */
static int print_stats(const pin_fpkt_stats_t *s, FILE *fp)
{
    int bad = 0;
    fprintf(fp, "packets: EP 0x82 %llu, EP 0x86 %llu; CRC errors %llu / %llu; bad headers %llu; short bytes %llu\n",
            (unsigned long long)s->packets[0], (unsigned long long)s->packets[1],
            (unsigned long long)s->crc_errors[0], (unsigned long long)s->crc_errors[1],
            (unsigned long long)s->bad_headers, (unsigned long long)s->short_bytes);
    if (s->crc_errors[0] || s->crc_errors[1] || s->bad_headers || s->short_bytes)
        bad = 1;
    for (unsigned i = 0; i < PIN_FPKT_STREAMS; i++) {
        const pin_fpkt_stream_stats_t *t = &s->stream[i];
        if (!t->packets && !t->lost && !t->duplicates)
            continue;
        fprintf(fp, "stream %u (%s): %llu packets, %llu lost in %llu runs (%llu given up by time/window; "
                "%llu more cut at the stop: missing behind the last reads, not a USB loss), "
                "%llu duplicate, %llu restarts; %llu records (%llu bytes), %llu pad bytes; dropped by the FPGA "
                "%llu%s; framing errors %llu, broken records %llu, skipped %llu bytes; held max %u\n",
                i, stream_name(i), (unsigned long long)t->packets, (unsigned long long)(t->lost - t->cut_at_stop),
                (unsigned long long)t->loss_events, (unsigned long long)t->lost_by_timeout,
                (unsigned long long)t->cut_at_stop,
                (unsigned long long)t->duplicates, (unsigned long long)t->restarts, (unsigned long long)t->records,
                (unsigned long long)t->record_bytes, (unsigned long long)t->pad_bytes,
                (unsigned long long)t->dropped, t->drop_saturated ? " (or more: saturated counts)" : "",
                (unsigned long long)t->framing_errors, (unsigned long long)t->broken_records,
                (unsigned long long)t->skipped_bytes, t->held_max);
        if (t->lost - t->cut_at_stop || t->framing_errors)
            bad = 1;
    }
    return bad;
}

/* Runs a streaming session: reads queued, then register 04 = ctrl, until secs or Ctrl-C. */
static int run_stream(devctx_t *d, const opts_t *o, sctx_t *c, uint8_t ctrl, int *bad_out,
                      int (*poll)(devctx_t *d, sctx_t *c, double t, int second))
{
    pinnacle_status_t st;
    /* register 05 written whole every time (never a stale value): flag select 0 = FLAGB, both
     * endpoints or EP2 only */
    uint8_t fx2 = (uint8_t)(o->ep2_only ? PIN_FPKT_FX2_EP2_ONLY : 0);
    if (rs_wr(d, PIN_FPKT_REG_FX2, fx2) != 0)
        return EXIT_DEVICE;

    pin_fpkt_config_t pc;
    memset(&pc, 0, sizeof(pc));
    pc.expect_design = d->f.design;
    pc.endpoints = o->ep2_only ? 1 : 2;
    pc.timeout_ms = o->timeout_ms;
    pc.on_record = on_record;
    pc.user = c;
    c->p = pin_fpkt_new(&pc);
    if (!c->p) {
        fprintf(stderr, "error: out of memory\n");
        return EXIT_DEVICE;
    }
    pthread_mutex_init(&c->mu, NULL);

    usb_arg_t u;
    memset(&u, 0, sizeof(u));
    u.d = d;
    u.c = c;
    u.cfg.transfers = o->transfers;
    u.cfg.transfer_bytes = o->transfer_bytes ? o->transfer_bytes : o->transfer_kb ? o->transfer_kb * 1024 : 512;
    if (d->f.design == PIN_FPKT_DESIGN_DV &&
        pinnacle_mode_usbq_fw(PINNACLE_MODE_DV, d->fw && pinnacle_fx2fw_has_zerolenin(d->fw), &u.cfg.transfer_bytes, NULL))
        fprintf(stderr, "warning: dv stream: reads of 512 B, not %u (the FX2 firmware does not advertise ZEROLENIN: "
                "larger reads lose data at idle)\n", o->transfer_bytes ? o->transfer_bytes : o->transfer_kb * 1024);
    u.cfg.ep2_only = o->ep2_only;
    u.cfg.stall_ms = o->stall_ms;
    u.cfg.stall_every_ms = o->stall_every;
    u.cfg.tick = on_tick;
    /* parsing, files and logging off the USB thread (owner 2026-12-19); --ring-mb 0 = the old way */
    u.cfg.ring_bytes = (size_t)o->ring_mb << 20;
    fprintf(stderr, "USB: %u x %u B reads per endpoint (~%.0f ms at 21.6 MB/s over both); %s\n", u.cfg.transfers,
            u.cfg.transfer_bytes, u.cfg.transfers * (double)u.cfg.transfer_bytes * (o->ep2_only ? 1 : 2) / 21600.0,
            o->ring_mb ? "parsing and writing on a worker thread" : "parsing and writing ON THE USB THREAD (--ring-mb 0)");
    g_stop = 0;
    pthread_t ut;
    pthread_create(&ut, NULL, usb_main, &u);
    sleep_ms(100);   /* the reads are queued before the image starts sending */
    int code = EXIT_OK;
    if (d->fw) {
        st = rs_wr(d, PIN_FPKT_REG_CTRL, 0) || pinnacle_fx2fw_fifo_reset(d->fw) != PINNACLE_FX2FW_OK ||
             rs_wr(d, PIN_FPKT_REG_CTRL, ctrl) ? PINNACLE_ERR_USB_TRANSFER : PINNACLE_OK;
    } else {
        st = pinnacle_fpkt_start(&d->f, ctrl);
    }
    if (st != PINNACLE_OK) {
        fprintf(stderr, "error: cannot start the streams: %s\n", pinnacle_strerror(st));
        g_stop = 1;
        code = EXIT_DEVICE;
    }
    uint64_t t0 = mono_ms(), tl = t0, bytes_l = 0;
    while (!g_stop) {
        sleep_ms(100);
        uint64_t now = mono_ms();
        if (o->secs > 0 && now - t0 >= (uint64_t)(o->secs * 1000))
            break;
        int second = now - tl >= 1000;
        if (poll && poll(d, c, (now - t0) / 1000.0, second))
            break;
        if (second) {
            pthread_mutex_lock(&c->mu);
            pin_fpkt_stats_t s = *pin_fpkt_stats(c->p);
            pthread_mutex_unlock(&c->mu);
            uint64_t b = s.bytes[0] + s.bytes[1];
            uint64_t lost = 0, pk = 0;
            for (int i = 0; i < PIN_FPKT_STREAMS; i++) {
                lost += s.stream[i].lost;
                pk += s.stream[i].packets;
            }
            /* a held USB thread: the longest interval between full completions (per endpoint) and in a
             * completion this second, the wall clock to match against other logs */
            unsigned wg[2], wc[2], we;
            pinnacle_fpkt_loop_window(&u.stats, wg, wc, &we);
            char wall[16];
            fprintf(stderr, "%6.1f s  %6.2f MB/s  packets %llu (82: %llu, 86: %llu)  CRC err %llu  lost %llu  "
                    "usb gap %u/%u ms cb %u/%u us ev %u ms  ring drop %llu  [%s]\n",
                    (now - t0) / 1000.0, (b - bytes_l) / ((now - tl) / 1000.0) / 1e6, (unsigned long long)pk,
                    (unsigned long long)s.packets[0], (unsigned long long)s.packets[1],
                    (unsigned long long)(s.crc_errors[0] + s.crc_errors[1]), (unsigned long long)lost, wg[0], wg[1],
                    wc[0], wc[1], we, (unsigned long long)u.stats.ring_dropped_transfers,
                    pinnacle_fpkt_wallclock(wall_ms_(), wall, sizeof(wall)));
            bytes_l = b;
            tl = now;
        }
    }
    double elapsed = (mono_ms() - t0) / 1000.0;
    /* the test source off first (the image flushes what it holds within 1 ms), then the streams
     * off, then give the last packets a moment to arrive */
    if (ctrl & PIN_FPKT_CTRL_TEST) {
        rs_wr(d, PIN_FPKT_REG_CTRL, (uint8_t)(ctrl & ~PIN_FPKT_CTRL_TEST));
        sleep_ms(50);
    }
    rs_wr(d, PIN_FPKT_REG_CTRL, 0);
    sleep_ms(50);
    g_stop = 1;
    pthread_join(ut, NULL);
    if (u.st != PINNACLE_OK) {
        fprintf(stderr, "error: USB read: %s\n", pinnacle_strerror(u.st));
        code = EXIT_DEVICE;
    }
    pin_fpkt_flush(c->p);
    const pin_fpkt_stats_t *s = pin_fpkt_stats(c->p);
    uint64_t total = s->bytes[0] + s->bytes[1];
    fprintf(stderr, "\n%.1f s, %.2f MB on the USB (%.2f MB/s), %.2f MB of record payload (%.2f MB/s)\n", elapsed,
            total / 1e6, elapsed > 0 ? total / elapsed / 1e6 : 0, c->payload_bytes / 1e6,
            elapsed > 0 ? c->payload_bytes / elapsed / 1e6 : 0);
    fprintf(stderr, "transfers: EP 0x82 %llu, EP 0x86 %llu; forced stalls %llu; longest time with no read queued: "
            "%u / %u ms\n", (unsigned long long)u.stats.transfers[0], (unsigned long long)u.stats.transfers[1],
            (unsigned long long)u.stats.stalls, u.stats.max_queue_empty_ms[0], u.stats.max_queue_empty_ms[1]);
    char th[512];
    fprintf(stderr, "%s\n", pinnacle_fpkt_loop_summary(&u.stats, th, sizeof(th)));
    if (u.stats.queued_at_start[0] + u.stats.queued_at_start[1] < u.cfg.transfers * (o->ep2_only ? 1u : 2u))
        fprintf(stderr, "warning: only %u + %u reads could be queued\n", u.stats.queued_at_start[0],
                u.stats.queued_at_start[1]);
    int bad = print_stats(s, stderr);
    if (u.stats.ring_dropped_transfers) {
        fprintf(stderr, "error: the worker fell behind: %llu transfer(s) thrown away on the host (ring full)\n",
                (unsigned long long)u.stats.ring_dropped_transfers);
        bad = 1;
    }
    uint32_t pk = 0, dr = 0;
    uint8_t fl = 0;
    uint8_t b4[4];
    if (rs_rd(d, PIN_FPKT_REG_PACKETS, b4, 4) == 0 && ((pk = b4[0] | b4[1] << 8 | (uint32_t)b4[2] << 16 | (uint32_t)b4[3] << 24), 1) &&
        rs_rd(d, PIN_FPKT_REG_DROPPED, b4, 4) == 0 && ((dr = b4[0] | b4[1] << 8 | (uint32_t)b4[2] << 16 | (uint32_t)b4[3] << 24), 1) &&
        rs_rd(d, PIN_FPKT_REG_FLAGS, &fl, 1) == 0)
        fprintf(stderr, "image: %u packets sent, %u records dropped (since configuration)%s\n", pk, dr,
                (fl & 0x10) ? ", a stream overflowed" : "");
    if (c->write_error) {
        fprintf(stderr, "error: writing the output failed\n");
        bad = 1;
    }
    if (bad_out)
        *bad_out = bad;
    return code;
}

/* ------------------------------------------------------------------ fw-stream --script (dv tunnel) */

/* A script run while the streams are on (fw-stream --script FILE), one command per line ('#' comments):
 *   w REG B..            I2C write to 0xf0 from REG
 *   r REG N              I2C read, printed
 *   s MS                 sleep
 *   e OP B1 FL ADDR DATA one tunnel entry through the entry port 24 (tag automatic); waits for the
 *                        reply (31 = entries handed over), prints 33-3a; stops the script on a status != 0
 *                        unless the line ends with '!'
 *   q OP B1 FL ADDR DATA [; OP ...]  up to 8 entries in one write to the queue port a0; waits until 31 = 30
 *   poll ADDR MASK VAL MS   memory read (op 1, BE f, cmd 6) of ADDR until (data & MASK) == VAL or MS passed
 * Hex everywhere. */
static int g_script_done;
static uint8_t g_tag;

static int sc_entry_wait(devctx_t *d, uint8_t want31, uint8_t *rep)
{
    for (int k = 0; k < 400; k++) {
        uint8_t v[11];
        if (rs_rd(d, 0x30, v, 11) != 0)
            return -1;
        if (v[1] == want31) {
            memcpy(rep, v + 3, 8);
            return 0;
        }
        sleep_ms(2);
    }
    return -2;
}

static int sc_entry(devctx_t *d, uint8_t op, uint8_t b1, uint8_t fl, uint32_t addr, uint32_t data, uint8_t *rep, int quiet)
{
    uint8_t c31;
    if (rs_rd(d, 0x31, &c31, 1) != 0)
        return -1;
    uint8_t e[13] = { 0x24, op, b1, ++g_tag, fl, (uint8_t)addr, (uint8_t)(addr >> 8), (uint8_t)(addr >> 16),
                      (uint8_t)(addr >> 24), (uint8_t)data, (uint8_t)(data >> 8), (uint8_t)(data >> 16), (uint8_t)(data >> 24) };
    int acked = 0;
    if (pinnacle_fx2fw_i2c_write(d->fw, PINNACLE_FPKT_I2C, e, 13, &acked) != PINNACLE_FX2FW_OK || acked != 13)
        return -1;
    int r = sc_entry_wait(d, (uint8_t)(c31 + 1), rep);
    if (!quiet)
        printf("  entry op %x %02x fl %02x addr %08x data %08x -> %s tag %02x status %u retries %u lat %02x data %08x\n",
               op, b1, fl, addr, data, r ? "NO REPLY" : "", rep[0], rep[1], rep[2], rep[3],
               rep[4] | rep[5] << 8 | (uint32_t)rep[6] << 16 | (uint32_t)rep[7] << 24);
    return r;
}

static int sc_run(devctx_t *d)
{
    FILE *fp = fopen(g_script, "r");
    if (!fp) { perror(g_script); return -1; }
    char line[512];
    int rc = 0;
    while (!rc && !g_stop && fgets(line, sizeof(line), fp)) {
        char *h = strchr(line, '#');
        if (h) *h = 0;
        char *tok[80];
        int n = 0;
        for (char *t = strtok(line, " \t\r\n"); t && n < 80; t = strtok(NULL, " \t\r\n"))
            tok[n++] = t;
        if (!n) continue;
        unsigned long v[80];
        int force = 0;
        for (int i = 1; i < n; i++) {
            if (!strcmp(tok[i], "!")) { force = 1; v[i] = 0; continue; }
            v[i] = strtoul(tok[i], NULL, 16);
        }
        if (!strcmp(tok[0], "w") && n >= 3) {
            uint8_t b[64];
            for (int i = 1; i < n && i < 64; i++) b[i - 1] = (uint8_t)v[i];
            int acked = 0;
            pinnacle_fx2fw_i2c_write(d->fw, PINNACLE_FPKT_I2C, b, n - 1, &acked);
            printf("w %02lx: %d of %d acked\n", v[1], acked, n - 1);
            if (acked != n - 1) rc = -1;
        } else if (!strcmp(tok[0], "r") && n == 3) {
            uint8_t b[64];
            if (rs_rd(d, (uint8_t)v[1], b, (unsigned)v[2]) != 0) { rc = -1; break; }
            printf("r %02lx:", v[1]);
            for (unsigned long i = 0; i < v[2]; i++) printf(" %02x", b[i]);
            printf("\n");
        } else if (!strcmp(tok[0], "s") && n == 2) {
            sleep_ms((unsigned)v[1]);
        } else if (!strcmp(tok[0], "e") && n >= 6) {
            uint8_t rep[8];
            int r = sc_entry(d, (uint8_t)v[1], (uint8_t)v[2], (uint8_t)v[3], (uint32_t)v[4], (uint32_t)v[5], rep, 0);
            if (r || (rep[1] && !force)) rc = -1;
        } else if (!strcmp(tok[0], "q")) {
            uint8_t b[1 + 96];
            int ne = 0, i = 1;
            b[0] = 0xa0;
            while (i + 4 < n && ne < 5) {
                uint8_t *e = b + 1 + 12 * ne;
                uint32_t a = (uint32_t)v[i + 3], dd = (uint32_t)v[i + 4];
                e[0] = (uint8_t)v[i]; e[1] = (uint8_t)v[i + 1]; e[2] = ++g_tag; e[3] = (uint8_t)v[i + 2];
                for (int k = 0; k < 4; k++) { e[4 + k] = (uint8_t)(a >> (8 * k)); e[8 + k] = (uint8_t)(dd >> (8 * k)); }
                ne++;
                i += 5;
                if (i < n && !strcmp(tok[i], ";")) i++;
            }
            uint8_t c30;
            rs_rd(d, 0x30, &c30, 1);
            int acked = 0;
            pinnacle_fx2fw_i2c_write(d->fw, PINNACLE_FPKT_I2C, b, 1 + 12 * ne, &acked);
            uint8_t rep[8];
            int r = sc_entry_wait(d, (uint8_t)(c30 + ne), rep);
            uint8_t st[3];
            rs_rd(d, 0x30, st, 3);
            printf("q: %d entries in one write (%d of %d bytes acked): %s, 30 = %02x 31 = %02x 32 = %02x, last reply tag %02x status %u data %08x\n",
                   ne, acked, 1 + 12 * ne, r ? "NOT all replied" : "all replied", st[0], st[1], st[2], rep[0], rep[1],
                   rep[4] | rep[5] << 8 | (uint32_t)rep[6] << 16 | (uint32_t)rep[7] << 24);
            if (r) rc = -1;
        } else if (!strcmp(tok[0], "poll") && n >= 5) {
            uint64_t t0 = mono_ms();
            uint8_t rep[8];
            uint32_t dv = 0;
            int ok = 0, tries = 0;
            while (mono_ms() - t0 < v[4]) {
                tries++;
                if (sc_entry(d, 1, 0xf6, 0, (uint32_t)v[1], 0, rep, 1) || rep[1]) break;
                dv = rep[4] | rep[5] << 8 | (uint32_t)rep[6] << 16 | (uint32_t)rep[7] << 24;
                if ((dv & v[2]) == v[3]) { ok = 1; break; }
                sleep_ms(5);
            }
            printf("poll %08lx & %08lx == %08lx: %s after %d reads (%llu ms), last %08x\n", v[1], v[2], v[3],
                   ok ? "yes" : "NO", tries, (unsigned long long)(mono_ms() - t0), dv);
            if (!ok && !force) rc = -1;
        } else {
            printf("script: bad line '%s'\n", tok[0]);
            rc = -1;
        }
        fflush(stdout);
    }
    fclose(fp);
    if (rc) printf("script stopped (rc %d)\n", rc);
    return rc;
}

static int sc_poll(devctx_t *d, sctx_t *c, double t, int second)
{
    (void)c; (void)second;
    if (g_script_done)
        return t > g_script_done + 1.0;
    if (t < 0.3)
        return 0;
    int rc = sc_run(d);
    /* switch the layer off whatever happened (control 0 through the tunnel, then 3b) */
    uint8_t rep[8];
    sc_entry(d, 3, 0, 0, 0, 0, rep, 1);
    rs_wr(d, 0x3b, 0);
    printf("script end: layer off%s\n", rc ? " (after an error)" : "");
    g_script_done = (int)t + 1;
    return 0;
}

static int cmd_stream(devctx_t *d, const opts_t *o)
{
    sctx_t c;
    memset(&c, 0, sizeof(c));
    c.dump = o->dump;
    if (o->out && !(c.out = fopen(o->out, "wb"))) { perror(o->out); return EXIT_USAGE; }
    if (o->raw && !(c.raw = fopen(o->raw, "wb"))) { perror(o->raw); return EXIT_USAGE; }
    int bad = 0;
    int code = run_stream(d, o, &c, (uint8_t)(o->ctrl ? o->ctrl : PIN_FPKT_CTRL_STREAMS), &bad, g_script ? sc_poll : NULL);
    if (c.out)
        fclose(c.out);
    if (c.raw)
        fclose(c.raw);
    pin_fpkt_free(c.p);
    return code != EXIT_OK ? code : bad ? EXIT_CHECK : EXIT_OK;
}

static int cmd_rate(devctx_t *d, const opts_t *o)
{
    if (!o->have_len || o->len < 4 || o->len > 1020 || o->len % 4) {
        fprintf(stderr, "error: rate needs --len L (4..1020, a multiple of 4)\n");
        return EXIT_USAGE;
    }
    if (o->rate_us > 255) {
        fprintf(stderr, "error: --rate 0..255 (us)\n");
        return EXIT_USAGE;
    }
    if (pinnacle_fpkt_write_reg(&d->f, PIN_FPKT_REG_TEST_LEN, (uint8_t)(o->len / 4)) != PINNACLE_OK ||
        pinnacle_fpkt_write_reg(&d->f, PIN_FPKT_REG_TEST_RATE, (uint8_t)o->rate_us) != PINNACLE_OK)
        return EXIT_DEVICE;
    sctx_t c;
    memset(&c, 0, sizeof(c));
    c.rate_mode = 1;
    c.want_len = o->len;
    c.dump = o->dump;
    if (o->raw && !(c.raw = fopen(o->raw, "wb"))) { perror(o->raw); return EXIT_USAGE; }
    fprintf(stderr, "Rate test: %u-byte test records, %s%s\n", o->len, o->rate_us ? "paced" : "flat out",
            o->stall_ms ? ", forced host stalls" : "");
    if (o->stall_ms)
        fprintf(stderr, "  stall %u ms every %u ms with %u x %u KB queued per endpoint\n", o->stall_ms,
                o->stall_every, o->transfers, o->transfer_kb);
    int bad = 0;
    int code = run_stream(d, o, &c, PIN_FPKT_CTRL_STREAMS | PIN_FPKT_CTRL_TEST, &bad, NULL);
    if (c.raw)
        fclose(c.raw);
    const pin_fpkt_stream_stats_t *t = &pin_fpkt_stats(c.p)->stream[PIN_FPKT_ST_TEST];
    fprintf(stderr, "test records: %llu received, %llu with bad contents, %llu of the wrong length, %llu missing "
            "by the counter (the FPGA reports %llu dropped%s; %llu packets lost, %llu records broken by it), "
            "%llu records of other streams\n",
            (unsigned long long)c.test_records, (unsigned long long)c.test_bad,
            (unsigned long long)c.test_wrong_len, (unsigned long long)c.test_missing,
            (unsigned long long)t->dropped, t->drop_saturated ? "+" : "", (unsigned long long)t->lost,
            (unsigned long long)t->broken_records, (unsigned long long)c.other_records);
    if (c.test_bad || c.test_wrong_len || !c.test_records)
        bad = 1;
    /* missing records must be explained: dropped in the FPGA (whole records, counted in the packet
     * headers), or in lost packets. More reported than missing can be drops after the last record
     * received. */
    if (!t->lost && !t->drop_saturated && c.test_missing > t->dropped) {
        fprintf(stderr, "MISMATCH: %llu records missing by the counter, only %llu reported dropped\n",
                (unsigned long long)c.test_missing, (unsigned long long)t->dropped);
        bad = 1;
    } else if (!t->lost && c.test_missing < t->dropped) {
        fprintf(stderr, "note: %llu more records reported dropped than missing (dropped after the last one "
                "received?)\n", (unsigned long long)(t->dropped - c.test_missing));
    }
    pin_fpkt_free(c.p);
    return code != EXIT_OK ? code : bad ? EXIT_CHECK : EXIT_OK;
}

/* ------------------------------------------------------------------ parse (offline) */

typedef struct pm pm_t;
static pm_t *pm_new(void);
static void pm_record(void *ctx, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len);
static void pm_report_offline(pm_t *m, const char *vcd);

static int cmd_parse(const char *path, const opts_t *o)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        perror(path);
        return EXIT_USAGE;
    }
    sctx_t c;
    memset(&c, 0, sizeof(c));
    c.dump = o->dump;
    if (o->out && !(c.out = fopen(o->out, "wb"))) { perror(o->out); fclose(fp); return EXIT_USAGE; }
    pin_fpkt_config_t pc;
    memset(&pc, 0, sizeof(pc));
    pc.endpoints = o->ep2_only ? 1 : 2;
    pc.timeout_ms = 0xffffffffu;   /* no clock offline: the two-endpoint rule and the flush only */
    pc.on_record = on_record;
    pc.user = &c;
    c.p = pin_fpkt_new(&pc);
    pm_t *m = pm_new();
    c.on_record_extra = pm_record;
    c.extra_ctx = m;
    uint8_t h[8], *buf = NULL;
    size_t cap = 0;
    int code = EXIT_OK;
    while (fread(h, 1, 8, fp) == 8) {
        size_t len = (size_t)h[4] | (size_t)h[5] << 8 | (size_t)h[6] << 16 | (size_t)h[7] << 24;
        if ((h[0] != 0x82 && h[0] != 0x86) || len > (64u << 20)) {
            fprintf(stderr, "error: %s is not a --raw file\n", path);
            code = EXIT_USAGE;
            break;
        }
        if (len > cap) {
            cap = len;
            buf = realloc(buf, cap);
        }
        if (fread(buf, 1, len, fp) != len) {
            fprintf(stderr, "warning: %s ends in the middle of a transfer\n", path);
            break;
        }
        pin_fpkt_feed(c.p, h[0] == 0x86, buf, len, 0);
    }
    fclose(fp);
    free(buf);
    pin_fpkt_flush(c.p);
    int bad = print_stats(pin_fpkt_stats(c.p), stdout);
    pm_report_offline(m, o->vcd);
    free(m);
    if (c.out)
        fclose(c.out);
    pin_fpkt_free(c.p);
    return code != EXIT_OK ? code : bad ? EXIT_CHECK : EXIT_OK;
}

/* ------------------------------------------------------------------ pin monitor */

/* Pin monitor image (design d, fpga/pinmon/README.md). Monitor stream (type 6) records:
 *   type 1, snapshot, 113 bytes, every 1 ms: u32 uptime (IFCLK), u16 snapshot number, u8 trace
 *     state (b0 armed, b1 after trigger, b2 done, b3 sending), u8 frequency pad index, 11 bytes of
 *     levels (bit i = pad i), 4 x u16 frequency counts of the last 10 ms gate, saturating (LLC / 8,
 *     BIT_CLK / 8, PCI clock / 8, the selected pad), 87 edge counters (u8, wrapping)
 *   type 2, trace chunk, 328 bytes: u16 first sample, u16 pre-trigger samples, u8 group, u8 capture
 *     number, u8 divider, u8 forced, then 64 samples x 5 bytes (36 bits LE)
 * Registers: 20 snapshots on, 21 frequency pad, 22 trace group, 23 divider (sample every n + 1
 * IFCLK), 24 trigger channel, 25 trigger mode, 26-27 pre-trigger samples, 28 command (b0 arm, b1
 * force, b2 resend, b3 stop) / state, 29 capture number, 2a-2b trigger address, 30 pad count, 31
 * snapshot length, 40.. the newest snapshot (a pointer write of 40 latches it). */

#define PM_SNAP_LEN 113
#define PM_NPADS 86
#define PM_R_SNAP_ON 0x20
#define PM_R_FSEL 0x21
#define PM_R_TGROUP 0x22
#define PM_R_TDIV 0x23
#define PM_R_TCHAN 0x24
#define PM_R_TMODE 0x25
#define PM_R_TPRE 0x26
#define PM_R_TCMD 0x28
#define PM_R_NPADS 0x30
#define PM_R_SNAPLEN 0x31
#define PM_R_SNAP 0x40

/* The pin monitor's pads by index, and its four trace groups (channel -> pin): fpga/pinmon/pads.md,
 * made by fpga/pinmon/gen_pads.py. Keep in step with it. */
static const struct { uint8_t pin; const char *net; } pm_pads[86] = {
    { 10, "" }, { 11, "" }, { 12, "" }, { 25, "" }, { 26, "" }, { 27, "" }, { 28, "" }, { 31, "" },
    { 32, "" }, { 33, "" }, { 34, "" }, { 35, "" }, { 36, "" }, { 37, "" }, { 38, "" }, { 39, "" },
    { 40, "" }, { 41, "" }, { 42, "" }, { 47, "VPO3" }, { 48, "VPO2" }, { 49, "VPO4" }, { 50, "VPO1" },
    { 51, "VPO5" }, { 52, "VPO0" }, { 53, "VPO6" }, { 54, "enc?" }, { 55, "VPO7" }, { 56, "enc?" },
    { 57, "AC SDATA_OUT" }, { 58, "?" }, { 59, "AC SDATA_IN" }, { 60, "?" }, { 61, "AC SYNC" },
    { 62, "?" }, { 67, "AD0" }, { 68, "AD1" }, { 69, "AD?" }, { 70, "AD?" }, { 71, "AD?" },
    { 72, "AD?" }, { 73, "AD?" }, { 74, "AD?" }, { 75, "C/BE3#" }, { 76, "AD?" }, { 77, "AD?" },
    { 78, "AD?" }, { 79, "AD?" }, { 82, "AD?" }, { 83, "AD?" }, { 84, "AD?" }, { 85, "AD15" },
    { 91, "C/BE2#" }, { 94, "C/BE1#" }, { 96, "STOP#" }, { 97, "DEVSEL#" }, { 98, "TRDY#" },
    { 99, "IRDY#" }, { 100, "FRAME#" }, { 103, "AD?" }, { 104, "AD?" }, { 105, "AD?" }, { 106, "AD?" },
    { 107, "AD?" }, { 108, "AD?" }, { 109, "AD22" }, { 110, "AD23" }, { 111, "C/BE0#" },
    { 112, "AD24" }, { 113, "AD?" }, { 114, "AD?" }, { 119, "AD?" }, { 120, "AD?" }, { 121, "AD?" },
    { 122, "AD?" }, { 123, "AD?" }, { 124, "FLAGD/INTA#" }, { 125, "GNT#" }, { 126, "PAR?" },
    { 129, "PAR" }, { 134, "FX2 PA3" }, { 139, "FLAGC" }, { 140, "FLAGB" },
    { 141, "FLAGA" }, { 142, "SCL" }, { 143, "SDA" },
};

static const uint8_t pm_groups[4][36] = {
    { 142, 143, 35, 134, 124, 129, 141, 140, 139, 52, 50, 48, 47, 49, 51, 53, 55, 54,
      56, 58, 60, 62, 57, 59, 61, 10, 11, 12, 25, 26, 27, 28, 31, 32, 33, 34 },
    { 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 82, 83, 84, 85, 91,
      94, 96, 97, 98, 99, 100, 103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114 },
    { 119, 120, 121, 122, 123, 125, 126, 100, 99, 98, 97, 96, 111, 94, 91, 75, 124, 35,
      36, 37, 38, 39, 40, 41, 42, 142, 143, 60, 134, 129, 141, 140, 139, 54, 56, 58 },
    { 67, 68, 69, 70, 71, 72, 73, 74, 76, 77, 78, 79, 82, 83, 84, 85, 103, 104,
      105, 106, 107, 108, 109, 110, 112, 113, 114, 119, 120, 121, 122, 123, 100, 99, 98, 97 },
};


static int pm_index_of_pin(int pin)
{
    for (int i = 0; i < PM_NPADS; i++)
        if (pm_pads[i].pin == pin)
            return i;
    return -1;
}

typedef struct {
    uint32_t uptime;
    uint16_t no;
    uint8_t tstate, fsel;
    uint8_t lvl[11];
    uint32_t freq[4];
    uint8_t edges[PM_NPADS];
} pm_snap_t;

static void pm_parse_snap(const uint8_t *p, pm_snap_t *s)
{
    s->uptime = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
    s->no = (uint16_t)(p[4] | p[5] << 8);
    s->tstate = p[6];
    s->fsel = p[7];
    memcpy(s->lvl, p + 8, 11);
    for (int k = 0; k < 4; k++)
        s->freq[k] = (uint32_t)p[19 + 2 * k] | (uint32_t)p[20 + 2 * k] << 8;
    memcpy(s->edges, p + 27, PM_NPADS);
}

static int pm_level(const pm_snap_t *s, int i)
{
    return (s->lvl[i >> 3] >> (i & 7)) & 1;
}

struct pm {
    int have;
    pm_snap_t first, last;
    uint64_t snaps, snap_gaps;
    uint64_t edges[PM_NPADS];   /* summed deltas */
    unsigned max_delta[PM_NPADS];
    uint64_t high[PM_NPADS];    /* snapshots with the pad high */
    /* trace */
    uint8_t tbuf[1024][5];
    uint16_t tgot;              /* chunk bitmap */
    unsigned tpre, tgroup, tdiv, tforced, tcapno;
    int tcap_want;              /* capture number to collect (-1: any) */
    uint64_t other;
};

static pm_t *pm_new(void)
{
    pm_t *m = calloc(1, sizeof(*m));
    if (m)
        m->tcap_want = -1;
    return m;
}

static void pm_add_snap(pm_t *m, const pm_snap_t *s, int edges_valid)
{
    if (m->have) {
        if ((uint16_t)(s->no - m->last.no) != 1)
            m->snap_gaps++;
        for (int i = 0; i < PM_NPADS; i++) {
            unsigned d = (uint8_t)(s->edges[i] - m->last.edges[i]);
            if (edges_valid) {
                m->edges[i] += d;
                if (d > m->max_delta[i])
                    m->max_delta[i] = d;
            } else if (d && !m->max_delta[i]) {
                m->max_delta[i] = d;
            }
        }
    } else {
        m->first = *s;
    }
    for (int i = 0; i < PM_NPADS; i++)
        m->high[i] += pm_level(s, i);
    m->last = *s;
    m->have = 1;
    m->snaps++;
}

static void pm_record(void *ctx, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len)
{
    pm_t *m = ctx;
    if (stream != PIN_FPKT_ST_MONITOR) {
        m->other++;
        return;
    }
    if (rtype == 1 && len == PM_SNAP_LEN) {
        pm_snap_t s;
        pm_parse_snap(p, &s);
        pm_add_snap(m, &s, 1);
    } else if (rtype == 2 && len == 8 + 64 * 5) {
        unsigned first = (unsigned)(p[0] | p[1] << 8);
        if (first % 64 || first >= 1024)
            return;
        if (m->tcap_want >= 0 && p[5] != m->tcap_want)
            return;
        m->tpre = (unsigned)(p[2] | p[3] << 8);
        m->tgroup = p[4] & 3;
        m->tcapno = p[5];
        m->tdiv = p[6];
        m->tforced = p[7];
        memcpy(m->tbuf[first], p + 8, 64 * 5);
        m->tgot |= (uint16_t)(1u << (first / 64));
    } else {
        m->other++;
    }
}

static void pm_print_freqs(const pm_snap_t *s)
{
    /* LLC, BIT_CLK and the PCI clock are divided by 8 before counting; the pad counts its own rising
     * edges (as seen at 30 MHz); gate 10 ms */
    int fi = s->fsel < PM_NPADS ? s->fsel : 0;
    printf("LLC %.4f MHz  BIT_CLK %.4f MHz  PCI clock %.4f MHz  pin %u (%s): %.1f kHz%s\n",
           s->freq[0] * 800 / 1e6, s->freq[1] * 800 / 1e6, s->freq[2] * 800 / 1e6, pm_pads[fi].pin,
           pm_pads[fi].net, s->freq[3] * 100 / 1e3,
           (s->freq[0] == 0xffff || s->freq[1] == 0xffff || s->freq[2] == 0xffff || s->freq[3] == 0xffff)
               ? " (a counter saturated)" : "");
}

static void pm_print_table(const pm_t *m, int i2c_only)
{
    double secs = (uint32_t)(m->last.uptime - m->first.uptime) / 30e6;
    printf("%llu snapshots over %.3f s (%llu gaps)\n", (unsigned long long)m->snaps, secs,
           (unsigned long long)m->snap_gaps);
    pm_print_freqs(&m->last);
    printf("idx pin net           level high%%  %s\n", i2c_only ? "edges (lower bound, polled)" : "edges/s");
    for (int i = 0; i < PM_NPADS; i++) {
        printf("%3d %3u %-13s %d   %5.1f  ", i, pm_pads[i].pin, pm_pads[i].net, pm_level(&m->last, i),
               m->snaps ? 100.0 * m->high[i] / m->snaps : 0.0);
        if (i2c_only)
            printf("%s\n", m->max_delta[i] ? "toggling" : "-");
        else if (secs > 0)
            printf("%.0f%s\n", m->edges[i] / secs, m->max_delta[i] >= 200 ? " (fast: the 8-bit counters wrap past 255 edges per ms; use --fsel)" : "");
        else
            printf("-\n");
    }
}

static int pm_check(devctx_t *d)
{
    if (d->f.design != PIN_FPKT_DESIGN_PINMON) {
        fprintf(stderr, "error: the running image is design %x, not the pin monitor (d)\n", d->f.design);
        return -1;
    }
    uint8_t v[2];
    if (pinnacle_fpkt_read(&d->f, PM_R_NPADS, v, 2) != PINNACLE_OK)
        return -1;
    if (v[0] != PM_NPADS || v[1] != PM_SNAP_LEN) {
        fprintf(stderr, "error: the image has %u pads / %u-byte snapshots, this tool knows %u / %u\n", v[0], v[1],
                PM_NPADS, PM_SNAP_LEN);
        return -1;
    }
    return 0;
}

static int pm_set_fsel(devctx_t *d, int pin)
{
    if (pin < 0)
        return 0;
    int i = pm_index_of_pin(pin);
    if (i < 0) {
        fprintf(stderr, "error: pin %d is not monitored\n", pin);
        return -1;
    }
    return pinnacle_fpkt_write_reg(&d->f, PM_R_FSEL, (uint8_t)i) == PINNACLE_OK ? 0 : -1;
}

static pm_t *g_pm;

static int pm_poll(devctx_t *d, sctx_t *c, double t, int second)
{
    (void)d;
    (void)t;
    if (!second)
        return 0;
    pthread_mutex_lock(&c->mu);
    pm_snap_t s = g_pm->last;
    int have = g_pm->have;
    pthread_mutex_unlock(&c->mu);
    if (have)
        pm_print_freqs(&s);
    return 0;
}

static int cmd_pinmon(devctx_t *d, const opts_t *o)
{
    if (pm_check(d) || pm_set_fsel(d, o->fsel_pin))
        return EXIT_DEVICE;
    pm_t *m = pm_new();
    if (!m)
        return EXIT_DEVICE;
    int code = EXIT_OK;
    if (o->i2c_only) {
        /* streams off; the snapshots are read over I2C (works in any alt setting) */
        if (pinnacle_fpkt_stop(&d->f) != PINNACLE_OK) {
            free(m);
            return EXIT_DEVICE;
        }
        if (o->alt != 3) {
            /* register 04 b0 only in alt 3: check that the streams are off and register 05 b3 (strobe
             * polarity) is clear before leaving it */
            uint8_t r[2] = { 0xff, 0xff };
            if (pinnacle_fpkt_read(&d->f, PIN_FPKT_REG_CTRL, r, 2) != PINNACLE_OK || r[0] != 0 || (r[1] & 0x08)) {
                fprintf(stderr, "error: not switching to alt %d: register 04 = %02x, 05 = %02x (04 must be 00, "
                        "05 b3 clear)\n", o->alt, r[0], r[1]);
                free(m);
                return EXIT_DEVICE;
            }
            fprintf(stderr, "Selecting alt setting %d\n", o->alt);
            if (libusb_set_interface_alt_setting(d->dev.handle, PINNACLE_INTERFACE_NUM, o->alt) != 0) {
                fprintf(stderr, "error: cannot select alt setting %d\n", o->alt);
                code = EXIT_DEVICE;
                g_stop = 1;   /* skip the loop; alt 3 is selected again below */
            }
        }
        double secs = o->secs > 0 ? o->secs : 2;
        uint64_t t0 = mono_ms(), tl = t0;
        while (!g_stop && mono_ms() - t0 < (uint64_t)(secs * 1000)) {
            uint8_t b[PM_SNAP_LEN];
            if (pinnacle_fpkt_read(&d->f, PM_R_SNAP, b, 60) != PINNACLE_OK ||
                pinnacle_fpkt_read(&d->f, PM_R_SNAP + 60, b + 60, PM_SNAP_LEN - 60) != PINNACLE_OK) {
                code = EXIT_DEVICE;
                break;
            }
            pm_snap_t s;
            pm_parse_snap(b, &s);
            pm_add_snap(m, &s, 0);
            if (mono_ms() - tl >= 1000) {
                pm_print_freqs(&s);
                tl = mono_ms();
            }
            sleep_ms(20);
        }
        if (o->alt != 3) {
            if (libusb_set_interface_alt_setting(d->dev.handle, PINNACLE_INTERFACE_NUM, 3) != 0) {
                fprintf(stderr, "error: cannot select alt setting 3 again\n");
                code = EXIT_DEVICE;
            } else {
                fprintf(stderr, "Alt setting 3 again\n");
            }
        }
        if (m->have)
            pm_print_table(m, 1);
        free(m);
        return code;
    }
    if (pinnacle_fpkt_write_reg(&d->f, PM_R_SNAP_ON, 1) != PINNACLE_OK) {
        free(m);
        return EXIT_DEVICE;
    }
    sctx_t c;
    memset(&c, 0, sizeof(c));
    c.dump = o->dump;
    c.on_record_extra = pm_record;
    c.extra_ctx = m;
    m->tcap_want = -1;
    g_pm = m;
    if (o->raw && !(c.raw = fopen(o->raw, "wb"))) { perror(o->raw); free(m); return EXIT_USAGE; }
    opts_t oo = *o;
    if (oo.secs <= 0)
        oo.secs = 3;
    int bad = 0;
    code = run_stream(d, &oo, &c, PIN_FPKT_CTRL_STREAMS, &bad, pm_poll);
    if (c.raw)
        fclose(c.raw);
    if (m->have)
        pm_print_table(m, 0);
    else
        fprintf(stderr, "error: no snapshots received\n");
    if (code == EXIT_OK && (bad || !m->have))
        code = EXIT_CHECK;
    pin_fpkt_free(c.p);
    free(m);
    return code;
}

/* --- trace ---------------------------------------------------------------- */

static void vcd_id(char *out, int k)
{
    /* identifiers A..Z, a..z (37 used: no '$', which starts VCD keywords) */
    out[0] = (char)(k < 26 ? 'A' + k : 'a' + (k - 26));
    out[1] = 0;
}

static int pm_write_vcd(const pm_t *m, const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        perror(path);
        return -1;
    }
    double ns = (m->tdiv + 1) * (1000.0 / 30.0);
    fprintf(f, "$comment MarvinFpgaTool trace: pin monitor group %u, capture %u, one sample every %u IFCLK "
               "(%.1f ns), trigger at sample %u%s $end\n", m->tgroup, m->tcapno, m->tdiv + 1, ns, m->tpre,
            m->tforced ? " (forced)" : "");
    fprintf(f, "$timescale 1ns $end\n$scope module pinmon $end\n");
    char id[4];
    for (int ch = 0; ch < 36; ch++) {
        int pin = pm_groups[m->tgroup][ch], i = pm_index_of_pin(pin);
        char name[64];
        snprintf(name, sizeof(name), "p%03d_%s", pin, i >= 0 ? pm_pads[i].net : "");
        for (char *q = name; *q; q++)
            if (*q == ' ' || *q == '/' || *q == '#' || *q == '?' || *q == '(' || *q == ')')
                *q = *q == '#' ? 'n' : '_';
        size_t n = strlen(name);
        while (n && name[n - 1] == '_')
            name[--n] = 0;
        vcd_id(id, ch);
        fprintf(f, "$var wire 1 %s %s $end\n", id, name);
    }
    vcd_id(id, 36);
    fprintf(f, "$var wire 1 %s trigger $end\n", id);
    fprintf(f, "$upscope $end\n$enddefinitions $end\n");
    uint64_t prev = 0;
    for (unsigned k = 0; k < 1024; k++) {
        const uint8_t *b = m->tbuf[k];
        uint64_t v = (uint64_t)b[0] | (uint64_t)b[1] << 8 | (uint64_t)b[2] << 16 | (uint64_t)b[3] << 24 |
                     (uint64_t)(b[4] & 0xf) << 32;
        int trig = k == m->tpre;
        int trig_change = k == 0 || k == m->tpre || k == m->tpre + 1;
        if (k && v == prev && !trig_change)
            continue;
        fprintf(f, "#%llu\n", (unsigned long long)(k * ns + 0.5));
        for (int ch = 0; ch < 36; ch++)
            if (!k || ((v ^ prev) >> ch & 1)) {
                vcd_id(id, ch);
                fprintf(f, "%d%s\n", (int)(v >> ch & 1), id);
            }
        if (trig_change) {
            vcd_id(id, 36);
            fprintf(f, "%d%s\n", trig, id);
        }
        prev = v;
    }
    fprintf(f, "#%llu\n", (unsigned long long)(1024 * ns + 0.5));
    int err = ferror(f);
    if (fclose(f) != 0 || err) {
        fprintf(stderr, "error: writing %s failed\n", path);
        return -1;
    }
    return 0;
}

static void pm_report_offline(pm_t *m, const char *vcd)
{
    if (m->have)
        pm_print_table(m, 0);
    if (m->tgot)
        printf("trace: capture %u, chunks %04x%s\n", m->tcapno, m->tgot, m->tgot == 0xffff ? " (whole)" : "");
    if (vcd) {
        if (m->tgot == 0xffff && pm_write_vcd(m, vcd) == 0)
            printf("wrote %s\n", vcd);
        else if (m->tgot != 0xffff)
            fprintf(stderr, "error: no whole trace in the file, no VCD written\n");
    }
}

typedef struct {
    const opts_t *o;
    int armed, forced;
    double t_arm;
} trace_state_t;
static trace_state_t g_tr;

static int trace_poll(devctx_t *d, sctx_t *c, double t, int second)
{
    (void)second;
    if (!g_tr.armed) {
        /* arm once the stream runs (a new capture number is expected) */
        uint8_t capno = 0;
        if (pinnacle_fpkt_read(&d->f, PM_R_TCMD + 1, &capno, 1) != PINNACLE_OK)
            return 1;
        pthread_mutex_lock(&c->mu);
        g_pm->tcap_want = (uint8_t)(capno + 1);
        g_pm->tgot = 0;
        pthread_mutex_unlock(&c->mu);
        if (pinnacle_fpkt_write_reg(&d->f, PM_R_TCMD, 0x01) != PINNACLE_OK)
            return 1;
        g_tr.armed = 1;
        g_tr.t_arm = t;
        fprintf(stderr, "Armed (capture %u)\n", (uint8_t)(capno + 1));
        return 0;
    }
    pthread_mutex_lock(&c->mu);
    uint16_t got = g_pm->tgot;
    pthread_mutex_unlock(&c->mu);
    if (got == 0xffff)
        return 1;
    if (!g_tr.forced && t - g_tr.t_arm >= g_tr.o->wait_secs) {
        fprintf(stderr, "No trigger after %.1f s: forcing\n", g_tr.o->wait_secs);
        if (pinnacle_fpkt_write_reg(&d->f, PM_R_TCMD, 0x02) != PINNACLE_OK)
            return 1;
        g_tr.forced = 1;
    }
    return 0;
}

static int cmd_trace(devctx_t *d, const opts_t *o)
{
    if (pm_check(d))
        return EXIT_DEVICE;
    unsigned chan = o->chan;
    if (o->group > 3 || o->div > 255 || o->pre > 1023) {
        fprintf(stderr, "error: --group 0..3, --div 0..255, --pre 0..1023\n");
        return EXIT_USAGE;
    }
    if (o->trig_pin >= 0) {
        int found = -1;
        for (int ch = 0; ch < 36; ch++)
            if (pm_groups[o->group][ch] == o->trig_pin)
                found = ch;
        if (found < 0) {
            fprintf(stderr, "error: pin %d is not in trace group %u\n", o->trig_pin, o->group);
            return EXIT_USAGE;
        }
        chan = (unsigned)found;
    }
    if (chan > 35) {
        fprintf(stderr, "error: --chan 0..35\n");
        return EXIT_USAGE;
    }
    uint8_t regs[8] = { 0 /* 20: snapshots off while tracing */, 0 /* 21: keep */, (uint8_t)o->group,
                        (uint8_t)o->div, (uint8_t)chan, (uint8_t)o->mode, (uint8_t)o->pre, (uint8_t)(o->pre >> 8) };
    uint8_t fsel = 0;
    if (pinnacle_fpkt_read(&d->f, PM_R_FSEL, &fsel, 1) != PINNACLE_OK)
        return EXIT_DEVICE;
    regs[1] = fsel;
    if (pinnacle_fpkt_write_reg(&d->f, PM_R_TCMD, 0x08) != PINNACLE_OK ||   /* stop an old capture */
        pinnacle_fpkt_write(&d->f, PM_R_SNAP_ON, regs, sizeof(regs)) != PINNACLE_OK)
        return EXIT_DEVICE;
    fprintf(stderr, "Trace: group %u, one sample every %u IFCLK (%.1f ns, %.1f us in all), trigger pin %u "
            "(channel %u) %s, %u samples before it\n", o->group, o->div + 1, (o->div + 1) * 1000.0 / 30,
            1024 * (o->div + 1) / 30.0, pm_groups[o->group][chan], chan,
            (const char *[]){ "now", "rise", "fall", "edge", "high", "low" }[o->mode], o->pre);
    pm_t *m = pm_new();
    if (!m)
        return EXIT_DEVICE;
    sctx_t c;
    memset(&c, 0, sizeof(c));
    c.dump = o->dump;
    c.on_record_extra = pm_record;
    c.extra_ctx = m;
    m->tcap_want = 0x1000;   /* none until armed */
    g_pm = m;
    memset(&g_tr, 0, sizeof(g_tr));
    g_tr.o = o;
    if (o->alt1_secs > 0) {
        /* E9: arm now (streams off), alt 1 for alt1_secs with no I2C traffic of ours, alt 3 again, then
         * collect. The capture survives: it is reset only by the power-on reset and register 28 b3 (stop);
         * the PA3 interlock and register 04 only stop the stream writer, which resumes at the same chunk
         * (pinmon.v, trace capture / monitor-stream writer). */
        uint8_t capno = 0, r[2] = { 0xff, 0xff };
        if (pinnacle_fpkt_read(&d->f, PIN_FPKT_REG_CTRL, r, 2) != PINNACLE_OK || r[0] != 0 || (r[1] & 0x08) ||
            pinnacle_fpkt_read(&d->f, PM_R_TCMD + 1, &capno, 1) != PINNACLE_OK) {
            fprintf(stderr, "error: not switching to alt 1: register 04 = %02x, 05 = %02x (04 must be 00)\n", r[0], r[1]);
            free(m);
            return EXIT_DEVICE;
        }
        m->tcap_want = (uint8_t)(capno + 1);
        m->tgot = 0;
        if (pinnacle_fpkt_write_reg(&d->f, PM_R_TCMD, 0x01) != PINNACLE_OK) {
            free(m);
            return EXIT_DEVICE;
        }
        g_tr.armed = 1;
        fprintf(stderr, "Armed (capture %u); alt setting 1 for %.1f s (PRST# released), no I2C from here\n",
                (uint8_t)(capno + 1), o->alt1_secs);
        int alt_ok = libusb_set_interface_alt_setting(d->dev.handle, PINNACLE_INTERFACE_NUM, 1) == 0;
        if (alt_ok)
            sleep_ms((unsigned)(o->alt1_secs * 1000));
        if (libusb_set_interface_alt_setting(d->dev.handle, PINNACLE_INTERFACE_NUM, 3) != 0 || !alt_ok) {
            fprintf(stderr, "error: alt setting change failed\n");
            free(m);
            return EXIT_DEVICE;
        }
        fprintf(stderr, "Alt setting 3 again; collecting the trace (if it has not triggered yet, our own register "
                        "traffic triggers it now: then the first transfer decodes as f0)\n");
    }
    opts_t oo = *o;
    oo.secs = o->wait_secs + 10;   /* the forced trigger comes after wait_secs; then 16 records */
    int bad = 0;
    int code = run_stream(d, &oo, &c, PIN_FPKT_CTRL_STREAMS, &bad, trace_poll);
    pinnacle_fpkt_write_reg(&d->f, PM_R_SNAP_ON, 1);
    if (m->tgot != 0xffff) {
        fprintf(stderr, "error: the trace did not arrive whole (chunks %04x)\n", m->tgot);
        if (code == EXIT_OK)
            code = EXIT_CHECK;
    } else {
        fprintf(stderr, "Capture %u%s: writing %s\n", m->tcapno, m->tforced ? " (forced)" : "", o->vcd);
        if (pm_write_vcd(m, o->vcd) != 0 && code == EXIT_OK)
            code = EXIT_USAGE;
        /* I2C decode when the group has SCL (142) and SDA (143) */
        int cs = -1, cd = -1;
        for (int ch = 0; ch < 36; ch++) {
            if (pm_groups[m->tgroup][ch] == 142) cs = ch;
            if (pm_groups[m->tgroup][ch] == 143) cd = ch;
        }
        if (cs >= 0 && cd >= 0) {
            static uint8_t scl[1024], sda[1024];
            static char txt[8192];
            for (unsigned k = 0; k < 1024; k++) {
                const uint8_t *b = m->tbuf[k];
                uint64_t v = (uint64_t)b[0] | (uint64_t)b[1] << 8 | (uint64_t)b[2] << 16 | (uint64_t)b[3] << 24 |
                             (uint64_t)(b[4] & 0xf) << 32;
                scl[k] = (uint8_t)(v >> cs & 1);
                sda[k] = (uint8_t)(v >> cd & 1);
            }
            pin_i2cdec_stats_t ist;
            pin_i2cdec(scl, sda, 1024, txt, sizeof(txt), &ist);
            printf("I2C in the trace (142 SCL / 143 SDA): %s\n", ist.bytes || ist.starts ? txt : "(no activity)");
            if (ist.first_addr >= 0)
                printf("first address byte %02x at sample %u (trigger at %u): %s\n", ist.first_addr, ist.first_sample,
                       m->tpre, (ist.first_addr & 0xfe) == 0xf0 ? "our own register slave (0xf0)"
                                : (ist.first_addr & 0xf0) == 0xa0 ? "an EEPROM (0xa0-0xaf): FW3226 ROM or the FX2's"
                                                                  : "another device");
        }
    }
    if (code == EXIT_OK && bad)
        code = EXIT_CHECK;
    pin_fpkt_free(c.p);
    free(m);
    return code;
}

/* ------------------------------------------------------------------ reset / release / cold-check */

/* I2C to the decoder (4a) or encoder (54) through the FX2's config ops: "01 addr n sub data.." (write,
 * reply "01 01 .." when acknowledged) and "02 addr nr 01 sub" (read, reply "02 01 data.."). Only these two
 * addresses (main() checks); the core's guard (pinnacle_cfg_guard.h) refuses EEPROM addresses anyway. */
static int cmd_i2c_wr(devctx_t *d, uint8_t addr, uint8_t sub, const uint8_t *b, unsigned n)
{
    uint8_t req[64], reply[64];
    req[0] = 0x01;
    req[1] = addr;
    req[2] = (uint8_t)(n + 1);
    req[3] = sub;
    memcpy(req + 4, b, n);
    int len = 0;
    if (pinnacle_cfg_xfer(&d->dev, req, (int)(4 + n), reply, sizeof(reply), &len) != PINNACLE_OK || len < 2 ||
        reply[1] != 0x01) {
        fprintf(stderr, "error: I2C write %02x sub %02x: not acknowledged\n", addr, sub);
        return EXIT_DEVICE;
    }
    printf("i2c %02x: wrote %u byte(s) from %02x\n", addr, n, sub);
    return EXIT_OK;
}

static int cmd_i2c_rd(devctx_t *d, uint8_t addr, uint8_t sub, unsigned n)
{
    uint8_t req[5] = { 0x02, addr, (uint8_t)n, 0x01, sub }, reply[64];
    int len = 0;
    if (pinnacle_cfg_xfer(&d->dev, req, sizeof(req), reply, sizeof(reply), &len) != PINNACLE_OK ||
        len < (int)n + 2 || reply[1] != 0x01) {
        fprintf(stderr, "error: I2C read %02x sub %02x: not acknowledged\n", addr, sub);
        return EXIT_DEVICE;
    }
    printf("i2c %02x [%02x]:", addr, sub);
    for (unsigned i = 0; i < n; i++)
        printf(" %02x", reply[2 + i]);
    printf("\n");
    return EXIT_OK;
}

/* Config op 03 (assert) or 04 (release) for one chip: f0 = the FPGA's reset line (FX2 PA3), 4a = the
 * SAA7113, 54 = the ADV7179 (PD1), f2 = the AC'97 codec (PD3). The reply's second byte is the FX2's port D. */
static int cmd_reset(devctx_t *d, uint8_t op, uint8_t addr)
{
    uint8_t iod = 0;
    if (pinnacle_cfg_op(&d->dev, op, addr, &iod) != PINNACLE_OK) {
        fprintf(stderr, "error: config op %02x %02x failed\n", op, addr);
        return EXIT_DEVICE;
    }
    printf("%s %02x: done, FX2 port D = %02x\n", op == 0x03 ? "reset (asserted)" : "released", addr, iod);
    return EXIT_OK;
}

/* Op 06 and, with a design running, registers 00-07 at 0xf0: no alt setting change, no write. */
static int cmd_cold_check(devctx_t *d)
{
    uint8_t up = 0;
    if (pinnacle_cfg_op(&d->dev, 0x06, 0x00, &up) != PINNACLE_OK) {
        fprintf(stderr, "error: op 06 failed\n");
        return EXIT_DEVICE;
    }
    printf("op 06: %02x (%s)\n", up, up == 0x01 ? "a design is running" : "no design running: cold");
    if (up != 0x01)
        return EXIT_OK;
    pinnacle_fpkt_t f;
    memset(&f, 0, sizeof(f));
    f.dev = &d->dev;
    uint8_t r[8];
    if (pinnacle_fpkt_read(&f, 0x00, r, sizeof(r)) != PINNACLE_OK) {
        printf("I2C 0xf0: no answer (not one of ours, or a design without the register block)\n");
        return EXIT_OK;
    }
    printf("I2C 0xf0 regs 00-07:");
    for (int i = 0; i < 8; i++)
        printf(" %02x", r[i]);
    printf("\n");
    if (r[0] == PIN_FPKT_MAGIC)
        printf("own image: design %x, format %u, HDL revision %u; control %02x (streams %s), fx2 %02x\n", r[1],
               r[2], r[3], r[4], (r[4] & 1) ? "ON" : "off", r[5]);
    else
        printf("register 00 is not %02x: not one of our images\n", PIN_FPKT_MAGIC);
    return EXIT_OK;
}

/* ------------------------------------------------------------------ fifo-probe */

#define PM_R_FIFOADR_DBG 0x2c   /* pinmon debug: b0 force the FIFOADR pins, b1 = pin 130, b2 = pin 131 */

static int parse_byte_list(const char *v, uint8_t *out, unsigned *n, unsigned max)
{
    *n = 0;
    char buf[256];
    snprintf(buf, sizeof(buf), "%s", v);
    for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) {
        unsigned b;
        if (*n >= max || parse_hex(t, 0xff, &b))
            return -1;
        out[(*n)++] = (uint8_t)b;
    }
    return *n ? 0 : -1;
}

static void fp_flags(uint8_t f, char *out, size_t cap)
{
    snprintf(out, cap, "%02x A%d B%d C%d", f, f & 1, (f >> 1) & 1, (f >> 2) & 1);
}

/* All in this one process (closing the device releases the interface: alt change, PA3 interlock and
 * a FIFO reset): for each fill setting F of register 2c, fill with streams on and no reads queued,
 * count the packets the image sent, then look at the flags with each probe setting P. */
static int cmd_fifo_probe(devctx_t *d, const uint8_t *fill, unsigned nfill, const uint8_t *probe, unsigned nprobe)
{
    if (d->f.design != PIN_FPKT_DESIGN_PINMON) {
        fprintf(stderr, "error: the running image is design %x, not the pin monitor debug image (d)\n", d->f.design);
        return EXIT_DEVICE;
    }
    pinnacle_fpkt_t *f = &d->f;
    int code = EXIT_OK, failed = 0;
    uint32_t sent[16] = { 0 };
    uint8_t after[16] = { 0 }, flags[16][16];
    memset(flags, 0xff, sizeof(flags));
    uint8_t r2c = 0;
#define FP_DO(x) do { if ((x) != PINNACLE_OK) { failed = 1; goto cleanup; } } while (0)
    FP_DO(pinnacle_fpkt_read(f, PM_R_FIFOADR_DBG, &r2c, 1));
    fprintf(stderr, "register 2c = %02x at start\n", r2c);
    FP_DO(pinnacle_fpkt_write_reg(f, PIN_FPKT_REG_CTRL, 0));
    FP_DO(pinnacle_fpkt_write_reg(f, PIN_FPKT_REG_FX2, 0));   /* full flag = FLAGB, both endpoints */
    FP_DO(pinnacle_cfg_op(f->dev, 0x08, 0x00, NULL));
    for (unsigned i = 0; i < nfill; i++) {
        uint32_t p0 = 0, p1 = 0;
        uint8_t fl = 0;
        FP_DO(pinnacle_cfg_op(f->dev, 0x08, 0x00, NULL));
        FP_DO(pinnacle_fpkt_write_reg(f, PM_R_FIFOADR_DBG, fill[i]));
        FP_DO(pinnacle_fpkt_read_u32(f, PIN_FPKT_REG_PACKETS, &p0));
        FP_DO(pinnacle_fpkt_write_reg(f, PIN_FPKT_REG_CTRL, PIN_FPKT_CTRL_STREAMS));
        sleep_ms(50);
        FP_DO(pinnacle_fpkt_write_reg(f, PIN_FPKT_REG_CTRL, 0));
        FP_DO(pinnacle_fpkt_read_u32(f, PIN_FPKT_REG_PACKETS, &p1));
        FP_DO(pinnacle_fpkt_read(f, PIN_FPKT_REG_FLAGS, &fl, 1));
        sent[i] = p1 - p0;
        after[i] = fl;
        for (unsigned j = 0; j < nprobe; j++) {
            FP_DO(pinnacle_fpkt_write_reg(f, PM_R_FIFOADR_DBG, probe[j]));
            sleep_ms(2);
            FP_DO(pinnacle_fpkt_read(f, PIN_FPKT_REG_FLAGS, &flags[i][j], 1));
        }
    }
cleanup:
    if (failed) {
        fprintf(stderr, "error: a register access or FIFO reset failed; cleaning up\n");
        code = EXIT_DEVICE;
    }
    /* always: streams off, 2c = 0, FIFO reset */
    if (pinnacle_fpkt_write_reg(f, PIN_FPKT_REG_CTRL, 0) != PINNACLE_OK ||
        pinnacle_fpkt_write_reg(f, PM_R_FIFOADR_DBG, 0) != PINNACLE_OK ||
        pinnacle_cfg_op(f->dev, 0x08, 0x00, NULL) != PINNACLE_OK) {
        fprintf(stderr, "error: cleanup (04 = 0, 2c = 0, FIFO reset) failed\n");
        code = EXIT_DEVICE;
    }
#undef FP_DO
    printf("fill 2c | packets sent in 50 ms | reg 06 after fill | reg 06 with probe 2c =");
    for (unsigned j = 0; j < nprobe; j++)
        printf(" | %02x", probe[j]);
    printf("\n");
    for (unsigned i = 0; i < nfill; i++) {
        char a[32];
        fp_flags(after[i], a, sizeof(a));
        printf("     %02x | %21u | %17s", fill[i], sent[i], a);
        for (unsigned j = 0; j < nprobe; j++) {
            char b[32];
            if (flags[i][j] == 0xff)
                snprintf(b, sizeof(b), "-");
            else
                fp_flags(flags[i][j], b, sizeof(b));
            printf(" | %s", b);
        }
        printf("\n");
    }
    printf("(2c: b0 force, b1 = pin 130, b2 = pin 131; reg 06: b0 FLAGA, b1 FLAGB, b2 FLAGC, b3 FLAGD)\n");
    uint8_t up = 0, c[2] = { 0xff, 0xff };
    if (pinnacle_cfg_op(f->dev, 0x06, 0x00, &up) == PINNACLE_OK)
        printf("op 06 at the end: %02x\n", up);
    if (pinnacle_fpkt_read(f, PIN_FPKT_REG_CTRL, c, 1) == PINNACLE_OK &&
        pinnacle_fpkt_read(f, PM_R_FIFOADR_DBG, c + 1, 1) == PINNACLE_OK)
        printf("at exit: register 04 = %02x (streams %s), 2c = %02x\n", c[0], (c[0] & 1) ? "ON" : "off", c[1]);
    else {
        printf("at exit: could not read registers 04 / 2c back\n");
        code = EXIT_DEVICE;
    }
    if (c[0] & 1)
        code = EXIT_DEVICE;
    return code;
}

/* ------------------------------------------------------------------ PCI (pciprobe image) */

/* trigger names for --trig: tunnel cycle, FRAME# falling (any master), fault, switched off */
static int parse_trig(const char *v, unsigned *mask)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", v);
    *mask = 0;
    for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) {
        if (!strcmp(t, "tunnel")) *mask |= 1;
        else if (!strcmp(t, "frame")) *mask |= 2;
        else if (!strcmp(t, "fault")) *mask |= 4;
        else if (!strcmp(t, "off")) *mask |= 8;
        else if (!strcmp(t, "none")) ;
        else return -1;
    }
    return 0;
}

static void pci_print_reply(const char *what, uint32_t addr, const pin_pci_reply_t *r)
{
    printf("%-8s %08x: %s", what, addr, pin_pci_status_text(r->status));
    if (r->lat & 7)
        printf(", DEVSEL# edge %u", r->lat & 7);
    printf(", end edge %u", r->lat >> 3);
    if (r->retries)
        printf(", %u retries", r->retries);
    printf(", data %08x\n", r->data);
}

static int pci_check_image(devctx_t *d)
{
    char why[200];
    if (pinnacle_pciprobe_check(&d->f, why, sizeof(why))) {
        fprintf(stderr, "error: %s\n", why);
        return -1;
    }
    return 0;
}

static void pci_print_state(const pinnacle_pciprobe_state_t *s)
{
    pin_pci_stat_t ps;
    pin_pci_stat_decode(s->stat, &ps);
    static const char *arb[] = { "off", "FW3226 granted", "revoking", "tunnel master" };
    printf("control      %02x: layer %s%s%s\n", s->ctl, (s->ctl & 1) ? "ENABLED" : "off",
           (s->ctl & 2) ? ", GNT# parked" : "", (s->ctl & 0x10) ? ", readback check OFF" : "");
    printf("status       %08x: %s, fault code %u (%s), arbiter %s\n", s->stat, ps.fault ? "FAULT" : "no fault",
           ps.fault_code, pin_pci_fault_text(ps.fault_code), arb[ps.arb_state & 3]);
    printf("live         %02x: PA3 %d, fault %d, GNT# driven %d, pad 124 (alt 1: FX2 FLAGD = EP8 full, expect 0) %d, "
           "pad 126 %d, keep-alive expired %d, image drives PAR %d\n",
           s->live, s->live & 1, (s->live >> 1) & 1, (s->live >> 2) & 1, (s->live >> 3) & 1, (s->live >> 4) & 1,
           (s->live >> 5) & 1, (s->live >> 6) & 1);
    printf("switched off %02x:%s%s%s%s%s (since the last enable)\n", s->off_why, s->off_why ? "" : " never",
           (s->off_why & 1) ? " PA3" : "", (s->off_why & 2) ? " keep-alive" : "", (s->off_why & 4) ? " host" : "",
           (s->off_why & 8) ? " GNT#-readback" : "");
    printf("bus now      FRAME# %d IRDY# %d TRDY# %d DEVSEL# %d STOP# %d GNT# %d, C/BE# %x, AD (pad order) %08x\n",
           s->lines & 1, (s->lines >> 1) & 1, (s->lines >> 2) & 1, (s->lines >> 3) & 1, (s->lines >> 4) & 1,
           (s->lines >> 5) & 1, s->cbe & 0xf, s->ad);
    printf("tunnel       %u started, %u done%s%s\n", s->gocnt, s->donecnt, (s->state & 1) ? ", BUSY" : "",
           (s->state & 2) ? ", a start was ignored (busy)" : "");
    printf("trace        %s%s%s%s\n", (s->tctl & 1) ? "armed" : "", (s->tctl & 2) ? "post-trigger" : "",
           (s->tctl & 4) ? "done" : "", !(s->tctl & 7) ? "idle" : "");
}

static int cmd_pci_status(devctx_t *d)
{
    if (pci_check_image(d))
        return EXIT_DEVICE;
    pinnacle_pciprobe_t p = { .f = &d->f };
    pinnacle_pciprobe_state_t s;
    if (pinnacle_pciprobe_read_state(&p, &s) != PINNACLE_OK) {
        fprintf(stderr, "error: register read failed\n");
        return EXIT_DEVICE;
    }
    pci_print_state(&s);
    return EXIT_OK;
}

static int cmd_pci_off(devctx_t *d)
{
    if (pci_check_image(d))
        return EXIT_DEVICE;
    if (pinnacle_pciprobe_off(&d->f) != PINNACLE_OK) {
        fprintf(stderr, "error: switching the layer off failed\n");
        return EXIT_DEVICE;
    }
    printf("PCI layer off\n");
    return cmd_pci_status(d);
}

/* --- trace output ---------------------------------------------------------- */

static void pci_trace_text(FILE *fp, const pin_pci_sample_t *s, unsigned n, int trig)
{
    fprintf(fp, "# pciprobe trace: %u samples, trigger at %d. t = IFCLK cycles from the first sample. Pins: 1 = high.\n"
                "# oe: a=AD c=C/BE# f=FRAME# i=IRDY# g=GNT# p=PAR driven by the FPGA; AD/C/BE# as on the pads (pad order)\n",
            n, trig);
    fprintf(fp, "#  idx      t  FRAME IRDY TRDY DEVSEL STOP GNT p124 p126 PAR C/BE#  AD        oe      master arb en flt pa3\n");
    uint64_t t = 0;
    for (unsigned i = 0; i < n; i++) {
        if (i)
            t += (uint16_t)((s[i].ts - s[i - 1].ts) & s[i].ts_mask);
        char oe[7] = "------";
        if (s[i].ad_oe) oe[0] = 'a';
        if (s[i].cbe_oe) oe[1] = 'c';
        if (s[i].frame_oe) oe[2] = 'f';
        if (s[i].irdy_oe) oe[3] = 'i';
        if (s[i].gnt_oe) oe[4] = 'g';
        if (s[i].par_oe) oe[5] = 'p';
        fprintf(fp, "%s%4u %7llu  %5u %4u %4u %6u %4u %3u %4u %4u %3u     %x  %08x  %s  %-6s %3u %2u %3u %3u\n",
                (int)i == trig ? ">" : " ", i, (unsigned long long)t, s[i].frame, s[i].irdy, s[i].trdy, s[i].devsel,
                s[i].stop, s[i].gnt, s[i].inta, s[i].p126, s[i].par, s[i].cbe, s[i].ad, oe,
                pin_pci_master_state_text(s[i].m_state), s[i].arb_state, s[i].enabled, s[i].fault, s[i].pa3);
    }
}

static int pci_trace_vcd(const char *path, const pin_pci_sample_t *s, unsigned n)
{
    FILE *fp = fopen(path, "w");
    if (!fp) {
        perror(path);
        return -1;
    }
    static const char *names[] = { "FRAME_n", "IRDY_n", "TRDY_n", "DEVSEL_n", "STOP_n", "GNT_n", "pad124_FLAGD", "pad126",
                                   "ad_oe", "cbe_oe", "frame_oe", "irdy_oe", "gnt_oe", "fault", "enabled", "pa3" };
    fprintf(fp, "$timescale 1ns $end\n$scope module pciprobe $end\n");
    for (int i = 0; i < 16; i++)
        fprintf(fp, "$var wire 1 %c %s $end\n", 'a' + i, names[i]);
    fprintf(fp, "$var wire 4 q CBE_n $end\n$var wire 32 r AD_padorder $end\n$var wire 4 s master_state $end\n"
                "$var wire 2 t arb_state $end\n$var wire 1 u PAR $end\n$var wire 1 v par_oe $end\n"
                "$upscope $end\n$enddefinitions $end\n");
    uint64_t t = 0;
    for (unsigned i = 0; i < n; i++) {
        if (i)
            t += (uint16_t)((s[i].ts - s[i - 1].ts) & s[i].ts_mask);
        const pin_pci_sample_t *x = &s[i];
        uint8_t v[16] = { x->frame, x->irdy, x->trdy, x->devsel, x->stop, x->gnt, x->inta, x->p126, x->ad_oe,
                          x->cbe_oe, x->frame_oe, x->irdy_oe, x->gnt_oe, x->fault, x->enabled, x->pa3 };
        fprintf(fp, "#%llu\n", (unsigned long long)(t * 100 / 3));
        for (int k = 0; k < 16; k++)
            fprintf(fp, "%u%c\n", v[k], 'a' + k);
        fprintf(fp, "b");
        for (int k = 3; k >= 0; k--)
            fputc('0' + ((x->cbe >> k) & 1), fp);
        fprintf(fp, " q\nb");
        for (int k = 31; k >= 0; k--)
            fputc('0' + ((x->ad >> k) & 1), fp);
        fprintf(fp, " r\nb");
        for (int k = 3; k >= 0; k--)
            fputc('0' + ((x->m_state >> k) & 1), fp);
        fprintf(fp, " s\nb%u%u t\n%uu\n%uv\n", (x->arb_state >> 1) & 1, x->arb_state & 1, x->par, x->par_oe);
    }
    fclose(fp);
    return 0;
}

static int pci_trace_dump(pinnacle_pciprobe_t *p, const char *out)
{
    static pin_pci_sample_t s[PIN_PCI_TRACE_DEPTH];
    unsigned n = 0;
    int trig = -1;
    if (pinnacle_pciprobe_trace_read(p, s, PIN_PCI_TRACE_DEPTH, &n, &trig) != PINNACLE_OK) {
        fprintf(stderr, "error: trace read failed\n");
        return -1;
    }
    size_t l = out ? strlen(out) : 0;
    if (out && l > 4 && !strcmp(out + l - 4, ".vcd")) {
        if (pci_trace_vcd(out, s, n))
            return -1;
        fprintf(stderr, "Trace: %u samples (trigger at %d) written to %s\n", n, trig, out);
        return 0;
    }
    FILE *fp = out ? fopen(out, "w") : stdout;
    if (!fp) {
        perror(out);
        return -1;
    }
    pci_trace_text(fp, s, n, trig);
    if (out) {
        fclose(fp);
        fprintf(stderr, "Trace: %u samples (trigger at %d) written to %s\n", n, trig, out);
    }
    return 0;
}

static int cmd_pci_trace(devctx_t *d, const opts_t *o)
{
    if (pci_check_image(d))
        return EXIT_DEVICE;
    pinnacle_pciprobe_t p = { .f = &d->f };
    return pci_trace_dump(&p, o->out) ? EXIT_DEVICE : EXIT_OK;
}

/* --- sessions ---------------------------------------------------------------- */

typedef int (*pci_body_fn)(pinnacle_pciprobe_t *p, const opts_t *o, const char **pos, int npos);

/* begin (checks, alt 1, Trhfa, enable), arm the trace if asked, body, end (off, alt 3), the trace */
static int pci_session(devctx_t *d, const opts_t *o, pci_body_fn body, const char **pos, int npos)
{
    if (pci_check_image(d))
        return EXIT_DEVICE;
    pinnacle_pciprobe_t p;
    char why[256];
    if (pinnacle_pciprobe_begin(&p, &d->f, o->trhfa_ms, why, sizeof(why)) != PINNACLE_OK) {
        fprintf(stderr, "error: PCI session not started: %s\n", why);
        pinnacle_pciprobe_end(&p);
        return EXIT_DEVICE;
    }
    fprintf(stderr, "PCI session: alt 1, layer enabled\n");
    int code = EXIT_OK;
    if (o->trace && pinnacle_pciprobe_trace_arm(&p, (uint8_t)o->trig_mask, o->post, o->change) != PINNACLE_OK) {
        fprintf(stderr, "error: trace arm failed\n");
        code = EXIT_DEVICE;
    }
    if (code == EXIT_OK)
        code = body(&p, o, pos, npos);
    /* the state at the end of the body, before the layer goes off */
    pinnacle_pciprobe_state_t s;
    if (pinnacle_pciprobe_read_state(&p, &s) == PINNACLE_OK) {
        pin_pci_stat_t ps;
        pin_pci_stat_decode(s.stat, &ps);
        fprintf(stderr, "At the end: control %02x, %s (code %u: %s), switched-off reasons %02x\n", s.ctl,
                ps.fault ? "FAULT" : "no fault", ps.fault_code, pin_pci_fault_text(ps.fault_code), s.off_why);
        if (ps.fault && code == EXIT_OK)
            code = EXIT_CHECK;
    }
    if (pinnacle_pciprobe_end(&p) != PINNACLE_OK) {
        fprintf(stderr, "error: ending the PCI session failed: check with pci-status; pci-off\n");
        code = EXIT_DEVICE;
    } else {
        fprintf(stderr, "PCI session ended: layer off, alt 3\n");
    }
    if (o->trace && pci_trace_dump(&p, o->trace))
        code = EXIT_DEVICE;
    return code;
}

/* raw cycle for the parity executor (pin_pci_par_cycle) */
static int probe_cycle_cb(void *user, uint8_t cmd, uint8_t be, uint8_t flags, uint32_t addr, uint32_t data,
                          pin_pci_reply_t *r)
{
    if (pinnacle_pciprobe_cycle((pinnacle_pciprobe_t *)user, cmd, be, flags, addr, data, r) != PINNACLE_OK)
        return -1;
    if (g_debug)
        fprintf(stderr, "    cycle cmd %x be %x addr %08x data %08x -> %s, data %08x\n", cmd, be, addr, data,
                pin_pci_status_text(r->status), r->data);
    return 0;
}

/* one configuration read: with the parity handling (filler pad, retry on target abort), or raw */
static int scan_read(pinnacle_pciprobe_t *p, pin_pci_par_t *par, int raw, uint32_t addr, pin_pci_reply_t *r,
                     uint32_t *sent)
{
    if (raw) {
        *sent = addr;
        return probe_cycle_cb(p, PIN_PCI_CMD_CFG_RD, 0xf, PIN_PCI_FLAGS_CFG, addr, 0, r);
    }
    return pin_pci_par_cycle(par, probe_cycle_cb, p, PIN_PCI_CMD_CFG_RD, 0xf, PIN_PCI_FLAGS_CFG, addr, 0, 1, r, sent);
}

/* The pad scan. PAR is not driven and the FW3226 target-aborts address-parity errors (src/engine/pin_pci.h),
 * so each read gets the parity handling unless --no-par. First register 0 with no AD pad high: if the
 * FW3226 claims it, IDSEL is not on an AD line (strapped). Then per pad 2..31 a read with that pad
 * alone (and --repeat N times): ok / master abort / target abort counts, the data; classes:
 * "IDs" (data = register 0's: an address bit the decode ignores, or IDSEL), "other register"
 * (a register-number pad AD2-7), "master abort" (function number AD8-10, or IDSEL when not strapped). */
static int body_scan(pinnacle_pciprobe_t *p, const opts_t *o, const char **pos, int npos)
{
    (void)pos;
    (void)npos;
    pin_pci_par_t par;
    memset(&par, 0, sizeof(par));
    par.off = 1;   /* pciprobe drives PAR */
    int raw = o->no_par, rep = o->repeat ? (int)o->repeat : 1;
    pin_pci_reply_t r;
    uint32_t sent, id = 0;
    int have_id = 0, nok = 0, nta = 0, nma = 0;
    printf("pad scan: configuration reads with one AD pad high (pad order, FPGA pin), %s, %d time%s each\n",
           raw ? "raw (no parity handling)"
           : par.off ? "PAR driven by the image: no parity handling"
                     : "address parity matched to the predicted PAR (filler pad AD15/22/23/24, retry on target abort)",
           rep, rep > 1 ? "s" : "");
    for (int k = -1; k < (int)PIN_PCI_NAD && !g_stop; k++) {
        if (k == 0 || k == 1)
            continue;   /* AD0/AD1: type 1 / reserved */
        int ok = 0, ta = 0, ma = 0, other = 0;
        uint32_t d0 = 0, rtry0 = par.retries;
        for (int i = 0; i < rep; i++) {
            if (scan_read(p, &par, raw, k < 0 ? 0 : 1u << k, &r, &sent))
                return EXIT_DEVICE;
            if (r.status == PIN_PCI_ST_OK) {
                if (!ok)
                    d0 = r.data;
                else if (r.data != d0)
                    other++;
                ok++;
            } else if (r.status == PIN_PCI_ST_TABORT) {
                ta++;
            } else if (r.status == PIN_PCI_ST_MABORT) {
                ma++;
            } else {
                printf("pad %2d: %s: stopped\n", k, pin_pci_status_text(r.status));
                return EXIT_CHECK;
            }
        }
        nok += ok > 0;
        nta += ta > 0 && !ok;
        nma += ma == rep;
        char w[32];
        if (k < 0)
            snprintf(w, sizeof(w), "no pad      ");
        else
            snprintf(w, sizeof(w), "pad %2d (%3u)", k, pin_pci_ad_pin[k]);
        printf("%s: ok %d, target abort %d, master abort %d", w, ok, ta, ma);
        if (!raw && par.retries != rtry0)
            printf(" (%u parity retries)", par.retries - rtry0);
        if (ok) {
            printf(", data %08x%s", d0, other ? " (CHANGES between repeats)" : "");
            if (k < 0) {
                id = d0;
                have_id = 1;
                printf("  <- claimed with no AD pad high: IDSEL is not on an AD line");
            } else if (have_id) {
                printf("  %s", d0 == id ? "IDs (ignored address bit)" : "another register (AD2-7?)");
            }
        } else if (ma == rep) {
            printf("  %s", k < 0 ? "(IDSEL on an AD line: the pad that answers is it)" : "(function number AD8-10, or not IDSEL)");
        }
        printf("\n");
    }
    if (!raw)
        printf("parity: %u cycles, %u filler flips, %u retries after a target abort, %u mispredictions\n",
               par.cycles, par.flips, par.retries, par.mispredicts);
    printf("pads with an ok read: %d, only target aborts: %d, only master aborts: %d\n", nok, nta, nma);
    return EXIT_OK;
}

static int body_discover(pinnacle_pciprobe_t *p, const opts_t *o, const char **pos, int npos)
{
    (void)pos;
    (void)npos;
    static pin_pcidisc_t dd;
    pin_pcidisc_opts_t opt = { .mem = o->mem, .lps = o->lps };
    pin_pcidisc_init(&dd, &opt);
    pin_pci_req_t rq;
    pin_pci_par_t par;
    memset(&par, 0, sizeof(par));
    par.off = 1;   /* pciprobe drives PAR: no parity handling */
    int rc, n = 0;
    while (!g_stop && (rc = pin_pcidisc_next(&dd, &rq)) == 1) {
        pin_pci_reply_t r;
        par.cfg_base = pin_pcidisc_cfg_base(&dd);
        if (pin_pci_par_cycle(&par, probe_cycle_cb, p, rq.cmd, rq.be, rq.flags, rq.addr, rq.data, rq.filler, &r, NULL))
            return EXIT_DEVICE;
        n++;
        if (g_debug || r.status > PIN_PCI_ST_MABORT)
            fprintf(stderr, "  %-52s %s %08x be %x -> %s %08x\n", rq.what,
                    rq.cmd == PIN_PCI_CMD_CFG_WR || rq.cmd == PIN_PCI_CMD_MEM_WR ? "W" : "R", rq.addr, rq.be,
                    pin_pci_status_text(r.status), r.data);
        if (r.status > PIN_PCI_ST_MABORT) {
            fprintf(stderr, "error: %s: %s; stopped\n", rq.what, pin_pci_status_text(r.status));
            printf("%s", dd.log);
            return EXIT_CHECK;
        }
        pin_pcidisc_reply(&dd, r.status, r.data);
    }
    if (g_stop)
        return EXIT_CHECK;
    printf("%s", dd.log);
    printf("%d entries, %u PCI cycles (parity: %u filler flips, %u retries after a target abort, %u setter reads, "
           "%u mispredictions)\n", n, par.cycles, par.flips, par.retries, par.setters, par.mispredicts);
    if (rc < 0) {
        printf("discovery FAILED: %s\n", dd.msg);
        return EXIT_CHECK;
    }
    static char q[8192];
    pin_pcidisc_qsf(&dd, q, sizeof(q));
    int solved = pin_pcidisc_solved(&dd);
    printf("AD map (%d of 32 solved%s), for fpga/common/marvin700_pins.qsf:\n%s", solved,
           solved < 32 ? (dd.guess_ok ? ", the rest from the pad-order guess: VERIFY" : ", the guess does not fit")
                       : "",
           q);
    if (o->out) {
        FILE *fp = fopen(o->out, "w");
        if (!fp) {
            perror(o->out);
            return EXIT_USAGE;
        }
        fprintf(fp, "# pciprobe AD discovery (%s stage%s): %d of 32 solved\n%s%s",
                o->lps ? "config + memory + LPS" : o->mem ? "config + memory" : "config", o->mem ? "s" : "", solved,
                dd.log, q);
        fclose(fp);
        fprintf(stderr, "Written to %s\n", o->out);
    }
    return solved == 32 ? EXIT_OK : EXIT_CHECK;
}

/* pci OP..: cfgrd A | cfgwr A D[:BE] | memrd A | memwr A D[:BE] | status | delay N (hex, pad order) */
static int pci_parse_ops(const char **pos, int npos)
{
    for (int i = 0; i < npos;) {
        const char *op = pos[i];
        int args = !strcmp(op, "cfgrd") || !strcmp(op, "memrd") || !strcmp(op, "delay") ? 1
                   : !strcmp(op, "cfgwr") || !strcmp(op, "memwr")                        ? 2
                   : !strcmp(op, "status") || !strcmp(op, "badpar-a") || !strcmp(op, "badpar-d") ? 0
                                                                                        : -1;
        if (args < 0 || i + args >= npos) {
            fprintf(stderr, "error: pci: bad op or missing value at '%s' (cfgrd A, cfgwr A D[:BE], memrd A, "
                            "memwr A D[:BE], status, delay N, badpar-a, badpar-d)\n", op);
            return -1;
        }
        for (int k = 1; k <= args; k++) {
            unsigned v;
            char b[32];
            snprintf(b, sizeof(b), "%s", pos[i + k]);
            char *c = strchr(b, ':');
            if (c) {
                unsigned be;
                *c = 0;
                if (k != 2 || parse_hex(c + 1, 0xf, &be)) {
                    fprintf(stderr, "error: pci: '%s': :BE only on write data (hex 0..f)\n", pos[i + k]);
                    return -1;
                }
            }
            /* delay: at most 2^24 IFCLK (0.56 s); the image's master cannot be stopped in a delay
             * (pci_master's kill does not end S_DELAY yet), and the keep-alive is 2.2 s */
            if (parse_hex(b, 0xffffffffu, &v) || (!strcmp(op, "delay") && v > 0x1000000u)) {
                fprintf(stderr, "error: pci: '%s' is not a hex value%s\n", pos[i + k],
                        !strcmp(op, "delay") ? " (delay up to 1000000 = 2^24 IFCLK, 0.56 s)" : "");
                return -1;
            }
        }
        i += 1 + args;
    }
    return 0;
}

static int body_ops(pinnacle_pciprobe_t *p, const opts_t *o, const char **pos, int npos)
{
    static pin_pci_par_t ops_par;
    memset(&ops_par, 0, sizeof(ops_par));
    ops_par.off = 1;   /* pciprobe drives PAR */
    for (int i = 0; i < npos && !g_stop;) {
        const char *op = pos[i];
        unsigned a = 0, dv = 0, be = 0xf;
        pin_pci_reply_t r;
        pinnacle_status_t st;
        if (!strcmp(op, "badpar-a") || !strcmp(op, "badpar-d")) {
            /* E8: the next op's address (a) or write data (d) phase gets inverted PAR */
            uint8_t cur = 0;
            if (pinnacle_fpkt_read(p->f, PIN_PCI_R_PARFLIP, &cur, 1) != PINNACLE_OK ||
                pinnacle_fpkt_write_reg(p->f, PIN_PCI_R_PARFLIP, (uint8_t)(cur | (op[7] == 'a' ? 1 : 2))) != PINNACLE_OK)
                return EXIT_DEVICE;
            printf("%-8s the next op's %s PAR is inverted\n", op, op[7] == 'a' ? "address" : "write data");
            i++;
            continue;
        }
        if (!strcmp(op, "status")) {
            pin_pci_entry_t e = { .op = PIN_PCI_OP_STATUS };
            if ((st = pinnacle_pciprobe_entry(p, &e, &r)) != PINNACLE_OK)
                return EXIT_DEVICE;
            pin_pci_stat_t ps;
            pin_pci_stat_decode(r.data, &ps);
            printf("status   %08x: fault %d code %u (%s), arbiter %u\n", r.data, ps.fault, ps.fault_code,
                   pin_pci_fault_text(ps.fault_code), ps.arb_state);
            i++;
            continue;
        }
        parse_hex(pos[i + 1], 0xffffffffu, &a);
        if (!strcmp(op, "delay")) {
            pin_pci_entry_t e = { .op = PIN_PCI_OP_DELAY, .data = a };
            if ((st = pinnacle_pciprobe_entry(p, &e, &r)) != PINNACLE_OK)
                return EXIT_DEVICE;
            printf("delay    %u IFCLK\n", a);
            i += 2;
            continue;
        }
        int wr = !strcmp(op, "cfgwr") || !strcmp(op, "memwr"), cfg = op[0] == 'c';
        if (wr) {
            char b[32];
            snprintf(b, sizeof(b), "%s", pos[i + 2]);
            char *c = strchr(b, ':');
            if (c) {
                *c = 0;
                parse_hex(c + 1, 0xf, &be);
            }
            parse_hex(b, 0xffffffffu, &dv);
        }
        uint8_t cmd = cfg ? (wr ? PIN_PCI_CMD_CFG_WR : PIN_PCI_CMD_CFG_RD) : (wr ? PIN_PCI_CMD_MEM_WR : PIN_PCI_CMD_MEM_RD);
        uint8_t flags = (uint8_t)((cfg ? PIN_PCI_FLAGS_CFG : 0) | (o->noretry ? PIN_PCI_FLAGS_NO_RETRY : 0));
        uint32_t sent = a;
        if (o->use_par) {
            if (pin_pci_par_cycle(&ops_par, probe_cycle_cb, p, cmd, (uint8_t)be, flags, a, dv, cfg, &r, &sent))
                return EXIT_DEVICE;
        } else if ((st = pinnacle_pciprobe_cycle(p, cmd, (uint8_t)be, flags, a, dv, &r)) != PINNACLE_OK) {
            return EXIT_DEVICE;
        }
        pci_print_reply(op, sent, &r);
        if (r.status > PIN_PCI_ST_RETRY) {
            fprintf(stderr, "error: %s; the remaining ops are not run\n", pin_pci_status_text(r.status));
            return EXIT_CHECK;
        }
        i += wr ? 3 : 2;
    }
    return g_stop ? EXIT_CHECK : EXIT_OK;
}

/* ------------------------------------------------------------------ FX2 RAM (fx2-verify / fx2-dump / fx2-load) */

/* Reads a whole file into buf (cap bytes; a longer file is an error). Returns the length or -1. */
static long read_whole(const char *path, uint8_t *buf, size_t cap)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return -1;
    size_t n = fread(buf, 1, cap, f);
    int more = fgetc(f) != EOF;
    fclose(f);
    return more ? -1 : (long)n;
}

/* docs/datasheets/fx2-eeprom/<name> from the current directory and the tool's directory, each
 * and up to five parents. 0 and the path in out if found. */
static int find_eeprom_image(const char *name, char *out, size_t cap)
{
    char bases[2][1024];
    snprintf(bases[0], sizeof(bases[0]), ".");
    bases[1][0] = 0;
    if (g_argv0) {
        size_t dl = 0;
        for (const char *q = g_argv0; *q; q++)
            if (*q == '/' || *q == '\\')
                dl = (size_t)(q - g_argv0);
        if (dl && dl < sizeof(bases[1])) {
            memcpy(bases[1], g_argv0, dl);
            bases[1][dl] = 0;
        }
    }
    for (int b = 0; b < 2; b++) {
        if (!bases[b][0])
            continue;
        char up[64] = "";
        for (int k = 0; k <= 5; k++) {
            snprintf(out, cap, "%s/%sdocs/datasheets/fx2-eeprom/%s", bases[b], up, name);
            FILE *f = fopen(out, "rb");
            if (f) {
                fclose(f);
                return 0;
            }
            strcat(up, "../");
        }
    }
    return -1;
}

static void fx2_print_report(const pinnacle_fx2ram_report_t *r)
{
    printf("Compared %u bytes (range %04x-%04x): %u differ, %u unexpected%s\n", r->cmp.compared, r->first,
           r->end ? r->end - 1u : 0u, r->cmp.mismatches, r->cmp.unexpected,
           r->cmp.missing ? " (some image bytes not compared)" : "");
    for (unsigned k = 0; k < r->cmp.ndiffs; k++)
        printf("  %04x: image %02x, RAM %02x%s\n", r->diffs[k].addr, r->diffs[k].want, r->diffs[k].got,
               r->diffs[k].expected ? "  (expected: patched by the running firmware)" : "");
    if (r->cmp.mismatches > r->cmp.ndiffs)
        printf("  ... %u more\n", r->cmp.mismatches - r->cmp.ndiffs);
}

static int fx2_session(devctx_t *d, const opts_t *o, pinnacle_fx2ram_t *s)
{
    if (pinnacle_fx2ram_attach(s, &d->dev, d->lock) != PINNACLE_FX2RAM_OK) {
        fprintf(stderr, "error: cannot use the device for FX2 RAM access\n");
        return -1;
    }
    if (o->chunk)
        s->chunk = o->chunk;
    fprintf(stderr, "FX2 code RAM: 0000-%04x, %u bytes per 0xA0 transfer\n", s->code_end - 1u, s->chunk);
    return 0;
}

/* After CPUCS = 0 with the vendor firmware in RAM: its start-up runs again, puts port D back to
 * inputs (any FPGA image is lost) and re-enumerates the unit by itself (measured 2026-12-18: off
 * USB, back after ~3 s under the same port-path id), so the handle from before is dead. Follows
 * the unit to its new handle (pinnacle_fx2ram_wait_back_dev) and probes f8 there. Prints the
 * re-enumeration and the f8 answer; returns 1 if the unit answers again. */
static int fx2_follow_release(devctx_t *d, const char *id, int old_addr, int have_before, uint8_t before)
{
    printf("CPUCS = 0 written: the firmware in RAM starts again from 0000. The vendor's start-up puts FX2 port D\n"
           "back to inputs and re-enumerates: ANY FPGA IMAGE IS LOST (load it again).\n");
    if (!id[0]) {
        printf("Re-enumeration: cannot follow (unit opened from a file descriptor); replug, then probe\n");
        return 0;
    }
    printf("Waiting for the unit to re-enumerate at %s (up to %u s)...\n", id, PINNACLE_FX2RAM_BACK_TIMEOUT_MS / 1000u);
    fflush(stdout);
    pinnacle_fx2ram_back_t b;
    pinnacle_fx2ram_err_t e = pinnacle_fx2ram_wait_back_dev(&d->dev, id, old_addr, PINNACLE_FX2RAM_BACK_TIMEOUT_MS, &b);
    if (b.reenumerated)
        printf("Re-enumeration: yes (%s; %s after %.2f s, handle re-opened)\n",
               b.seen_gone ? "it left USB" : "it came back as a new device",
               e == PINNACLE_FX2RAM_OK ? "answering" : "not answering", b.waited_ms / 1000.0);
    else if (e == PINNACLE_FX2RAM_OK)
        printf("Re-enumeration: none seen within %.2f s (the old handle still answers)\n", b.waited_ms / 1000.0);
    else
        printf("Re-enumeration: %s\n", b.seen_gone ? "it left USB and did not come back" : "the unit stopped answering");
    if (e != PINNACLE_FX2RAM_OK) {
        printf("After: no f8 answer within %u s: replug the unit\n", PINNACLE_FX2RAM_BACK_TIMEOUT_MS / 1000u);
        return 0;
    }
    printf("After: f8 answers %02x%s\n", b.version, have_before && b.version != before ? " (DIFFERS from before)" : "");
    return 1;
}

/* The port-path id and USB address of the open unit, taken before a release ("" for an fd: unit). */
static void fx2_port(devctx_t *d, char *id, size_t cap, int *addr)
{
    id[0] = 0;
    *addr = -1;
    if (pinnacle_device_port(&d->dev, id, cap, addr) != 0)
        id[0] = 0;
}

static int cmd_fx2_verify(devctx_t *d, const opts_t *o)
{
    uint16_t pid = d->dev.model->pid;
    char path[1200];
    if (o->image) {
        snprintf(path, sizeof(path), "%s", o->image);
    } else {
        const char *name = pinnacle_fx2ram_eeprom_name(pid);
        if (!name) {
            fprintf(stderr, "error: no EEPROM dump known for PID %04x: give --image FILE (a C2 image)\n", pid);
            return EXIT_USAGE;
        }
        if (find_eeprom_image(name, path, sizeof(path)) != 0) {
            fprintf(stderr, "error: docs/datasheets/fx2-eeprom/%s not found from here: give --image FILE (no dump of "
                    "this model yet: make the first one with MarvinFpgaTool -d ID ee-dump FILE on a freshly plugged "
                    "unit and keep it there under that name)\n", name);
            return EXIT_USAGE;
        }
    }
    static uint8_t raw[0x10000];
    long n = read_whole(path, raw, sizeof(raw));
    if (n < 0) {
        fprintf(stderr, "error: cannot read %s (or larger than 64 KB)\n", path);
        return EXIT_USAGE;
    }
    pinnacle_fx2ram_t s;
    if (fx2_session(d, o, &s) != 0)
        return EXIT_DEVICE;
    pinnacle_fx2ram_image_t *img = pinnacle_fx2ram_image_new();
    if (!img)
        return EXIT_DEVICE;
    char why[200] = "";
    if (pinnacle_fx2ram_parse_c2(raw, (size_t)n, s.code_end, img, why, sizeof(why)) != PINNACLE_FX2RAM_OK) {
        fprintf(stderr, "error: %s: %s\n", path, why);
        free(img);
        return EXIT_USAGE;
    }
    uint32_t first, end;
    pinnacle_fx2ram_extent(img, 0, 0x10000, &first, &end);
    printf("Image %s: C2, VID %04x PID %04x DID %04x config %02x, %u records, code %04x-%04x, then CPUCS = %02x\n",
           path, img->vid, img->pid, img->did, img->config, img->nrecords, (unsigned)first, (unsigned)end - 1u,
           img->cpucs_value);
    if (img->pid != pid && !o->force) {
        fprintf(stderr, "error: the image is for PID %04x, the unit is %04x (--force to compare anyway)\n",
                img->pid, pid);
        free(img);
        return EXIT_USAGE;
    }
    uint8_t v = 0;
    if (pinnacle_cfg_op(&d->dev, 0xf8, 0x00, &v) == PINNACLE_OK) {
        printf("Before: f8 answers %02x\n", v);
    } else if (!o->force) {
        fprintf(stderr, "error: the unit does not answer f8 (version) now; not touching it (--force to go on)\n");
        free(img);
        return EXIT_DEVICE;
    } else {
        printf("Before: no f8 answer (--force)\n");
    }
    char id[PINNACLE_ENUM_ID_MAX];
    int addr;
    fx2_port(d, id, sizeof(id), &addr);
    /* the compare only: no f8 on the old handle (dead once the vendor firmware re-enumerates) */
    s.io.version = NULL;
    pinnacle_fx2ram_report_t r;
    pinnacle_fx2ram_err_t e = pinnacle_fx2ram_verify(&s, img, pinnacle_fx2ram_vendor_volatile,
                                                     pinnacle_fx2ram_vendor_volatile_count, -1, &r);
    free(img);
    fx2_print_report(&r);
    int match = e == PINNACLE_FX2RAM_OK;
    printf("Compare: %s\n", match ? "MATCH (RAM = the EEPROM image, run-time bytes aside)" : pinnacle_fx2ram_strerror(e));
    if (!r.released) {
        printf("CPUCS = 0 NOT written: the 8051 may still be held: replug the unit\n");
        printf("RESULT: %s\n", pinnacle_fx2ram_strerror(e ? e : PINNACLE_FX2RAM_ERR_IO));
        return EXIT_DEVICE;
    }
    int back = fx2_follow_release(d, id, addr, 1, v);
    if (match && back) {
        printf("RESULT: match, and the unit came back. The 0xA0 RAM route works on this unit.\n");
        return EXIT_OK;
    }
    printf("RESULT: %s%s\n", match ? "match, but " : pinnacle_fx2ram_strerror(e),
           back ? (match ? "" : "; the unit came back") : (match ? "the unit did not come back" : "; the unit did not come back"));
    if (!match)
        return e == PINNACLE_FX2RAM_ERR_IO ? EXIT_DEVICE : EXIT_CHECK;
    return EXIT_DEVICE;
}

static int cmd_fx2_dump(devctx_t *d, const opts_t *o, const char *file)
{
    pinnacle_fx2ram_t s;
    if (fx2_session(d, o, &s) != 0)
        return EXIT_DEVICE;
    uint32_t start = o->have_range ? o->range_start : 0, len = o->have_range ? o->range_len : s.code_end;
    if (pinnacle_fx2ram_range_ok(s.code_end, start, len) != 0 || (start & 1)) {
        fprintf(stderr, "error: --range %04x:%x: START even, inside 0000-%04x or e000-e1ff\n", (unsigned)start,
                (unsigned)len, s.code_end - 1u);
        return EXIT_USAGE;
    }
    static uint8_t buf[0x10000];
    char id[PINNACLE_ENUM_ID_MAX];
    int addr;
    fx2_port(d, id, sizeof(id), &addr);
    pinnacle_fx2ram_err_t e = pinnacle_fx2ram_dump(&s, (uint16_t)start, buf, len);
    if (e != PINNACLE_FX2RAM_OK) {
        fprintf(stderr, "error: %s%s\n", pinnacle_fx2ram_strerror(e),
                s.held ? " (CPUCS = 0 failed: replug the unit)" : "");
        if (!s.held)
            fx2_follow_release(d, id, addr, 0, 0);
        return EXIT_DEVICE;
    }
    FILE *f = fopen(file, "wb");
    if (!f || fwrite(buf, 1, len, f) != len) {
        fprintf(stderr, "error: cannot write %s\n", file);
        if (f)
            fclose(f);
        return EXIT_DEVICE;
    }
    fclose(f);
    printf("Wrote %u bytes of FX2 RAM %04x-%04x to %s\n", (unsigned)len, (unsigned)start,
           (unsigned)(start + len - 1), file);
    return fx2_follow_release(d, id, addr, 0, 0) ? EXIT_OK : EXIT_DEVICE;
}

/* Writes buf to file, never over anything: refused when file exists; written to a temp name of its
 * own next to it (refused if that exists too), then renamed (file checked again just before). */
static int ee_write_new(const char *file, const uint8_t *buf, size_t n)
{
    if (pin_fs_exists(file)) {
        fprintf(stderr, "error: %s exists: not overwritten (give a new name)\n", file);
        return -1;
    }
    char tmp[1200];
    snprintf(tmp, sizeof(tmp), "%s.%ld-%ld.tmp", file, (long)time(NULL), (long)clock());
    if (pin_fs_exists(tmp)) {
        fprintf(stderr, "error: the temp file %s exists: nothing written\n", tmp);
        return -1;
    }
    FILE *f = pin_fs_fopen(tmp, "wb");
    int ok = f && fwrite(buf, 1, n, f) == n;
    if (f && fclose(f) != 0)
        ok = 0;
    if (ok && pin_fs_exists(file)) {
        fprintf(stderr, "error: %s appeared meanwhile: not overwritten\n", file);
        pin_fs_remove(tmp);
        return -1;
    }
    if (!ok || pin_fs_rename(tmp, file) != 0) {
        fprintf(stderr, "error: cannot write %s\n", file);
        pin_fs_remove(tmp);
        return -1;
    }
    return 0;
}

/* ee-dump on the MovieBox Deluxe: its 128-byte ID EEPROM (ST M24C01-W at 0x50) through OUR firmware's
 * one read-only EEPROM exception (I2C_READ a0 with one address byte, 16 bytes per read; no write path
 * exists: the firmware refuses every I2C write to 0xA0-0xAF and any other read form). Our full Deluxe
 * build must run (fw-load --full --yes). Read twice and compared, checked (C0/C2 header 2304 / 0206,
 * GUID at 74-7f = the unit's), then written to FILE (never over anything). --i2c-speed 100|400 sets
 * the bus speed first (else the current one). */
static int cmd_ee_dump_deluxe(devctx_t *d, const opts_t *o, const char *file)
{
    pinnacle_fx2fw_t c;
    pinnacle_fx2fw_attach(&c, &d->dev);
    pinnacle_fx2fw_probe_t p;
    /* a PROBE only (as fw-probe): no PA3 or other port change, the running image keeps its state */
    pinnacle_fx2fw_drain(&c, 20, 8);
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_probe(&c, 150, &p);
    if (e != PINNACLE_FX2FW_OK) {
        fprintf(stderr, "error: our firmware does not run on this Deluxe (%s): MarvinFpgaTool fw-load --full --yes "
                "first\n", pinnacle_fx2fw_strerror(e));
        return EXIT_DEVICE;
    }
    if (o->i2c_speed) {
        uint8_t ctl = 0;
        if ((e = pinnacle_fx2fw_i2c_speed(&c, o->i2c_speed == 400, &ctl)) != PINNACLE_FX2FW_OK) {
            fprintf(stderr, "error: I2C speed %u kHz: %s\n", o->i2c_speed, pinnacle_fx2fw_strerror(e));
            return EXIT_DEVICE;
        }
    }
    static uint8_t ee[2][PINNACLE_DELUXE_EE_SIZE];
    char why[256] = "";
    uint8_t i2ctl = 0;
    for (int pass = 0; pass < 2; pass++) {
        if (pinnacle_deluxe_ee_read_fw(&c, ee[pass], &i2ctl, why, sizeof(why)) != 0) {
            fprintf(stderr, "error: read %d: %s\n", pass + 1, why);
            return EXIT_DEVICE;
        }
        printf("Read %d: %u bytes (our firmware, I2C_READ a0, %u reads of %u bytes, I2C %s kHz)\n", pass + 1,
               PINNACLE_DELUXE_EE_SIZE, PINNACLE_DELUXE_EE_SIZE / PINNACLE_DELUXE_EE_CHUNK, PINNACLE_DELUXE_EE_CHUNK,
               (i2ctl & 1) ? "400" : "100");
    }
    if (memcmp(ee[0], ee[1], PINNACLE_DELUXE_EE_SIZE)) {
        unsigned nd = 0, first = 0;
        for (unsigned a = PINNACLE_DELUXE_EE_SIZE; a-- > 0;)
            if (ee[0][a] != ee[1][a]) {
                nd++;
                first = a;
            }
        printf("RESULT: the two reads differ in %u bytes (first at %02x): nothing written\n", nd, first);
        return EXIT_CHECK;
    }
    uint32_t gh = 0, gl = 0;
    int have = pinnacle_read_guid(&d->dev, &gh, &gl) == PINNACLE_OK;
    printf("Unit GUID (core): %s", have ? "" : "not readable (GUID not cross-checked)\n");
    if (have)
        printf("%08x%08x\n", gh, gl);
    uint8_t info[64];
    if (pinnacle_fx2fw_info(&c, info) == PINNACLE_FX2FW_OK && !memcmp(info, FX2FW_INFO_MAGIC, 4)) {
        const uint8_t *g = info + FX2FW_INFO_OFF_GUID;
        printf("INFO block GUID (stashed at the load): %02x%02x%02x%02x%02x%02x%02x%02x\n", g[0], g[1], g[2], g[3], g[4],
               g[5], g[6], g[7]);
    }
    if (pinnacle_deluxe_ee_check(ee[0], PINNACLE_DELUXE_EE_SIZE, have, gh, gl, why, sizeof(why)) != 0) {
        printf("RESULT: the dump fails the check: %s: nothing written\n", why);
        return EXIT_CHECK;
    }
    printf("Check: %02x header, VID 2304 PID 0206, GUID at 74-7f valid (74-77 == 7c-7f)%s\n", ee[0][0],
           have ? " and = the unit's" : "");
    if (ee_write_new(file, ee[0], PINNACLE_DELUXE_EE_SIZE) != 0)
        return EXIT_DEVICE;
    printf("Wrote %s (%u bytes). Keep it as docs/datasheets/fx2-eeprom/deluxe-<serial>.bin\n", file,
           PINNACLE_DELUXE_EE_SIZE);
    printf("RESULT: ok\n");
    return EXIT_OK;
}

/* ee-dump: the boot EEPROM through the vendor firmware's op 80 02 (pinnacle_bootee.h; read-only,
 * no I2C bytes built here). Two full reads must agree; the result must pass pinnacle_bootee_check
 * before FILE is written (via a temp name of its own, never over an existing file). When ee700.bin is
 * found (always needed on a 510 / 710: refused without it), read 1 first compares the vendor code op
 * 80 runs with it: 0xA0 reads are defined only with the 8051 held, so the core holds it (CPUCS = 1),
 * reads, releases it, and follows the re-enumeration that the restarted vendor firmware makes to the
 * re-opened handle in d->dev (pinnacle_bootee_read_dev with d->lock; any FPGA image is lost), where
 * f8 must answer 65 again before op 80. The Deluxe: cmd_ee_dump_deluxe. */
static int cmd_ee_dump(devctx_t *d, const opts_t *o, const char *file)
{
    uint16_t pid = d->dev.model->pid;
    if (pin_fs_exists(file)) {
        fprintf(stderr, "error: %s exists: not overwritten (give a new name)\n", file);
        return EXIT_USAGE;
    }
    if (d->dev.model->fx2_board == PINNACLE_MODEL_FX2_DELUXE)
        return cmd_ee_dump_deluxe(d, o, file);
    if (o->i2c_speed) {
        fprintf(stderr, "error: --i2c-speed only on the Deluxe (the vendor firmware sets its own)\n");
        return EXIT_USAGE;
    }
    if (!pinnacle_bootee_model_ok(pid)) {
        fprintf(stderr, "error: PID %04x (%s) has no 24LC64 boot EEPROM at 0x51: refused\n", pid, d->dev.model->name);
        return EXIT_USAGE;
    }
    /* the reference code for the op-80 check (ee700.bin) */
    pinnacle_fx2ram_image_t *ref = NULL;
    {
        char rpath[1200];
        static uint8_t rb[PINNACLE_BOOTEE_SIZE + 1];
        long n = find_eeprom_image("ee700.bin", rpath, sizeof(rpath)) == 0 ? read_whole(rpath, rb, sizeof(rb)) : -1;
        if (n == (long)PINNACLE_BOOTEE_SIZE && (ref = pinnacle_fx2ram_image_new()) != NULL &&
            pinnacle_fx2ram_parse_c2(rb, (size_t)n, PINNACLE_FX2RAM_CODE_END_LP, ref, NULL, 0) != PINNACLE_FX2RAM_OK) {
            free(ref);
            ref = NULL;
        }
        if (!ref && pinnacle_bootee_needs_code_check(pid)) {
            fprintf(stderr, "error: PID %04x has no known dump: its vendor op-80 code is checked against ee700.bin "
                    "first, which was not found (docs/datasheets/fx2-eeprom): refused\n", pid);
            return EXIT_USAGE;
        }
    }
    static uint8_t ee[2][PINNACLE_BOOTEE_SIZE];
    char why[256] = "";
    uint8_t vv = 0;
    if (ref) {
        printf("Code check: the 8051 is held (CPUCS = 1) for the 0xA0 reads and then released: the vendor firmware\n"
               "starts again and re-enumerates the unit: ANY FPGA IMAGE IS LOST (load it again).\n");
        fflush(stdout);
    }
    for (int pass = 0; pass < 2; pass++) {
        int checked = 0;
        pinnacle_fx2ram_back_t b;
        /* A 510 / 710 (no known dump) has its op-80 code checked before EVERY pass, since the core refuses
         * op 80 there without the check (round 13: pass 2 was refused); a 500 / 700 once (pass 1). */
        const pinnacle_fx2ram_image_t *pref = (pass == 0 || pinnacle_bootee_needs_code_check(pid)) ? ref : NULL;
        pinnacle_status_t st = pinnacle_bootee_read_dev(&d->dev, d->lock, pref, ee[pass], &vv,
                                                        &checked, &b, why, sizeof(why));
        if (pref && (b.waited_ms || b.reenumerated || b.back))
            printf("Re-enumeration: %s after %.2f s%s\n",
                   b.reenumerated ? (b.seen_gone ? "yes (it left USB)" : "yes (a new device)") : "none seen",
                   b.waited_ms / 1000.0, b.reopened ? ", handle re-opened" : "");
        if (st != PINNACLE_OK) {
            fprintf(stderr, "error: read %d: %s\n", pass + 1, why);
            free(ref);
            return EXIT_DEVICE;
        }
        if (pass == 0)
            printf("Vendor op-80 code (%u ranges, read with the 8051 held) %s\n", pinnacle_bootee_code_range_count,
                   checked ? "identical to ee700.bin" : "not checked (ee700.bin not found; 500 / 700 only)");
        printf("Read %d: %u bytes (vendor firmware f8 %02x, %u op-80 reads of %u bytes)\n", pass + 1,
               PINNACLE_BOOTEE_SIZE, vv, PINNACLE_BOOTEE_SIZE / PINNACLE_BOOTEE_CHUNK, PINNACLE_BOOTEE_CHUNK);
    }
    free(ref);
    if (memcmp(ee[0], ee[1], PINNACLE_BOOTEE_SIZE)) {
        unsigned nd = 0, first = 0;
        for (unsigned a = PINNACLE_BOOTEE_SIZE; a-- > 0;)
            if (ee[0][a] != ee[1][a]) {
                nd++;
                first = a;
            }
        printf("RESULT: the two reads differ in %u bytes (first at %04x): nothing written\n", nd, first);
        return EXIT_CHECK;
    }
    uint32_t gh = 0, gl = 0;
    int have = pinnacle_read_guid(&d->dev, &gh, &gl) == PINNACLE_OK;
    printf("Unit GUID: %s", have ? "" : "not readable (GUID not cross-checked)\n");
    if (have)
        printf("%08x%08x\n", gh, gl);
    if (pinnacle_bootee_check(ee[0], PINNACLE_BOOTEE_SIZE, pid, have, gh, gl, why, sizeof(why)) != 0) {
        printf("RESULT: the dump fails the check: %s: nothing written\n", why);
        return EXIT_CHECK;
    }
    printf("Check: C2, VID 2304 PID %04x, CPUCS = 0, GUID at %04x %s\n", pid, PINNACLE_BOOTEE_GUID,
           have ? "= the unit's" : "present");
    if (ee_write_new(file, ee[0], PINNACLE_BOOTEE_SIZE) != 0)
        return EXIT_DEVICE;
    printf("Wrote %s (%u bytes)\n", file, PINNACLE_BOOTEE_SIZE);
    const char *name = pinnacle_fx2ram_eeprom_name(pid);
    char ref_path[1200];
    static uint8_t known[PINNACLE_BOOTEE_SIZE + 1];
    if (name && find_eeprom_image(name, ref_path, sizeof(ref_path)) == 0) {
        long n = read_whole(ref_path, known, sizeof(known));
        int same = n == (long)PINNACLE_BOOTEE_SIZE && !memcmp(known, ee[0], PINNACLE_BOOTEE_SIZE);
        printf("Known dump %s: %s\n", ref_path, same ? "IDENTICAL" : "DIFFERS");
        if (!same) {
            printf("RESULT: written, but it differs from the known dump of this model (another unit's serial\n"
                   "and GUID differ; compare with cmp -l)\n");
            return EXIT_CHECK;
        }
    } else {
        printf("Known dump: none for PID %04x%s\n", pid, name ? " found from here" : " (510 / 710: this is the first)");
    }
    printf("RESULT: ok\n");
    return EXIT_OK;
}

static int cmd_fx2_load(devctx_t *d, const opts_t *o, const char *file)
{
    static char text[1 << 20];
    long n = read_whole(file, (uint8_t *)text, sizeof(text) - 1);
    if (n < 0) {
        fprintf(stderr, "error: cannot read %s (or larger than 1 MB)\n", file);
        return EXIT_USAGE;
    }
    pinnacle_fx2ram_t s;
    if (fx2_session(d, o, &s) != 0)
        return EXIT_DEVICE;
    pinnacle_fx2ram_image_t *img = pinnacle_fx2ram_image_new();
    if (!img)
        return EXIT_DEVICE;
    char why[200] = "";
    if (pinnacle_fx2ram_parse_ihx(text, (size_t)n, s.code_end, img, why, sizeof(why)) != PINNACLE_FX2RAM_OK) {
        fprintf(stderr, "error: %s: %s\n", file, why);
        free(img);
        return EXIT_USAGE;
    }
    uint32_t pos = 0, len, total = 0;
    uint16_t a;
    printf("Image %s: Intel HEX, %u records\n", file, img->nrecords);
    while (pinnacle_fx2ram_next_segment(img, &pos, &a, &len)) {
        printf("  segment %04x-%04x (%u bytes)\n", a, (unsigned)(a + len - 1), (unsigned)len);
        total += len;
    }
    uint8_t v = 0;
    if (pinnacle_cfg_op(&d->dev, 0xf8, 0x00, &v) == PINNACLE_OK)
        printf("Before: f8 answers %02x\n", v);
    else
        printf("Before: no f8 answer\n");
    printf("Loading %u bytes into FX2 RAM: this REPLACES the running FX2 firmware until the unit is\n"
           "replugged (RAM only; the boot EEPROM is not written).\n", (unsigned)total);
    pinnacle_fx2ram_report_t r;
    pinnacle_fx2ram_err_t e = pinnacle_fx2ram_load(&s, img, o->expect_version, &r);
    free(img);
    fx2_print_report(&r);
    if (!r.released && !s.held) {
        printf("Nothing was written (the 8051 was not held): %s\n", pinnacle_fx2ram_strerror(e));
        return EXIT_DEVICE;
    }
    if (!r.released) {
        printf("CPUCS = 0 NOT written: the 8051 stays held in reset. Replug the unit.\n");
        printf("RESULT: %s\n", pinnacle_fx2ram_strerror(e));
        return e == PINNACLE_FX2RAM_ERR_MISMATCH ? EXIT_CHECK : EXIT_DEVICE;
    }
    printf("CPUCS = 0 written: our firmware runs from 0000\n");
    if (r.version_ok)
        printf("After: f8 answers %02x\n", r.version);
    else
        printf("After: no f8 answer\n");
    printf("RESULT: %s\n", pinnacle_fx2ram_strerror(e));
    return e == PINNACLE_FX2RAM_OK ? EXIT_OK : EXIT_CHECK;
}

/* ------------------------------------------------------------------ our own FX2 firmware (fw-*) */

/* Like dev_open, but the device list is taken without the GUID probe: that probe sends vendor
 * config ops (80 03 08) which our firmware answers UNKNOWN_OP, so every open would wait for
 * pinnacle_cfg_xfer's stale-reply reads to time out. */
static int fw_dev_open(devctx_t *d, const char *want)
{
    memset(d, 0, sizeof(*d));
    pin_device_info_t devs[16];
    char err[512];
    int n = pin_devsel_list_quiet(devs, 16), idx = -1;
    if (n > 16)
        n = 16;
    if (pin_devsel_pick(devs, n, PINNACLE_OUT_DV, want, &idx, err, sizeof(err)) != 0) {
        fprintf(stderr, "error: %s\n", err);
        return -1;
    }
    pinnacle_status_t st = pinnacle_lock_acquire(devs[idx].id, &d->lock);
    if (st != PINNACLE_OK) {
        fprintf(stderr, "error: the device %s is %s\n", devs[idx].id, st == PINNACLE_ERR_BUSY ? "in use" : "not lockable");
        return -1;
    }
    if ((st = pinnacle_open_by_id(&d->dev, devs[idx].id)) != PINNACLE_OK) {
        fprintf(stderr, "error: cannot open %s: %s\n", devs[idx].id, pinnacle_strerror(st));
        pinnacle_lock_release(d->lock);
        d->lock = NULL;
        return -1;
    }
    d->open = 1;
    fprintf(stderr, "Device: %s (%s)\n", d->dev.model ? d->dev.model->name : devs[idx].name, devs[idx].id);
    return 0;
}

static const char *fw_board_name(int b)
{
    return b == PINNACLE_FX2FW_BOARD_MARVIN56 ? "500/510/700/710" : b == PINNACLE_FX2FW_BOARD_DELUXE ? "Deluxe" : "?";
}

static void fw_print_ports(const uint8_t *p)
{
    printf("Ports: IOA %02x IOD %02x OEA %02x OED %02x IOE %02x OEE %02x IOC %02x  (PRST# PD2 %s)\n", p[0], p[1],
           p[2], p[3], p[4], p[5], p[6],
           !(p[3] & 0x04) ? "not driven" : (p[1] & 0x04) ? "high = released" : "low = held");
}

static void fw_print_probe(const pinnacle_fx2fw_probe_t *p)
{
    printf("Firmware: ours (MCFW), protocol %u.%u, firmware %u.%u, %s, board %s\n", p->proto_major, p->proto_minor,
           p->fw_major, p->fw_minor, p->variant ? "full" : "minimal", fw_board_name(p->board));
    printf("  USB: %s speed, %s, configuration %u, alt %u (alt mask %02x)\n", (p->usb_flags & 1) ? "high" : "full",
           (p->usb_flags & 2) ? "configured" : "not configured", p->config, p->alt, p->alt_mask);
    printf("  features %02x, FPGA loader state %u, IFCONFIG %02x (%s MHz), I2CTL %02x (%s kHz), CPUCS %02x, REVID %02x\n",
           p->features, p->fpga_state, p->ifconfig, (p->ifconfig & 0x40) ? "48" : "30", p->i2ctl,
           (p->i2ctl & 0x01) ? "400" : "100", p->cpucs, p->revid);
    if (p->vbus >= 0)
        printf("  USB power (VBUS sense, PC6): %s\n", p->vbus ? "present" : "absent");
    if (p->power != FX2FW_PWR_NA)
        printf("  FPGA / analog power (PA1): %s\n", pinnacle_fx2fw_power_name(p->power));
}

/* The image for fw-load / fw-desc-check: --ihx FILE, else the embedded one for the unit's board. */
static pinnacle_fx2ram_image_t *fw_image(const devctx_t *d, const opts_t *o, int board, int *image_board)
{
    uint16_t code_end = board == PINNACLE_FX2FW_BOARD_DELUXE ? PINNACLE_FX2RAM_CODE_END_FX2 : PINNACLE_FX2RAM_CODE_END_LP;
    (void)d;
    pinnacle_fx2ram_image_t *img = pinnacle_fx2ram_image_new();
    if (!img)
        return NULL;
    *image_board = PINNACLE_FX2FW_BOARD_UNKNOWN;
    if (o->ihx) {
        static char text[1 << 20];
        long n = read_whole(o->ihx, (uint8_t *)text, sizeof(text) - 1);
        char why[200] = "";
        if (n < 0 || pinnacle_fx2ram_parse_ihx(text, (size_t)n, code_end, img, why, sizeof(why)) != PINNACLE_FX2RAM_OK) {
            fprintf(stderr, "error: %s: %s\n", o->ihx, n < 0 ? "cannot read" : why);
            free(img);
            return NULL;
        }
        printf("Image: %s (Intel HEX, %u records; board not checked)\n", o->ihx, img->nrecords);
        return img;
    }
    int variant = o->fw_variant < 0 ? PINNACLE_FX2FW_MINIMAL : o->fw_variant;
    const pinnacle_fx2fw_blob_t *b = pinnacle_fx2fw_embedded(board, variant);
    if (!b) {
        fprintf(stderr, "error: no embedded %s image for the %s in this build (scripts/fx2fw-embed.sh), give --ihx "
                "fx2fw/build/<board>-<variant>/fx2fw.ihx\n", variant ? "full" : "minimal", fw_board_name(board));
        free(img);
        return NULL;
    }
    if (pinnacle_fx2fw_image_from_blob(b, code_end, img) != PINNACLE_FX2FW_OK) {
        fprintf(stderr, "error: the embedded image %s does not fit this unit's RAM\n", b->name);
        free(img);
        return NULL;
    }
    *image_board = b->board;
    printf("Image: embedded %s (%u bytes)\n", b->name, (unsigned)b->len);
    return img;
}

static int fw_takeover(devctx_t *d, const opts_t *o, int compare_only)
{
    int board = pinnacle_fx2fw_board_for_model(d->dev.model), image_board;
    pinnacle_fx2ram_image_t *img = fw_image(d, o, board, &image_board);
    if (!img)
        return EXIT_USAGE;
    pinnacle_fx2ram_t ram;
    if (fx2_session(d, o, &ram) != 0) {
        free(img);
        return EXIT_DEVICE;
    }
    pinnacle_fx2fw_t c;
    pinnacle_fx2fw_host_io_t hio;
    pinnacle_fx2fw_attach(&c, &d->dev);
    pinnacle_fx2fw_host_io(&hio, &d->dev);
    pinnacle_fx2fw_takeover_opts_t to;
    pinnacle_fx2fw_takeover_defaults(&to);
    to.board = board;
    to.image_board = image_board;
    to.pid = d->dev.model ? d->dev.model->pid : 0;
    to.read_guid = !o->no_guid;
    to.want_alt = o->alt_given ? o->alt : 0;
    to.compare_only = compare_only;
    to.reload = o->reload;
    if (!compare_only)
        printf("Loading our FX2 firmware into RAM: this REPLACES the running FX2 firmware until the unit is\n"
               "replugged (RAM only; the boot EEPROM is not written).\n");
    pinnacle_fx2fw_takeover_report_t r;
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_takeover(&c, &ram, &hio, img, &to, &r);
    free(img);
    if (r.vendor_before)
        printf("Before: vendor firmware (f8 answers %02x)\n", r.vendor_version);
    else if (r.ours_other)
        printf("Before: another build of our firmware runs (firmware %u.%u, protocol %u.%u: not this host's)\n",
               r.other_fw_major, r.other_fw_minor, r.other_proto_major, r.other_proto_minor);
    else if (r.ours_before)
        printf("Before: our firmware already runs\n");
    if (r.stage >= PINNACLE_FX2FW_STAGE_GUID && to.read_guid && (r.vendor_before || r.ours_before) &&
        (r.guid_ok || r.vendor_before))
        printf("GUID: %s%02x%02x%02x%02x%02x%02x%02x%02x (S/N %s)%s\n", r.guid_ok ? "" : "(none: not stashed) ", r.guid[0],
               r.guid[1], r.guid[2], r.guid[3], r.guid[4], r.guid[5], r.guid[6], r.guid[7],
               sn_stored(r.guid, (char[48]){ 0 }, 48),
               r.guid_src == PINNACLE_FX2FW_GUID_FROM_INFO ? " (from the running firmware's info block)"
               : r.guid_src == PINNACLE_FX2FW_GUID_FROM_VENDOR ? " (from the vendor firmware)" : "");
    if (r.stage >= PINNACLE_FX2FW_STAGE_DESCRIPTORS && r.live_pid) {
        printf("Device: PID %04x, %s speed, HS bmAttributes %02x bMaxPower %02x%s\n", r.live_pid,
               r.high_speed ? "high" : "full", r.hs_attr, r.hs_power,
               r.power_unexpected ? " (not the values expected for this model: used anyway)" : "");
        printf("Descriptors: %s (%u bytes compared)\n", r.desc_ok ? "identical" : "DIFFERENT", r.desc_bytes);
    }
    int loaded = !compare_only && (!r.ours_before || to.reload);
    if (r.stage >= PINNACLE_FX2FW_STAGE_LOAD && loaded) {
        fx2_print_report(&r.load);
        printf("CPUCS = 0 %s\n", r.load.released ? "written: our firmware runs from 0000" : "NOT written");
    }
    if (r.stage >= PINNACLE_FX2FW_STAGE_RESET_STATE && !r.reenumerating && loaded)
        printf("SET_CONFIGURATION 1 + SET_INTERFACE %d: %s (%u stale EP1 replies drained)\n", to.want_alt,
               r.reset_state_ok ? "OK" : "failed", r.drained);
    if (r.probe_ok)
        fw_print_probe(&r.probe);
    if (r.msg[0])
        printf("%s\n", r.msg);
    printf("RESULT: %s\n", pinnacle_fx2fw_strerror(e));
    if (e == PINNACLE_FX2FW_OK)
        return EXIT_OK;
    return e == PINNACLE_FX2FW_ERR_DESC || e == PINNACLE_FX2FW_ERR_MODEL ? EXIT_CHECK : EXIT_DEVICE;
}

static int fw_hex_list(const char **pos, int from, int npos, uint8_t *out, int max)
{
    int n = 0;
    for (int k = from; k < npos; k++) {
        unsigned v;
        if (n >= max || parse_hex(pos[k], 0xff, &v)) {
            fprintf(stderr, "error: %s is not a hex byte (or too many)\n", pos[k]);
            return -1;
        }
        out[n++] = (uint8_t)v;
    }
    return n;
}

static int fw_result(pinnacle_fx2fw_t *c, pinnacle_fx2fw_err_t e)
{
    if (e == PINNACLE_FX2FW_OK)
        return EXIT_OK;
    if (e == PINNACLE_FX2FW_ERR_STATUS)
        printf("The firmware answered %s\n", pinnacle_fx2fw_status_name(c->last_status));
    else
        printf("error: %s\n", pinnacle_fx2fw_strerror(e));
    return e == PINNACLE_FX2FW_ERR_ARG || e == PINNACLE_FX2FW_ERR_REFUSED ? EXIT_USAGE : EXIT_DEVICE;
}

static void fw_progress(void *user, uint32_t done, uint32_t total)
{
    (void)user;
    if (done == total || (done & 0x3fff) < 62)
        fprintf(stderr, "\r  %u / %u bytes", (unsigned)done, (unsigned)total);
    if (done == total)
        fprintf(stderr, "\n");
}

static unsigned fw_design_by_name(const char *path)
{
    if (named_pinmon(path)) return 0xD;
    if (named_prefix(path, "pciprobe")) return 0xE;
    if (named_prefix(path, "aplay")) return 0x3;
    if (named_prefix(path, "acap")) return 0x2;
    if (named_prefix(path, "araw")) return 0x4;
    if (named_prefix(path, "dvout")) return FW_DV_OUT_DESIGN;   /* before "dv" (round 13) */
    if (named_prefix(path, "dv")) return 0x1;
    return 0;
}

/* The IFCLK selector (and PRST# release) our firmware loads an image with: a listed image by its
 * manifest entry, an unlisted development image by its name or its .lint's drive-table entry (30 MHz
 * if either says so: pinnacle_fx2fw_dev_image_clock). drive (48 bytes) gets the .lint's drive= ("" if
 * none). */
static int image_clock_of(const char *path, unsigned design, const pin_image_entry_t *listed, int *release,
                          char *drive)
{
    drive[0] = 0;
    if (listed)
        return pinnacle_fx2fw_image_clock(listed, design, release);
    pin_fpkt_lint_t lt;
    if (pin_fpkt_lint_read(path, &lt) == PIN_FPKT_LINT_OK)
        snprintf(drive, 48, "%s", lt.drive);
    return pinnacle_fx2fw_dev_image_clock(path, drive[0] ? drive : NULL, design, release);
}

static int fw_fpga_load(devctx_t *d, pinnacle_fx2fw_t *c, opts_t *o)
{
    static uint8_t rbf[1 << 20];
    long n = read_whole(o->image, rbf, sizeof(rbf));
    if (n <= 0) {
        fprintf(stderr, "error: cannot read %s (or larger than 1 MB)\n", o->image);
        return EXIT_USAGE;
    }
    (void)d;
    unsigned design = o->design;
    /* IFCLK / PRST# per IMAGE from its manifest entry (core: pinnacle_fx2fw_image_clock) */
    const pin_image_entry_t *listed = NULL;
    char why[600];
    if (pin_image_verify("bitstream", design, rbf, (size_t)n, &listed, why, sizeof(why)) != PIN_IMAGE_OK)
        listed = NULL;
    /* an unlisted development image (--dev-image; identity and lint were checked in fw_args): its
     * IFCLK from its name or its .lint's drive-table entry, 30 MHz if either says so (core:
     * pinnacle_fx2fw_dev_image_clock), never 48 MHz by a name accident */
    char dbuf[48];
    int release = 0, sel = image_clock_of(o->image, design, listed, &release, dbuf);
    const char *drive = dbuf[0] ? dbuf : NULL;
    printf("%s %s: IFCLK %s MHz, PRST# %s after the load%s%s%s\n", listed ? "Image" : "Development image",
           listed ? listed->name : pin_image_design_name(design), (sel & FX2FW_IFCLK_48MHZ) ? "48" : "30",
           release ? "released" : "held", listed ? "" : " (by its name / .lint drive=", listed ? "" : drive ? drive : "-",
           listed ? "" : ")");
    pinnacle_fx2fw_fpga_t st;
    pinnacle_fx2fw_err_t e = listed || !o->dev_image
        ? pinnacle_fx2fw_load_image(c, design, o->dev_image, rbf, (uint32_t)n, o->use_ep2,
                                    (uint16_t)(o->have_pulse ? o->pulse : 50),
                                    (uint16_t)(o->have_clocks ? o->clocks : 300), fw_progress, NULL, &st)
        : pinnacle_fx2fw_load_dev_image(c, design, o->image, drive, rbf, (uint32_t)n, o->use_ep2,
                                        (uint16_t)(o->have_pulse ? o->pulse : 50),
                                        (uint16_t)(o->have_clocks ? o->clocks : 300), fw_progress, NULL, &st);
    printf("FPGA: state %u, nSTATUS %u, CONF_DONE %u, overrun %u, remaining %u, shifted %u\n", st.state, st.nstatus,
           st.conf_done, st.overrun, (unsigned)st.remaining, (unsigned)st.shifted);
    printf("RESULT: %s\n", e == PINNACLE_FX2FW_OK ? "OK" : e == PINNACLE_FX2FW_ERR_STATUS ?
           pinnacle_fx2fw_status_name(c->last_status) : pinnacle_fx2fw_strerror(e));
    return e == PINNACLE_FX2FW_OK ? EXIT_OK : EXIT_DEVICE;
}

/* ------------------------------------------------------------------ the running image (owner 2026-12-19)
 *
 * A diagnostic fw-script read aplay registers from the dvout image left loaded by an earlier DV test, and
 * nothing said so. Every command that talks to the registers of a specific design checks what runs first
 * (registers 00-01, one I2C read; CONF_DONE) and refuses with what runs, what it needs and how to load it,
 * or loads the shipped image itself where it has an obvious one (fw-dv-capture: dv). --any-design skips the
 * checks (generic register access). Messages: pin_image_running_check / pin_image_design_text. */

static void opts_default(opts_t *o);

/* the last f0 check of this invocation / script; a line that can change the image clears it */
static struct {
    unsigned expect;          /* fw-script `expect-design NAME` (0: none) */
    int checked;              /* the f0 gate passed for checked_want since the last image change */
    unsigned checked_want;
} G_img;

/* CONF_DONE and registers 00-01 at I2C 0xf0: PIN_RUNNING_*; why gets the reason, *design (may be NULL) the
 * running design id (0: none of ours). A read that fails while PA3 is high (every open raises it) is
 * retried with PA3 low, and PA3 is raised again. */
static int fw_running(pinnacle_fx2fw_t *c, unsigned want, unsigned *design, char *why, size_t cap)
{
    pinnacle_fx2fw_fpga_t st;
    int conf = pinnacle_fx2fw_fpga_status(c, &st) == PINNACLE_FX2FW_OK ? (st.conf_done ? 1 : 0) : -1;
    uint8_t id[2] = { 0, 0 };
    int rd = 0;
    if (conf != 0) {
        rd = pinnacle_fx2fw_i2c_read(c, PINNACLE_FPKT_I2C, (const uint8_t[]){ 0 }, 1, id, 2) == PINNACLE_FX2FW_OK;
        uint8_t p[7];
        if (!rd && pinnacle_fx2fw_port_read(c, p) == PINNACLE_FX2FW_OK && (p[2] & 0x08) && (p[0] & 0x08) &&
            pinnacle_fx2fw_line(c, FX2FW_LINE_FPGA_BLK, FX2FW_LEVEL_LOW, NULL) == PINNACLE_FX2FW_OK) {
            rd = pinnacle_fx2fw_i2c_read(c, PINNACLE_FPKT_I2C, (const uint8_t[]){ 0 }, 1, id, 2) == PINNACLE_FX2FW_OK;
            pinnacle_fx2fw_line(c, FX2FW_LINE_FPGA_BLK, FX2FW_LEVEL_HIGH, NULL);
        }
    }
    if (design)
        *design = rd && id[0] == PIN_FPKT_MAGIC ? id[1] : 0;
    return pin_image_running_check(conf, rd, id, want, why, cap);
}

/* The refusal: "error: CMD refused: WHY: load it with fw-fpga-load FILE[EXTRA] (--any-design skips this
 * check)". want 0: any image of ours. Returns the exit code (no answer: EXIT_DEVICE, else EXIT_CHECK). */
static int fw_refuse(const char *cmd, int r, const char *why, unsigned want, const char *extra)
{
    const pin_image_entry_t *e = want ? pin_image_design_default(want) : NULL;
    printf("error: %s refused: %s: ", cmd, why);
    if (e)
        printf("load it with fw-fpga-load %s%s", e->file, extra ? extra : "");
    else
        printf("load an image of ours first (fw-fpga-load IMAGE.rbf)%s", extra ? extra : "");
    printf(" (--any-design skips this check)\n");
    return r == PIN_RUNNING_NO_ANSWER ? EXIT_DEVICE : EXIT_CHECK;
}

/* fw-i2c-rd / -wr at f0: an image of ours must run, of the design --expect-design or the script's
 * expect-design names. Checked once until a line changes the image. 0 to go on, else the exit code. */
static int fw_f0_gate(pinnacle_fx2fw_t *c, const opts_t *o, const char *cmd)
{
    if (o->any_design)
        return 0;
    unsigned want = o->expect_design ? o->expect_design : G_img.expect;
    if (G_img.checked && G_img.checked_want == want)
        return 0;
    char why[240], t[48];
    unsigned run = 0;
    int r = fw_running(c, want, &run, why, sizeof(why));
    if (r != PIN_RUNNING_OK)
        return fw_refuse(cmd, r, why, want, NULL);
    pin_image_design_text(run, t, sizeof(t));
    printf("(image at f0: %s%s)\n", t, want ? ", as expected" : "");
    G_img.checked = 1;
    G_img.checked_want = want;
    return 0;
}

/* The shipped image of a design: its manifest path from the current directory, then firmware/ and the
 * source tree of a development build (pinnacle_mode_find_file). 0 and the path, or -1. */
static int fw_shipped_path(const pin_image_entry_t *e, char *out, size_t cap)
{
    FILE *f = fopen(e->file, "rb");
    if (f) {
        fclose(f);
        snprintf(out, cap, "%s", e->file);
        return 0;
    }
    const char *dirs[] = { "firmware" };
#ifdef PIN_SOURCE_DIR
    const char *src = PIN_SOURCE_DIR;
#else
    const char *src = NULL;
#endif
    return pinnacle_mode_find_file(e, dirs, 1, src, out, cap);
}

/* Loads the shipped image of design because another one runs (why): says so, applies the load gates
 * (manifest identity, .lint, the PCI pad gate for dv / dvout) and fw_fpga_load. The exit code. */
static int fw_autoload(devctx_t *d, pinnacle_fx2fw_t *c, unsigned design, const char *cmd, int r, const char *why)
{
    const pin_image_entry_t *e = pin_image_design_default(design);
    static char path[1024];
    if (!e || fw_shipped_path(e, path, sizeof(path)) != 0)
        return fw_refuse(cmd, r, why, design, ", or pass IMAGE.rbf (the shipped image was not found here)");
    printf("%s: %s: loading the shipped %s image %s\n", cmd, why, e->name, path);
    opts_t o;
    opts_default(&o);
    o.image = path;
    o.design = design;
    if (image_identity(&o) != 0 || lint_report(&o, 0) != 0 ||
        ((design == PIN_FPKT_DESIGN_DV || design == FW_DV_OUT_DESIGN) && dv_lint_ok(path) != 0))
        return EXIT_USAGE;
    G_img.checked = 0;
    return fw_fpga_load(d, c, &o);
}

/* LINE names / numbers 0-4. Line 5 (aux, PA1) is gone since firmware 0.3 / protocol 1.2: PA1 is
 * the FPGA / analog power enable (fw-power), the firmware answers it BAD_ARG; refused here before
 * anything is sent. */
static int fw_line_id(const char *s, unsigned *v)
{
    static const char *names[] = { "saa-ce", "enc-rst", "prst", "codec-rst", "fpga-blk" };
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (!strcmp(s, names[i])) {
            *v = i;
            return 0;
        }
    if (parse_hex(s, FX2FW_LINE_COUNT - 1, v) != 0 || *v == FX2FW_LINE_AUX)
        return -1;
    return 0;
}

/* ------------------------------------------------------------------ aplay interlocks (pin_aplay_guard_*) */

/* Which image runs decides whether the interlocks apply, so the readbacks go through this context:
 * read lazily (only when a guard needs a readback) and once. Vendor firmware: config ops (op 06,
 * I2C via pinnacle_i2c_read); ours: the EP1 I2C ops. */
typedef struct {
    devctx_t *d;
    pinnacle_fx2fw_t *c;       /* NULL: the vendor firmware */
    int state;                 /* 0 not checked yet, 1 aplay, 2 not aplay (or its reg 20 is held clear), -1 unknown */
    const char *note;          /* why state 2 / -1, for the message */
} aplay_ctx_t;

static int ap_i2c_rd(aplay_ctx_t *a, uint8_t addr, uint8_t reg, uint8_t *v)
{
    if (a->c)
        return pinnacle_fx2fw_i2c_read(a->c, addr, &reg, 1, v, 1) == PINNACLE_FX2FW_OK ? 0 : -1;
    return pinnacle_i2c_read(&a->d->dev, addr, reg, v) == PINNACLE_OK ? 0 : -1;
}

static int ap_state(aplay_ctx_t *a)
{
    if (a->state)
        return a->state;
    uint8_t magic = 0, design = 0;
    if (!a->c) {
        /* vendor firmware: no design, or one that does not answer as ours at 0xf0, is not aplay
         * (as pinnacle_fpkt_quiesce decides it) */
        uint8_t up = 0;
        if (pinnacle_cfg_op(&a->d->dev, 0x06, 0x00, &up) != PINNACLE_OK) {
            a->note = "op 06 (is a design running?) failed";
            return a->state = -1;
        }
        if (up != 0x01 || ap_i2c_rd(a, PINNACLE_FPKT_I2C, PIN_FPKT_REG_MAGIC, &magic) != 0 || magic != PIN_FPKT_MAGIC) {
            a->note = "no own image runs";
            return a->state = 2;
        }
        if (ap_i2c_rd(a, PINNACLE_FPKT_I2C, PIN_FPKT_REG_DESIGN, &design) != 0) {
            a->note = "the image's design register could not be read";
            return a->state = -1;
        }
    } else {
        pinnacle_fx2fw_fpga_t st;
        if (pinnacle_fx2fw_fpga_status(a->c, &st) != PINNACLE_FX2FW_OK) {
            a->note = "the FPGA status could not be read";
            return a->state = -1;
        }
        if (!st.conf_done) {
            a->note = "no FPGA image is loaded";
            return a->state = 2;
        }
        if (ap_i2c_rd(a, PINNACLE_FPKT_I2C, PIN_FPKT_REG_MAGIC, &magic) != 0 ||
            ap_i2c_rd(a, PINNACLE_FPKT_I2C, PIN_FPKT_REG_DESIGN, &design) != 0) {
            /* PA3 high holds the FPGA's I2C block in reset (no answer at 0xf0), and aplay clears
             * reg 20 b0/b1/b4 (RUN, PIXOE, AC-link) while PA3 is high: nothing to interlock. With
             * PA3 low an image that does not answer cannot be checked: refuse. */
            uint8_t p[7];
            if (pinnacle_fx2fw_port_read(a->c, p) == PINNACLE_FX2FW_OK && (p[2] & 0x08) && (p[0] & 0x08)) {
                a->note = "PA3 is high: aplay holds reg 20 RUN / PIXOE / AC-link clear";
                return a->state = 2;
            }
            a->note = "an FPGA image is loaded but does not answer at I2C 0xf0 with PA3 low";
            return a->state = -1;
        }
        if (magic != PIN_FPKT_MAGIC) {
            a->note = "the loaded image is not one of ours";
            return a->state = 2;
        }
    }
    if (design != PIN_FPKT_DESIGN_APLAY) {
        a->note = "the loaded image is not aplay";
        return a->state = 2;
    }
    return a->state = 1;
}

/* pin_aplay_guard_io_t callbacks: the register as it bears on the interlock; 0 when aplay is not
 * running (nothing shares the pixel bus or the AC-link then), -1 when that cannot be told. */
static int ap_read_saa11(void *user, uint8_t *v)
{
    aplay_ctx_t *a = user;
    int st = ap_state(a);
    if (st < 0)
        return -1;
    if (st != 1) {
        *v = 0;
        return 0;
    }
    return ap_i2c_rd(a, 0x4a, PIN_APLAY_SAA_REG_OUTCTL, v);
}

static int ap_read_ctrl20(void *user, uint8_t *v)
{
    aplay_ctx_t *a = user;
    int st = ap_state(a);
    if (st < 0)
        return -1;
    if (st != 1) {
        *v = 0;
        return 0;
    }
    if (!a->c && a->d->f.dev)
        return pinnacle_fpkt_read(&a->d->f, PIN_APLAY_REG_CTRL, v, 1) == PINNACLE_OK ? 0 : -1;
    return ap_i2c_rd(a, PINNACLE_FPKT_I2C, PIN_APLAY_REG_CTRL, v);
}

/* kind 0: FPGA write (reg, data), 1: SAA7113 write (sub, data), 2: codec reset line. Returns 0 to
 * go on; prints the reason and returns -1 when refused. */
static int aplay_guard(aplay_ctx_t *a, int kind, uint8_t reg, const uint8_t *b, unsigned n)
{
    pin_aplay_guard_io_t io = { ap_read_saa11, ap_read_ctrl20, a };
    char why[400];
    int r = kind == 0 ? pin_aplay_guard_fpga_write(reg, b, n, &io, why, sizeof(why))
          : kind == 1 ? pin_aplay_guard_saa_write(reg, b, n, &io, why, sizeof(why))
          : pin_aplay_guard_codec_reset(&io, why, sizeof(why));
    if (r == PIN_APLAY_GUARD_OK) {
        if (a->state)
            pin_logf(PIN_LOG_DEBUG, "aplay interlock: checked (%s)\n", a->state == 1 ? "aplay runs" : a->note);
        return 0;
    }
    fprintf(stderr, "error: refused: %s%s%s%s\n", why, a->state < 0 && a->note ? " (" : "",
            a->state < 0 && a->note ? a->note : "", a->state < 0 && a->note ? ")" : "");
    return -1;
}

/* fw-power argument: up / down / status / cycle (no device needed). -1 = unknown. */
static int fw_power_arg(const char *a)
{
    return !strcmp(a, "up") ? 1 : !strcmp(a, "down") ? 0 : !strcmp(a, "status") ? 2 : !strcmp(a, "cycle") ? 3 : -1;
}

static void fw_print_power(const pinnacle_fx2fw_power_t *ps)
{
    printf("Power: %s (PA1 %s, IOA %02x OEA %02x IOD %02x OED %02x)\n", pinnacle_fx2fw_power_name(ps->state),
           !(ps->oea & 0x02) ? "not driven" : (ps->ioa & 0x02) ? "high = off" : "low = on", ps->ioa, ps->oea,
           ps->iod, ps->oed);
}

/* ------------------------------------------------------------------ fw-aplay-out */

/* aplay OUT stream test (aplay-image.md sections 3 and 7): our firmware in alt 2 (EP 0x02 / 0x06 bulk
 * OUT), PA3 low, the aplay image loaded. --fill pad: pad records only (the SLRD sweep: every byte goes
 * through the parser, nothing is played); --fill lines: one line record per timeline line with a
 * generated picture (luma ramp, a moving white bar, a coloured top band) and a 1 kHz tone, RUN set
 * (plus --ctrl bits, e.g. 02 PIXOE, 10 AC-link: the interlocks apply). Status polled every 200 ms
 * (16-bit counters extended on the host); at the end the FPGA's OUT packet count is compared with
 * the packets the host had accepted. */
#define AO_MAXQ 64
#define AO_MAXX 32
typedef struct ao_s ao_t;
typedef struct {
    ao_t *a;
    struct libusb_transfer *t;
    int e;
    uint8_t *buf;
    int parked;                 /* completed while no chunk was ready: the producer resubmits it */
} ao_x_t;
/* Threads (owner 2026-12-19, "the USB thread is only for USB"): the event thread only handles libusb
 * events; ao_cb (on it) takes a ready chunk from q and resubmits, or parks the transfer. The main
 * thread generates the records (ao_fill), resubmits parked transfers, polls the status and prints.
 * mu guards q, the transfers' state and the counters. */
struct ao_s {
    pin_aplay_writer_t w;
    size_t chunk;
    pthread_mutex_t mu;
    uint8_t *q[2][AO_MAXQ];
    unsigned qh[2], qn[2];
    ao_x_t x[2][AO_MAXX];
    unsigned nx, inflight;
    int lines, stop, err, single;
    uint64_t host_empty;        /* completions that found no chunk ready (the producer fell behind) */
    int xerr_status, xerr_actual, xerr_len, xerr_ep;   /* the first failed transfer, printed by main */
    int ev_rc;                  /* libusb_handle_events*'s error that ended the event thread (0 none) */
    pthread_t ev;
    int ev_running;
    volatile int ev_stop;
    libusb_context *ctx;
    uint32_t tl, recs;
    pin_aplay_window_t win;
    uint64_t sent[2];
    uint8_t pad[4096];
    uint8_t pix[PIN_APLAY_LINE_BYTES];
};

static void ao_on_chunk(void *user, int ep, const uint8_t *data, size_t len)
{
    ao_t *a = user;
    int e = ep == PIN_APLAY_EP_B;
    uint8_t *b = malloc(len);
    pthread_mutex_lock(&a->mu);
    if (!b || a->qn[e] >= AO_MAXQ) {
        a->err = 1;
        pthread_mutex_unlock(&a->mu);
        free(b);
        return;
    }
    memcpy(b, data, len);
    a->q[e][(a->qh[e] + a->qn[e]++) % AO_MAXQ] = b;
    pthread_mutex_unlock(&a->mu);
}

static void ao_line(ao_t *a)
{
    uint32_t tl = a->tl++, lpf = pin_aplay_lpf(0), frame = tl / lpf, line = tl % lpf + 1;
    unsigned n = pin_aplay_line_samples(0, tl);
    uint64_t s0 = pin_aplay_sample_index(0, tl);
    int16_t lr[16];
    for (unsigned k = 0; k < n; k++) {      /* 1 kHz square-ish sine, -12 dBFS: 48 samples per period */
        uint64_t s = s0 + k;
        static const int16_t sine[48] = {
            0, 1069, 2120, 3135, 4096, 4987, 5793, 6500, 7094, 7568, 7913, 8122, 8192, 8122, 7913, 7568,
            7094, 6500, 5793, 4987, 4096, 3135, 2120, 1069, 0, -1069, -2120, -3135, -4096, -4987, -5793,
            -6500, -7094, -7568, -7913, -8122, -8192, -8122, -7913, -7568, -7094, -6500, -5793, -4987,
            -4096, -3135, -2120, -1069 };
        lr[2 * k] = lr[2 * k + 1] = sine[s % 48];
    }
    int field = -1;
    for (int f = 0; f < 2; f++)
        if (line >= a->win.first[f] && line <= a->win.last[f])
            field = f;
    size_t np = 0;
    if (field >= 0) {
        unsigned row = line - a->win.first[field];      /* 0.. ~287 */
        unsigned bar = (frame * 6) % 720;
        for (unsigned x = 0; x < 720; x++) {
            uint8_t y = (uint8_t)(16 + x * 219 / 719);
            if (x >= bar && x < bar + 24)
                y = 235;
            uint8_t cb = 128, cr = 128;
            if (row < 48) { cb = 90; cr = 240; y = 81; }        /* red band */
            else if (row >= 240) { cb = 240; cr = 110; y = 41; } /* blue band */
            if (x & 1) a->pix[2 * x] = cr; else a->pix[2 * x] = cb;
            a->pix[2 * x + 1] = y;
        }
        np = PIN_APLAY_LINE_BYTES;
    }
    if (pin_aplay_add_line(&a->w, tl, lr, n, np ? a->pix : NULL, np) != 0)
        a->err = 1;
}

/* main thread: records generated until both queues hold AO_MAXQ - 4 chunks (a line or a pad record
 * makes at most one chunk, so the queue never overflows) */
static void ao_fill(ao_t *a)
{
    for (;;) {
        pthread_mutex_lock(&a->mu);
        int full = a->err || (a->qn[0] >= AO_MAXQ - 4 && (a->single || a->qn[1] >= AO_MAXQ - 4));
        pthread_mutex_unlock(&a->mu);
        if (full)
            return;
        if (a->lines)
            ao_line(a);
        else if (pin_aplay_add_raw(&a->w, PIN_APLAY_TAG_PAD, a->pad, 600 + (a->recs++ * 397u) % 3400u) != 0)
            a->err = 1;
    }
}

/* a ready chunk for endpoint e, or NULL (mu held) */
static uint8_t *ao_take(ao_t *a, int e)
{
    if (!a->qn[e])
        return NULL;
    uint8_t *b = a->q[e][a->qh[e]];
    a->qh[e] = (a->qh[e] + 1) % AO_MAXQ;
    a->qn[e]--;
    return b;
}

/* submits x with a ready chunk (mu held); 1 submitted, 0 parked (none ready), -1 failed */
static int ao_submit(ao_t *a, ao_x_t *x)
{
    if (!(x->buf = ao_take(a, x->e))) {
        x->parked = 1;
        return 0;
    }
    x->parked = 0;
    x->t->buffer = x->buf;
    if (libusb_submit_transfer(x->t) != 0) {
        a->err = 2;
        return -1;
    }
    a->inflight++;
    return 1;
}

/* the event thread: bookkeeping only, no printing, no generating */
static void LIBUSB_CALL ao_cb(struct libusb_transfer *t)
{
    ao_x_t *x = t->user_data;
    ao_t *a = x->a;
    pthread_mutex_lock(&a->mu);
    a->inflight--;
    free(x->buf);
    x->buf = NULL;
    if (t->status != LIBUSB_TRANSFER_COMPLETED || t->actual_length != t->length) {
        if (!a->stop && !a->xerr_len) {
            a->xerr_status = t->status;
            a->xerr_actual = t->actual_length;
            a->xerr_len = t->length;
            a->xerr_ep = t->endpoint;
        }
        a->err = 2;
        a->sent[x->e] += (uint64_t)t->actual_length;
        pthread_mutex_unlock(&a->mu);
        return;
    }
    a->sent[x->e] += (uint64_t)t->length;
    if (!a->stop && !a->err && ao_submit(a, x) == 0)
        a->host_empty++;
    pthread_mutex_unlock(&a->mu);
}

static unsigned ao_inflight(ao_t *a)
{
    pthread_mutex_lock(&a->mu);
    unsigned n = a->inflight;
    pthread_mutex_unlock(&a->mu);
    return n;
}

static void *ao_events(void *arg)
{
    ao_t *a = arg;
    pin_thread_boost_t b;
    pin_thread_boost(&b);
    while (!a->ev_stop) {
        struct timeval tv = { 0, 20000 };
        int rc = libusb_handle_events_timeout_completed(a->ctx, &tv, NULL);
        if (!pinnacle_usb_events_failed(rc, NULL))
            continue;
        /* nothing completes any more: the main loop stops on err, main prints ev_rc */
        pthread_mutex_lock(&a->mu);
        a->ev_rc = rc;
        a->err = 2;
        pthread_mutex_unlock(&a->mu);
        break;
    }
    pin_thread_unboost(&b);
    return NULL;
}

static int ao_rd(pinnacle_fx2fw_t *c, uint8_t reg, uint8_t *v, int n)
{
    return pinnacle_fx2fw_i2c_read(c, PINNACLE_FPKT_I2C, &reg, 1, v, n) == PINNACLE_FX2FW_OK ? 0 : -1;
}

static int ao_wr(pinnacle_fx2fw_t *c, uint8_t reg, uint8_t v)
{
    uint8_t b[2] = { reg, v };
    int acked = 0;
    return pinnacle_fx2fw_i2c_write(c, PINNACLE_FPKT_I2C, b, 2, &acked) == PINNACLE_FX2FW_OK && acked == 2 ? 0 : -1;
}

typedef struct {
    uint64_t pk, played, under, early, late, aempty, afill;
    uint16_t l_pk, l_played, l_under, l_early, l_late, l_aempty, l_afill;
    int have;
} ao_ext_t;

static void ao_ext1(uint64_t *tot, uint16_t *last, uint32_t raw, int have)
{
    uint16_t r = (uint16_t)raw;
    if (have) *tot += (uint16_t)(r - *last);
    else *tot = r;
    *last = r;
}

static int ao_status(pinnacle_fx2fw_t *c, ao_ext_t *x, pin_aplay_status_t *st)
{
    uint8_t blk[PIN_APLAY_STATUS_BYTES];
    if (ao_wr(c, PIN_APLAY_REG_CMD, PIN_APLAY_CMD_LATCH) || ao_rd(c, PIN_APLAY_REG_STATUS, blk, sizeof(blk)) ||
        pin_aplay_status_decode(st, blk, sizeof(blk)))
        return -1;
    ao_ext1(&x->pk, &x->l_pk, st->out_packets, x->have);
    ao_ext1(&x->played, &x->l_played, st->lines_played, x->have);
    ao_ext1(&x->under, &x->l_under, st->lines_underrun, x->have);
    ao_ext1(&x->early, &x->l_early, st->lines_early, x->have);
    ao_ext1(&x->late, &x->l_late, st->lines_late, x->have);
    ao_ext1(&x->aempty, &x->l_aempty, st->audio_empty, x->have);
    ao_ext1(&x->afill, &x->l_afill, st->audio_filled, x->have);
    x->have = 1;
    return 0;
}

static double ao_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int fw_aplay_out(devctx_t *d, pinnacle_fx2fw_t *c, aplay_ctx_t *ap, const opts_t *o)
{
    uint8_t r29 = 0;
    if (!o->any_design) {
        /* not auto-loaded: a load resets the player's set-up (SAA7113, encoder, codec, source) */
        char why[240];
        int r = fw_running(c, PIN_FPKT_DESIGN_APLAY, NULL, why, sizeof(why));
        if (r != PIN_RUNNING_OK)
            return fw_refuse("fw-aplay-out", r, why, PIN_FPKT_DESIGN_APLAY,
                             ", then set the player up (round13-lib.sh r13_playout_config) and run it with --pa3-low");
    }
    int lines = o->fill && !strcmp(o->fill, "lines");
    uint8_t ctrl = (uint8_t)(o->ctrl & ~PIN_APLAY_CTRL_RUN) | (lines ? PIN_APLAY_CTRL_RUN : 0);
    if (lines && aplay_guard(ap, 0, PIN_APLAY_REG_CTRL, &ctrl, 1) != 0)
        return EXIT_CHECK;
    ao_t *a = calloc(1, sizeof(*a));
    if (!a) return EXIT_DEVICE;
    pthread_mutex_init(&a->mu, NULL);
    a->ctx = d->dev.usb_ctx;
    a->lines = lines;
    a->single = o->ep2_only;
    a->win = pin_aplay_default_window(0);
    pin_aplay_config_t cfg;
    pin_aplay_config_default(&cfg);
    cfg.single_ep = o->ep2_only;
    cfg.vcode = !o->raw_video;
    cfg.on_chunk = ao_on_chunk;
    cfg.user = a;
    if (pin_aplay_init(&a->w, &cfg) != 0) { free(a); return EXIT_DEVICE; }
    a->chunk = (size_t)PIN_APLAY_DEF_CHUNK * PIN_APLAY_PACKET;
    a->nx = o->transfers > AO_MAXX ? AO_MAXX : o->transfers;
    int code = EXIT_OK;
    if (ao_wr(c, 0x04, 0) || ao_wr(c, PIN_APLAY_REG_CTRL, 0) ||
        ao_wr(c, PIN_APLAY_REG_FX2OUT, o->ep2_only ? PIN_APLAY_FX2OUT_EP2ONLY : 0) ||
        ao_wr(c, PIN_APLAY_REG_CHUNK, PIN_APLAY_DEF_CHUNK - 1) || ao_wr(c, PIN_APLAY_REG_CMD, PIN_APLAY_CMD_RESET) ||
        (lines && ao_wr(c, PIN_APLAY_REG_SRC, 0x00)) || ao_rd(c, PIN_APLAY_REG_AC_STAT, &r29, 1)) {
        printf("error: register set-up failed\n");
        code = EXIT_DEVICE;
        goto out;
    }
    printf("aplay: %s stream, %s, reg 29 = %02x (SLRD PLL %s), reg 20 = %02x\n", lines ? "line" : "pad-only",
           o->ep2_only ? "EP 0x02 only" : "EP 0x02 + 0x06", r29, (r29 & 0x08) ? "locked" : "NOT locked", ctrl);
    if (lines && ao_wr(c, PIN_APLAY_REG_CTRL, ctrl)) { code = EXIT_DEVICE; goto out; }
    if (ao_wr(c, 0x04, 0x01)) { code = EXIT_DEVICE; goto out; }
    /* the records first, then the event thread, then the transfers (each with a ready chunk) */
    ao_fill(a);
    a->ev_stop = 0;
    if (pin_thread_create_masked(&a->ev, ao_events, a) != 0) { code = EXIT_DEVICE; goto out; }
    a->ev_running = 1;
    pthread_mutex_lock(&a->mu);
    for (unsigned k = 0; k < a->nx && !a->err; k++)
        for (int e = 0; e < (a->single ? 1 : 2); e++) {
            ao_x_t *x = &a->x[e][k];
            x->a = a;
            x->e = e;
            x->t = libusb_alloc_transfer(0);
            if (!x->t) { a->err = 1; break; }
            libusb_fill_bulk_transfer(x->t, d->dev.handle, e ? PIN_APLAY_EP_B : PIN_APLAY_EP_A, NULL,
                                      (int)a->chunk, ao_cb, x, 2000);
            if (ao_submit(a, x) == 0) { a->err = 1; break; }   /* ao_fill made more than nx chunks */
        }
    pthread_mutex_unlock(&a->mu);
    ao_ext_t ex;
    memset(&ex, 0, sizeof(ex));
    pin_aplay_status_t st;
    memset(&st, 0, sizeof(st));
    double t0 = ao_now(), tpoll = t0, tprint = t0 + 1, secs = o->secs > 0 ? o->secs : 10;
    uint64_t lastsent = 0;
    int ferr = 0;
    uint64_t empty_l = 0;
    while (!g_stop && !a->err && ao_now() - t0 < secs) {
        ao_fill(a);
        pthread_mutex_lock(&a->mu);   /* transfers parked for want of a chunk go out again */
        for (unsigned k = 0; k < a->nx && !a->err; k++)
            for (int e = 0; e < (a->single ? 1 : 2); e++)
                if (a->x[e][k].parked)
                    ao_submit(a, &a->x[e][k]);
        pthread_mutex_unlock(&a->mu);
        struct timespec ms2 = { 0, 2000000 };
        nanosleep(&ms2, NULL);
        double now = ao_now();
        if (now >= tpoll + 0.2) {
            tpoll = now;
            if (ao_status(c, &ex, &st) == 0 && st.framing_error)
                ferr = 1;
        }
        if (now >= tprint) {
            tprint += 1;
            uint64_t s = a->sent[0] + a->sent[1];
            uint64_t he = a->host_empty;
            printf("%5.1f s  host %6.2f MB/s, %8llu pk, empty %llu | FPGA %8llu pk, flags %02x%s, TL %u played %llu under %llu early %llu late %llu, aud empty %llu fill %llu fifo %u\n",
                   now - t0, (s - lastsent) / 1e6, (unsigned long long)(s / 512),
                   (unsigned long long)(he - empty_l), (unsigned long long)ex.pk,
                   st.flags, st.framing_error ? " FRAMING" : "", (unsigned)st.tl, (unsigned long long)ex.played,
                   (unsigned long long)ex.under, (unsigned long long)ex.early, (unsigned long long)ex.late,
                   (unsigned long long)ex.aempty, (unsigned long long)ex.afill, st.audio_fifo);
            fflush(stdout);
            lastsent = s;
            empty_l = he;
        }
    }
    pthread_mutex_lock(&a->mu);
    a->stop = 1;
    pthread_mutex_unlock(&a->mu);
    double tw = ao_now();
    struct timespec ms5 = { 0, 5000000 };
    while (a->ev_running && ao_inflight(a) && ao_now() - tw < 3)
        nanosleep(&ms5, NULL);
    int stuck = ao_inflight(a) != 0;
    if (stuck) {
        pthread_mutex_lock(&a->mu);
        for (int e = 0; e < 2; e++)
            for (unsigned k = 0; k < a->nx; k++)
                if (a->x[e][k].buf && a->x[e][k].t)
                    libusb_cancel_transfer(a->x[e][k].t);
        pthread_mutex_unlock(&a->mu);
        tw = ao_now();
        while (a->ev_running && ao_inflight(a) && ao_now() - tw < 2)
            nanosleep(&ms5, NULL);
        stuck = ao_inflight(a) != 0;
    }
    if (a->ev_running) {
        a->ev_stop = 1;
        pthread_join(a->ev, NULL);
        a->ev_running = 0;
    }
    if (a->ev_rc)
        fprintf(stderr, "USB event handling failed: %s (%d): the event thread stopped\n", libusb_error_name(a->ev_rc),
                a->ev_rc);
    if (a->xerr_len)
        fprintf(stderr, "EP %02x: transfer %s (%d of %d bytes)\n", a->xerr_ep,
                a->xerr_status == LIBUSB_TRANSFER_TIMED_OUT ? "timed out" : "failed", a->xerr_actual, a->xerr_len);
    if (a->host_empty)
        printf("Host: %llu completion(s) found no chunk ready (the producer fell behind)\n",
               (unsigned long long)a->host_empty);
    struct timespec ms50 = { 0, 50000000 };
    nanosleep(&ms50, NULL);
    int sok = ao_status(c, &ex, &st) == 0;
    if (sok && st.framing_error)
        ferr = 1;
    ao_rd(c, PIN_APLAY_REG_AC_STAT, &r29, 1);
    ao_wr(c, PIN_APLAY_REG_CTRL, 0);
    ao_wr(c, 0x04, 0);
    uint64_t hpk = (a->sent[0] + a->sent[1]) / 512;
    double el = tw - t0;
    printf("Host: %llu packets accepted (%llu on 0x02, %llu on 0x06) in %.1f s = %.2f MB/s%s\n",
           (unsigned long long)hpk, (unsigned long long)(a->sent[0] / 512), (unsigned long long)(a->sent[1] / 512), el,
           el > 0 ? hpk * 512 / el / 1e6 : 0, stuck ? ", transfers stuck (cancelled)" : "");
    if (lines) {
        const pin_aplay_venc_t *v = &a->w.venc;
        printf("Video: %s, %llu -> %llu bytes (%.2fx); lines raw %llu, 1-D %llu, 2-D %llu\n",
               o->raw_video ? "uncoded (--raw-video)" : "line coding", (unsigned long long)v->bytes_video,
               (unsigned long long)v->bytes_coded, v->bytes_coded ? (double)v->bytes_video / (double)v->bytes_coded : 0.0,
               (unsigned long long)v->lines_raw, (unsigned long long)v->lines_1d, (unsigned long long)v->lines_2d);
    }
    if (sok)
        printf("FPGA: %llu OUT packets read, records %u (16 bit), framing error %d (code %d), seq next %02x, reg 29 = %02x (PLL %s)\n"
               "      TL %u, played %llu, underrun %llu, early %llu, late %llu, audio empty %llu, silence fill %llu\n",
               (unsigned long long)ex.pk, (unsigned)st.records, st.framing_error, st.err_code, st.seq_next, r29,
               (r29 & 0x08) ? "locked" : "NOT locked", (unsigned)st.tl, (unsigned long long)ex.played,
               (unsigned long long)ex.under, (unsigned long long)ex.early, (unsigned long long)ex.late,
               (unsigned long long)ex.aempty, (unsigned long long)ex.afill);
    int match = sok && ex.pk == hpk;
    printf("RESULT: %s (packets %s, framing %s%s)\n", match && !ferr && a->err != 1 && !a->ev_rc && !stuck ? "OK" : "FAIL",
           match ? "match" : "differ", ferr ? "ERROR" : "clean",
           a->ev_rc ? ", USB event handling failed" : a->err == 2 ? ", a transfer failed" : "");
    if (!(match && !ferr && !stuck && a->err != 1 && !a->ev_rc))
        code = EXIT_CHECK;
out:
    if (a->ev_running) {
        a->ev_stop = 1;
        pthread_join(a->ev, NULL);
        a->ev_running = 0;
    }
    for (int e = 0; e < 2; e++) {
        for (unsigned k = 0; k < AO_MAXX; k++) {
            if (a->x[e][k].t && !a->x[e][k].buf)
                libusb_free_transfer(a->x[e][k].t);
            else if (a->x[e][k].t && !a->inflight) {
                free(a->x[e][k].buf);
                libusb_free_transfer(a->x[e][k].t);
            }
        }
        while (a->qn[e]) { free(a->q[e][a->qh[e]]); a->qh[e] = (a->qh[e] + 1) % AO_MAXQ; a->qn[e]--; }
    }
    pin_aplay_free(&a->w);
    if (!a->inflight) free(a);
    return code;
}

/* ------------------------------------------------------------------ fw-acap-capture */



/* Analog capture with the acap (BT.656) or araw (raw ADC + line coder) image through our firmware, in
 * one process (acap-image.md): the image loaded (or the running one), alt 3, PA3 low, the SAA7113 set
 * up over I2C (BT.656, or ADC bypass VIPB = 1 for araw; S-Video or composite), the codec out of reset
 * and set up through 2c-2f, the image registers, then the stream through pin_fpkt -> pin_acap ->
 * pin_acapout. araw S-Video: the coder starts off; once pin_acap knows the Y / C phase (the sync
 * tips, ~0.25 ms) register 2a = pin_acap_coder_reg(3, ntsc, phase) switches it on (after 0.5 s
 * without a phase: on with Y taken as the 1st byte, rewritten if the phase shows up later). The
 * records are parsed and written on the read loop's worker thread (under sctx_t.mu; the USB thread
 * only copies); the coder control and the status run in the main thread (run_stream's poll). */
typedef struct {
    pin_acap_t *a;
    pin_acapout_tally_t tally;
    pin_acapout_raw_t *raw;
    pin_wav_t wav;
    FILE *fwav, *fu8, *fyuv;
    FILE *facd;                 /* acap_acd: --acd-out (the worker thread writes it) */
    avi_writer_t *avi;
    int16_t *abuf;              /* audio for the AVI since the last frame */
    size_t an, acap;
    uint8_t *conv;
    int write_error;
    uint64_t frames;
    /* main thread */
    int is_raw, ntsc, coder_on;
    int one_lane;               /* composite: the coder codes one-lane records (no Y / C phase), on at once */
    int coder_reg;              /* register 2a as written, -1 = not yet */
    int coder_ph;               /* the Y / C phase 2a was written for, -1 = unknown (Y taken as the 1st byte) */
    double coder_t;
    uint64_t clk_used;          /* raw CLK records counted when the lane bit was last rewritten */
    unsigned lane_rewrites, lane_held;  /* phase changes followed (one per CLK event) / not followed (no CLK) */
    pin_acapout_stall_t stall;  /* no records for 300 ms */
    /* acap_diag (register 3d b4): the trailers (the read loop's worker, under sctx_t.mu) */
    int diag;
    pin_acapdiag_stats_t dg;
    unsigned i2c_load;          /* register reads per poll (100 ms) while streaming */
    uint64_t i2c_reads, i2c_fail;
    pin_acapout_level_t level;  /* araw: sample range and sync tips (the read loop's worker, under sctx_t.mu) */
} acapcap_t;

static acapcap_t *g_ac;

static void ac_on_record(void *ctx, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len)
{
    acapcap_t *x = ctx;
    if (stream == 3 && rtype == PIN_ACAP_REC_LINE)
        pin_acapout_tally(&x->tally, p, len);
    pin_acap_on_record(x->a, stream, rtype, p, len);
}

static void ac_on_audio(void *user, uint64_t first, const int16_t *pcm, unsigned n)
{
    acapcap_t *x = user;
    (void)first;
    if (x->fwav && pin_wav_write(&x->wav, pcm, n) != 0)
        x->write_error = 1;
    if (x->avi) {
        if (x->an + n > x->acap) {
            size_t cap = x->acap ? x->acap * 2 : 8192;
            while (cap < x->an + n)
                cap *= 2;
            int16_t *b = realloc(x->abuf, cap * 4);
            if (!b) {
                x->write_error = 1;
                return;
            }
            x->abuf = b;
            x->acap = cap;
        }
        memcpy(x->abuf + 2 * x->an, pcm, (size_t)n * 4);
        x->an += n;
    }
}

static void ac_on_frame(void *user, uint64_t slot, const uint8_t *frame, unsigned line_len, unsigned h,
                        unsigned flags, const pin_acap_frame_info_t *info)
{
    acapcap_t *x = user;
    (void)slot; (void)flags; (void)info;
    size_t n = (size_t)line_len * h;
    x->frames++;
    if (x->fyuv && fwrite(frame, 1, n, x->fyuv) != n)
        x->write_error = 1;
    if (x->avi) {
        if (x->an && avi_write_audio(x->avi, (const uint8_t *)x->abuf, x->an * 4) != 0)
            x->write_error = 1;
        x->an = 0;
        pin_acapout_swap_pairs(x->conv, frame, n);   /* UYVY -> YUY2 */
        if (avi_write_video(x->avi, x->conv, n) != 0)
            x->write_error = 1;
    }
}

static void ac_on_diag(void *user, const uint8_t *rec, unsigned len, const uint8_t *tr)
{
    acapcap_t *x = user;
    pin_acapdiag_feed(&x->dg, rec, len, tr);
}

/* acap_acd (register 3d b6): the record's first sample index, its samples and the AC-link trailer */
static void ac_on_acd(void *user, const uint8_t *rec, unsigned len, const uint8_t *tr)
{
    acapcap_t *x = user;
    unsigned n = rec[5] & 7;
    if (!x->facd || len < 7 + 4 * n)
        return;
    uint8_t h[3] = { rec[3], rec[4], rec[5] };   /* first sample index, n + audio flags (byte 5) */
    if (fwrite(h, 1, 3, x->facd) != 3 || fwrite(rec + len - 4 * n, 1, 4 * n, x->facd) != 4 * n ||
        fwrite(tr, 1, PIN_ACAP_DIAG_TRAILER, x->facd) != PIN_ACAP_DIAG_TRAILER)
        x->write_error = 1;
}

static void ac_on_raw(void *user, uint64_t rec, unsigned flags, const uint8_t *data, unsigned len)
{
    acapcap_t *x = user;
    pin_acapout_level_feed(&x->level, flags, data, len);
    if (x->raw)
        pin_acapout_raw_record(x->raw, rec, flags, data, len);
}

static int ac_wr(devctx_t *d, uint8_t reg, uint8_t v)
{
    if (rs_wr(d, reg, v) != 0) {
        printf("error: image register %02x = %02x: I2C write failed\n", reg, v);
        return -1;
    }
    return 0;
}

static int ac_ac97_wr(devctx_t *d, uint8_t reg, uint16_t val)
{
    if (ac_wr(d, 0x2c, reg) || ac_wr(d, 0x2d, (uint8_t)val) || ac_wr(d, 0x2e, (uint8_t)(val >> 8)) ||
        ac_wr(d, 0x2f, 0x01))
        return -1;
    for (int i = 0; i < 20; i++) {
        uint8_t s = 0;
        if (rs_rd(d, 0x30, &s, 1) != 0)
            return -1;
        if (!(s & 0x02))
            return 0;
        sleep_ms(1);
    }
    printf("error: AC'97 write %02x = %04x: still busy\n", reg, val);
    return -1;
}

static int ac_saa_wr(pinnacle_fx2fw_t *c, uint8_t reg, uint8_t v)
{
    uint8_t b[2] = { reg, v };
    int acked = 0;
    if (pinnacle_fx2fw_i2c_write(c, 0x4a, b, 2, &acked) != PINNACLE_FX2FW_OK || acked != 2) {
        printf("error: SAA7113 register %02x = %02x: not acknowledged (%d of 2 bytes)\n", reg, v, acked);
        return -1;
    }
    return 0;
}

static pin_u32_unwrap_t g_up; /* IFCLK uptime (register 14-17) unwrapped over the stream */
static int g_up_ok;
static double g_up_t; /* stream time of the last uptime read */

/* the coder on once the phase is known; a status line once a second */
static int ac_poll(devctx_t *d, sctx_t *c, double t, int second)
{
    acapcap_t *x = g_ac;
    /* the 32-bit uptime wraps after 89.5 s at 48 MHz: one read every 60 s keeps the unwrap exact
     * with the least I2C traffic while streaming (I2C edges are an LLC-aggressor suspect, acap-image.md 14) */
    if (second && g_up_ok && t - g_up_t >= 60.0) {
        uint8_t ub[4];
        g_up_t = t;
        if (rs_rd(d, 0x14, ub, 4) == 0)
            pin_u32_unwrap_feed(&g_up, ub[0] | ub[1] << 8 | ub[2] << 16 | (uint32_t)ub[3] << 24);
    }
    /* I2C as an aggressor (A/B, --i2c-load): reads of the image's read-only registers 30-37 */
    for (unsigned i = 0; i < x->i2c_load; i++) {
        uint8_t b[8];
        if (rs_rd(d, 0x30, b, sizeof b) == 0)
            x->i2c_reads++;
        else
            x->i2c_fail++;
    }
    pthread_mutex_lock(&c->mu);
    int ph = pin_acap_raw_phase(x->a);
    uint64_t dg_p = x->dg.det_p, dg_n = x->dg.det_n, dg_long = x->dg.long_lines;
    pin_acap_stats_t s = *pin_acap_stats(x->a);
    pin_acapout_tally_t ty = x->tally;
    pthread_mutex_unlock(&c->mu);
    int was = x->stall.in_stall;
    if (pin_acapout_stall_feed(&x->stall, t, s.records)) {
        if (!was)
            printf("%6.2f s  STALL: no records since %.2f s\n", t, x->stall.last_t);
        if (t - x->stall.last_t >= 2.0) {
            printf("%6.2f s  the stream stopped (no records for 2 s): capture ended\n", t);
            return 1;
        }
    }
    if (x->is_raw && x->coder_on) {
        /* 2a's lane bit (b3) follows the Y / C phase: set once it is known (or after 0.5 s without it);
         * later the phase can only change after a CLK record (HDL rev 4: the LLC side restarted), so a
         * change is followed at most once per CLK event (no oscillation on a misread) */
        int want = x->coder_reg, wph = x->coder_ph, rewrite = 0;
        uint64_t clk = s.raw_line_flag[7];
        if (ph >= 0 && (x->coder_reg < 0 || x->coder_ph < 0)) {
            want = (int)pin_acap_coder_reg(3, x->ntsc, ph);
            wph = ph;
        } else if (ph >= 0 && ph != x->coder_ph) {
            if (clk > x->clk_used) {
                want = (int)pin_acap_coder_reg(3, x->ntsc, ph);
                wph = ph;
                rewrite = 1;
            } else if (x->lane_held++ == 0) {
                printf("%6.2f s  Y / C phase changed without a CLK record: lane bit kept\n", t);
            }
        } else if (x->coder_reg < 0 && (t >= 0.5 || x->one_lane)) {
            want = (int)pin_acap_coder_reg(3, x->ntsc, -1);
            wph = -1;
        }
        if (want != x->coder_reg || rewrite) {
            if (ac_wr(d, 0x2a, (uint8_t)want) == 0) {
                printf("%6.2f s  coder %s: register 2a = %02x (%s)%s\n", t, x->coder_reg < 0 ? "on" : "lane", want,
                       x->one_lane ? "composite: one lane, MED" : wph < 0 ? "Y / C phase unknown: Y taken as the 1st byte"
                       : wph ? "Y / C phase: Y 2nd byte on VPO" : "Y / C phase: Y 1st byte on VPO",
                       rewrite ? " after a CLK record" : "");
                x->coder_reg = want;
                x->coder_ph = wph;
                x->coder_t = t;
                if (rewrite) {
                    x->clk_used = clk;
                    x->lane_rewrites++;
                }
            }
        }
    }
    if (second) {
        if (x->is_raw)
            printf("%6.1f s  raw records %llu, lost %llu, VDROP %llu, coded %llu (%.2fx), phase %d | audio %llu, fill %llu\n",
                   t, (unsigned long long)s.raw_records, (unsigned long long)s.raw_lost, (unsigned long long)ty.vdrop,
                   (unsigned long long)s.raw_coded,
                   s.raw_coded_bytes ? (double)s.raw_coded_raw / (double)s.raw_coded_bytes : 0.0, ph,
                   (unsigned long long)s.audio_samples, (unsigned long long)s.audio_fill);
        else
            printf("%6.1f s  lines %llu, fields %llu, video %llu, VDROP %llu, SYNTH %llu, slots %llu (good %llu) | "
                   "audio %llu, fill %llu\n", t, (unsigned long long)ty.line_records,
                   (unsigned long long)ty.field_starts, (unsigned long long)s.lines_ok + s.lines_flagged,
                   (unsigned long long)s.lines_vdrop, (unsigned long long)s.synth, (unsigned long long)s.slots,
                   (unsigned long long)s.slots_good, (unsigned long long)s.audio_samples,
                   (unsigned long long)s.audio_fill);
        if (x->diag)
            printf("%6.1f s  diag: detections + %llu / - %llu, LONG %llu\n", t, (unsigned long long)dg_p,
                   (unsigned long long)dg_n, (unsigned long long)dg_long);
        fflush(stdout);
    }
    return 0;
}

/* SAA7113 status byte 0x1f, -1 if it cannot be read */
static int ac_saa_status(pinnacle_fx2fw_t *c)
{
    uint8_t r = 0;
    if (pinnacle_fx2fw_i2c_read(c, 0x4a, (const uint8_t[]){ 0x1f }, 1, &r, 1) != PINNACLE_FX2FW_OK)
        return -1;
    return r;
}

static FILE *ac_open(const char *base, const char *ext, char *path, size_t cap)
{
    snprintf(path, cap, "%s.%s", base, ext);
    FILE *f = pin_fs_fopen(path, "wb");
    if (!f)
        perror(path);
    return f;
}

static int fw_acap_capture(devctx_t *d, pinnacle_fx2fw_t *c, opts_t *o)
{
    int svideo = o->input && !strcmp(o->input, "svideo");
    int ntsc = o->std_name && !strcmp(o->std_name, "ntsc");
    int code = EXIT_OK;
    pinnacle_fx2fw_err_t e;

    /* 1. the image (manifest-gated in fw_args; IFCLK / PRST# per image) */
    if (o->image && (code = fw_fpga_load(d, c, o)) != EXIT_OK)
        return code;
    /* 2. alt 3 (streaming), PA3 low (the FPGA's I2C block running) */
    int rc = libusb_set_interface_alt_setting(d->dev.handle, PINNACLE_INTERFACE_NUM, 3);
    if (rc) {
        printf("error: SET_INTERFACE 3: %s\n", libusb_error_name(rc));
        return EXIT_DEVICE;
    }
    if ((e = pinnacle_fx2fw_line(c, FX2FW_LINE_FPGA_BLK, FX2FW_LEVEL_LOW, NULL)) != PINNACLE_FX2FW_OK) {
        printf("PA3 low: ");
        return fw_result(c, e);
    }
    /* 3. which image runs */
    uint8_t id[4] = { 0 }, b3d = 0, b3e = 0;
    {
        int rd = pinnacle_fx2fw_i2c_read(c, PINNACLE_FPKT_I2C, (const uint8_t[]){ 0 }, 1, id, 4) == PINNACLE_FX2FW_OK;
        char why[240], t[48];
        int r = pin_image_running_check(-1, rd, id, 0, why, sizeof(why));
        if (r == PIN_RUNNING_OK && id[1] != PIN_FPKT_DESIGN_ACAP && id[1] != PIN_FPKT_DESIGN_ARAW) {
            pin_image_design_text(id[1], t, sizeof(t));
            snprintf(why, sizeof(why), "the running image is %s; this needs acap (design 2) or araw (design 4)", t);
            r = PIN_RUNNING_OTHER_DESIGN;
        }
        if (r != PIN_RUNNING_OK) {
            printf("error: fw-acap-capture refused: %s: pass the image (fw-acap-capture fpga/acap/out/acap.rbf, or "
                   "fpga/acap/out/araw.rbf for raw samples)\n", why);
            return r == PIN_RUNNING_NO_ANSWER ? EXIT_DEVICE : EXIT_CHECK;
        }
    }
    d->f.dev = &d->dev;
    d->f.magic = id[0];
    d->f.design = id[1];
    d->f.version = id[2];
    d->f.revision = id[3];
    d->fw = c;
    int is_raw = id[1] == PIN_FPKT_DESIGN_ARAW;
    rs_rd(d, 0x3d, &b3d, 1);
    rs_rd(d, 0x3e, &b3e, 1);
    printf("Image: %s (design %x, format %u, HDL revision %u), build %02x, coder id %u\n", is_raw ? "araw" : "acap",
           id[1], id[2], id[3], b3d, b3e);
    if (o->test_pattern && is_raw) {
        printf("error: --test-pattern is acap's generator (araw has none)\n");
        return EXIT_USAGE;
    }
    int diag = !is_raw && (b3d & PIN_ACAPDIAG_3D_DIAG);
    int acd = !is_raw && (b3d & 0x40);   /* acap_acd: AC-link diagnostics trailer (acap-image.md 16.5) */
    if (o->acd_out && !acd) {
        printf("error: --acd-out needs the acap_acd image (register 3d b6; 3d = %02x)\n", b3d);
        return EXIT_USAGE;
    }
    if (!diag && (o->diag_inject >= 0 || o->diag_thresh >= 0 || o->diag_trace)) {
        printf("error: --diag-* need the acap_diag image (register 3d b4; 3d = %02x)\n", b3d);
        return EXIT_USAGE;
    }
    if (diag && o->test_pattern) {
        printf("error: acap_diag has no test generator\n");
        return EXIT_USAGE;
    }
    if (o->i2c_speed) {
        uint8_t i2ctl = 0;
        if ((e = pinnacle_fx2fw_i2c_speed(c, o->i2c_speed == 400, &i2ctl)) != PINNACLE_FX2FW_OK) {
            printf("I2C speed: ");
            return fw_result(c, e);
        }
        printf("I2C: %u kHz (I2CTL %02x)\n", o->i2c_speed, i2ctl);
    }
    /* S-Video: two lanes (Y, C), on once the Y / C phase is known; composite (decimated, one byte per
     * pair): one lane, on at once, if the image codes one-lane records (3d b5, acap-image.md section 15) */
    unsigned coder_lanes = is_raw ? pin_acap_coder_lanes(svideo, b3d) : 0;
    int coder_on = coder_lanes && !(o->coder && !strcmp(o->coder, "off"));
    if (is_raw && !coder_lanes && o->coder && !strcmp(o->coder, "on"))
        printf("Note: this araw image codes two-lane S-Video records only (register 3d b5 = 0): composite stays "
               "uncoded\n");
    if (!is_raw && o->coder && !strcmp(o->coder, "on"))
        printf("Note: acap has no line coder (araw only): --coder ignored\n");
    if (coder_on && b3e != 1)
        printf("Warning: register 3e = %u, not the line coder (1)\n", b3e);

    /* 4. streams off, coder off */
    if (ac_wr(d, PIN_FPKT_REG_CTRL, 0) || ac_wr(d, 0x2a, 0))
        return EXIT_DEVICE;

    /* 5. SAA7113: chip reset (CE), the bring-up's set-up; araw: ADC bypass (0x11 VIPB + OEYC), 0x13 ADLSB 0 */
    pinnacle_analog_config_t acfg;
    pinnacle_analog_config_defaults(&acfg);
    acfg.input = svideo ? PINNACLE_INPUT_SVIDEO : PINNACLE_INPUT_COMPOSITE;
    acfg.standard = ntsc ? PINNACLE_STD_NTSC : PINNACLE_STD_PAL;
    /* araw (ADC bypass): a fixed front-end gain; the AGC clipped the sync tips at 0 and ramped for
     * ~1.9 s after every start (acap-image.md section 12). acap (BT.656): the vendor AGC. */
    int agc = !is_raw || (o->gain && !strcmp(o->gain, "agc"));
    if (!agc) {
        acfg.picture.video_agc = 0;
        acfg.picture.video_gain = o->gain ? (int)(atof(o->gain) * 10 + (atof(o->gain) < 0 ? -0.5 : 0.5)) : PIN_ACAPOUT_BYPASS_GAIN_DB10;
        if (acfg.picture.video_gain < -30 || acfg.picture.video_gain > 60) {
            printf("error: --gain %s: -3 .. 6 dB, or agc\n", o->gain);
            return EXIT_USAGE;
        }
    }
    if (pinnacle_fx2fw_line(c, FX2FW_LINE_SAA_CE, FX2FW_LEVEL_LOW, NULL) != PINNACLE_FX2FW_OK)
        return EXIT_DEVICE;
    sleep_ms(5);
    if (pinnacle_fx2fw_line(c, FX2FW_LINE_SAA_CE, FX2FW_LEVEL_HIGH, NULL) != PINNACLE_FX2FW_OK)
        return EXIT_DEVICE;
    sleep_ms(60);
    uint8_t regs[PINNACLE_SAA7113_SETUP_MAX][2];
    size_t nr = pinnacle_analog_decoder_regs(&acfg, regs, PINNACLE_SAA7113_SETUP_MAX);
    for (size_t i = 0; i < nr; i++)
        if (ac_saa_wr(c, regs[i][0], regs[i][1]))
            return EXIT_DEVICE;
    uint8_t r11 = pinnacle_saa7113_reg(&acfg, 0x11);
    if (is_raw && (ac_saa_wr(c, 0x11, (uint8_t)(r11 | 0x0a)) || ac_saa_wr(c, 0x13, 0x00)))
        return EXIT_DEVICE;
    printf("SAA7113: %zu registers (%s, %s%s), 0x11 = %02x, gain %s", nr + (is_raw ? 2 : 0), svideo ? "S-Video" : "composite",
           ntsc ? "NTSC" : "PAL", is_raw ? ", ADC bypass" : ", BT.656", is_raw ? r11 | 0x0a : r11, agc ? "AGC" : "fixed ");
    if (!agc)
        printf("%.1f dB (0x03-0x05 = %02x %02x %02x)", acfg.picture.video_gain / 10.0, pinnacle_saa7113_reg(&acfg, 0x03),
               pinnacle_saa7113_reg(&acfg, 0x04), pinnacle_saa7113_reg(&acfg, 0x05));
    printf("\n");
    /* --saa-reg RR=VV: test overrides after the set-up (e.g. 11=04: VPO off, the audio-spike check of
     * acap-image.md 16.3), read back */
    for (unsigned i = 0; i < o->n_saa_reg; i++) {
        uint8_t rb = 0;
        if (ac_saa_wr(c, o->saa_reg[i][0], o->saa_reg[i][1]))
            return EXIT_DEVICE;
        int rok = pinnacle_fx2fw_i2c_read(c, 0x4a, &o->saa_reg[i][0], 1, &rb, 1) == PINNACLE_FX2FW_OK;
        printf("SAA7113 override: %02x = %02x (read back %s%02x)\n", o->saa_reg[i][0], o->saa_reg[i][1],
               rok ? "" : "FAILED ", rb);
    }

    /* 6. image registers */
    pin_acapout_mode_t m;
    memset(&m, 0, sizeof(m));
    m.raw = is_raw;
    m.ntsc = ntsc;
    m.test_pattern = o->test_pattern;
    m.decimate = is_raw && !svideo;
    m.video_off = o->video_off;
    uint8_t ir[PIN_ACAPOUT_REGS_MAX][2];
    size_t ni = pin_acapout_image_regs(&m, ir, PIN_ACAPOUT_REGS_MAX);
    for (size_t i = 0; i < ni; i++)
        if (ac_wr(d, ir[i][0], ir[i][1]))
            return EXIT_DEVICE;

    /* 7. codec (acap-image.md section 3, register 20 b6): the AC-link gate is closed (step 6); if
     * BIT_CLK already runs, open it and see whether the codec answers (no reset); else, or if it does
     * not answer, RESET# (PD3) is pulsed with the gate closed, and the gate opens once BIT_CLK runs */
    uint8_t r20 = ir[0][1], r30 = 0;
    pin_acapout_codec_t cs;
    pin_acapout_codec_init(&cs);
    for (;;) {
        pin_acapout_codec_step_t st = cs.step;
        if (st == PIN_ACAPOUT_CODEC_DONE || st == PIN_ACAPOUT_CODEC_FAIL)
            break;
        unsigned poll = 0;
        if (st == PIN_ACAPOUT_CODEC_RESET) {
            if (ac_wr(d, 0x20, r20) ||
                pinnacle_fx2fw_line(c, FX2FW_LINE_CODEC_RST, FX2FW_LEVEL_LOW, NULL) != PINNACLE_FX2FW_OK)
                return EXIT_DEVICE;
            sleep_ms(5);
            if (pinnacle_fx2fw_line(c, FX2FW_LINE_CODEC_RST, FX2FW_LEVEL_HIGH, NULL) != PINNACLE_FX2FW_OK)
                return EXIT_DEVICE;
        } else if (st == PIN_ACAPOUT_CODEC_OPEN) {
            if (ac_wr(d, 0x20, (uint8_t)(r20 | PIN_ACAPOUT_R20_ACLINK)))
                return EXIT_DEVICE;
        } else if (st != PIN_ACAPOUT_CODEC_CHECK) {
            poll = 10;
            sleep_ms(poll);
        }
        if (rs_rd(d, 0x30, &r30, 1) != 0)
            return EXIT_DEVICE;
        pin_acapout_codec_next(&cs, r30, poll);
    }
    printf("Register 30 = %02x: codec %s, AC'97 %s, BIT_CLK %s, LLC %s; %s\n", r30, (r30 & 1) ? "ready" : "NOT READY",
           (r30 & 2) ? "busy" : "idle", (r30 & 4) ? "running" : "MISSING", (r30 & 8) ? "running" : "MISSING",
           cs.step != PIN_ACAPOUT_CODEC_DONE ? "codec bring-up FAILED" :
           cs.skipped_reset ? "the codec was running: no reset" : cs.resets > 1 ? "two resets" : "after a reset");
    if (cs.step == PIN_ACAPOUT_CODEC_DONE) {
        for (unsigned i = 0; i < pin_acapout_ac97_init_n; i++)
            if (ac_ac97_wr(d, (uint8_t)pin_acapout_ac97_init[i][0], pin_acapout_ac97_init[i][1]))
                return EXIT_DEVICE;
    } else {
        printf("Warning: no audio (the records will say \"codec not ready\"); `fw-power cycle` recovers a codec "
               "that does not start\n");
    }
    if (o->aclink_off || o->codec_hold) {
        /* A/B: SYNC and SDATA_OUT held low while streaming (the codec runs on BIT_CLK, sends no frames) */
        if (ac_wr(d, 0x20, r20))
            return EXIT_DEVICE;
        printf("AC-link gate closed for the stream: no SYNC / SDATA_OUT edges, no audio\n");
    }
    if (o->codec_hold) {
        /* A/B: the codec held in reset (PD3 low, gate closed first): BIT_CLK stops, no codec activity at all;
         * the next fw-acap-capture resets it again (gated) */
        if (pinnacle_fx2fw_line(c, FX2FW_LINE_CODEC_RST, FX2FW_LEVEL_LOW, NULL) != PINNACLE_FX2FW_OK)
            return EXIT_DEVICE;
        sleep_ms(5);
        rs_rd(d, 0x30, &r30, 1);
        printf("Codec held in reset for the stream (--codec-hold): register 30 = %02x (BIT_CLK %s)\n", r30,
               (r30 & 4) ? "STILL RUNNING" : "stopped");
    }
    if (diag) {
        if (o->diag_thresh >= 0 && ac_wr(d, PIN_ACAPDIAG_REG_THRESH, (uint8_t)o->diag_thresh))
            return EXIT_DEVICE;
        if (ac_wr(d, PIN_ACAPDIAG_REG_INJECT, (uint8_t)pin_acapdiag_inject_reg(o->diag_inject >= 0,
                                                                             o->diag_inject >= 0 ? (unsigned)o->diag_inject : 0)) ||
            ac_wr(d, PIN_ACAPDIAG_REG_TRACE, 0x0d))    /* arm the trace: trigger on + and - detections */
            return EXIT_DEVICE;
        uint8_t th = 0;
        rs_rd(d, PIN_ACAPDIAG_REG_THRESH, &th, 1);
        printf("acap_diag: detection threshold %u, FD injector %s, trace armed\n", th,
               o->diag_inject < 0 ? "off" : o->diag_inject == 0 ? "all bits every idle cycle" :
               o->diag_inject == 1 ? "all bits every 2nd idle cycle" : o->diag_inject == 2 ? "FD0 (pad 7)" : "FD7 (pad 144)");
    }

    /* 8. host side: pin_acap and the outputs */
    acapcap_t *x = calloc(1, sizeof(*x));
    if (!x)
        return EXIT_DEVICE;
    x->is_raw = is_raw;
    x->ntsc = ntsc;
    x->coder_on = coder_on;
    x->one_lane = coder_lanes == 1;
    x->coder_reg = -1;
    x->coder_ph = -1;
    x->diag = diag;
    x->i2c_load = o->i2c_load;
    pin_acapout_level_init(&x->level, 0x30);   /* pin_acap's phase threshold */
    {
        pin_acapdiag_config_t dc;
        /* the IFCLK the image runs at: acap_diag30 by its name (the dev-image rule), else 48 MHz */
        pin_acapdiag_config(&dc, ntsc, o->image && !(pinnacle_fx2fw_dev_image_clock(o->image, NULL, PIN_FPKT_DESIGN_ACAP,
                                                                                    NULL) & FX2FW_IFCLK_48MHZ) ? 30 : 48);
        pin_acapdiag_init(&x->dg, &dc);
    }
    pin_acapout_stall_init(&x->stall, 300);
    pin_acap_config_t pc;
    if (ntsc)
        pin_acap_config_ntsc(&pc);
    else
        pin_acap_config_pal(&pc);
    pc.raw_pairs = 432;
    pc.on_audio = ac_on_audio;
    pc.on_raw = ac_on_raw;
    pc.on_frame = ac_on_frame;
    pc.on_diag = diag ? ac_on_diag : acd ? ac_on_acd : NULL;
    pc.user = x;
    pin_acapout_tally_init(&x->tally);
    char path[1200];
    sctx_t sc;
    memset(&sc, 0, sizeof(sc));
    int bad = 0;
    double secs = 0;
    if (!(x->a = pin_acap_new(&pc))) {
        code = EXIT_DEVICE;
        goto out;
    }
    unsigned height = pin_acap_height(x->a);
    if (o->out) {
        if (!(x->fwav = ac_open(o->out, "wav", path, sizeof(path))) || pin_wav_open(&x->wav, x->fwav, 48000, 2)) {
            code = EXIT_USAGE;
            goto out;
        }
        if (is_raw) {
            if (!(x->fu8 = ac_open(o->out, "u8", path, sizeof(path))) || !(x->raw = pin_acapout_raw_new(x->fu8, 0))) {
                code = EXIT_USAGE;
                goto out;
            }
        } else if (o->yuv) {
            if (!(x->fyuv = ac_open(o->out, "yuv", path, sizeof(path)))) {
                code = EXIT_USAGE;
                goto out;
            }
        } else {
            snprintf(path, sizeof(path), "%s.avi", o->out);
            x->conv = malloc((size_t)pc.line_len * height);
            x->avi = x->conv ? avi_open_titled(path, pc.line_len / 2, height, ntsc ? 30000 : 25, ntsc ? 1001 : 1, 4, 3,
                                               48000, 2, NULL) : NULL;
            if (!x->avi) {
                printf("error: cannot create %s\n", path);
                code = EXIT_USAGE;
                goto out;
            }
        }
    }
    if (o->acd_out && !(x->facd = pin_fs_fopen(o->acd_out, "wb"))) {
        perror(o->acd_out);
        code = EXIT_USAGE;
        goto out;
    }

    /* 9. stream (run_stream: reads queued, FIFORESET, 04 = 01; ac_poll each 100 ms) */
    g_ac = x;
    sc.on_record_extra = ac_on_record;
    sc.extra_ctx = x;
    if (o->raw && !(sc.raw = pin_fs_fopen(o->raw, "wb"))) {
        perror(o->raw);
        code = EXIT_USAGE;
        goto out;
    }
    opts_t so = *o;
    if (so.secs <= 0)
        so.secs = 10;
    secs = so.secs;
    /* the USB queue: the core's per-mode table for this platform (pinnacle_mode_usbq, the app's), with
     * --transfers / --transfer-kb as overrides (acap-image.md 17.7 item 3; it was 16 x 64 KiB) */
    {
        pinnacle_usbq_t q;
        if (pinnacle_mode_usbq_pick(is_raw ? PINNACLE_MODE_ARAW : PINNACLE_MODE_ACAP, pinnacle_platform_build(),
                                    o->have_transfers ? o->transfers : 0,
                                    o->have_transfer_kb ? o->transfer_kb * 1024u : 0, &q) == 0 &&
            ((so.transfers = q.transfers), (so.transfer_bytes = q.transfer_bytes), 1))
            printf("USB queue: %u x %u B per endpoint, covers ~%u ms at %u kB/s (%s%s%s)\n", so.transfers,
                   so.transfer_bytes, q.queued_ms, q.rate_kBps,
                   o->have_transfers || o->have_transfer_kb ? "flags over the " : "", is_raw ? "araw" : "acap",
                   " row of pinnacle_mode_usbq");
    }
    if (o->i2c_load)
        printf("I2C load during the stream: %u register reads (8 bytes) every 100 ms\n", o->i2c_load);
    /* the SAA7113's status at the start (waits up to 0.5 s for the H / V lock after the set-up) */
    char saa_txt[96];
    int saa0 = ac_saa_status(c);
    unsigned saa_wait = 0;
    while (saa0 >= 0 && !pin_acapout_saa_locked((uint8_t)saa0) && saa_wait < 500) {
        sleep_ms(50);
        saa_wait += 50;
        saa0 = ac_saa_status(c);
    }
    pin_acapout_saa_text(saa0, saa_txt, sizeof saa_txt);
    printf("SAA7113 at the start: %s%s\n", saa_txt, saa_wait ? " (after a wait for the lock)" : "");
    printf("Streaming %.1f s: %s, %s %s%s%s\n", so.secs, is_raw ? "raw" : "BT.656", svideo ? "S-Video" : "composite",
           ntsc ? "NTSC" : "PAL", is_raw ? (!coder_on ? ", coder off" : coder_lanes == 1 ? ", coder MED (one lane, composite), on at once"
                                                         : ", coder MED + LS4 once the phase is known") : "",
           o->test_pattern ? ", TEST PATTERN" : "");
    fflush(stdout);
    /* IFCLK measured: the uptime counter (14-17, IFCLK cycles, latched when 14 is read) against the
     * host clock over the stream (the coder needs 48 MHz: at 30 MHz it loses data, acap-image.md 6) */
    uint8_t up0[4] = { 0 }, up1[4] = { 0 };
    int up_ok = rs_rd(d, 0x14, up0, 4) == 0;
    g_up_ok = up_ok;
    g_up_t = 0.0;
    g_up = (pin_u32_unwrap_t){ 0 };
    pin_u32_unwrap_feed(&g_up, up_ok ? up0[0] | up0[1] << 8 | up0[2] << 16 | (uint32_t)up0[3] << 24 : 0);
    uint64_t up_t0 = mono_ms();
    code = run_stream(d, &so, &sc, PIN_FPKT_CTRL_STREAMS, &bad, ac_poll);
    up_ok = up_ok && g_up_ok && rs_rd(d, 0x14, up1, 4) == 0;
    if (up_ok)
        pin_u32_unwrap_feed(&g_up, up1[0] | up1[1] << 8 | up1[2] << 16 | (uint32_t)up1[3] << 24);
    uint64_t up_t1 = mono_ms();
    int saa1 = ac_saa_status(c);   /* the SAA7113's status at the end */
    uint8_t cdcmax = 0, pll35 = 0;
    int cdc_ok = rs_rd(d, 0x34, &cdcmax, 1) == 0;
    int pll_ok = rs_rd(d, 0x35, &pll35, 1) == 0;
    uint8_t glitch3f = 0;
    int glitch_ok = d->f.revision >= 5 && rs_rd(d, 0x3f, &glitch3f, 1) == 0;
    ac_wr(d, 0x2a, 0);
    uint8_t dgr[7] = { 0 };
    int dgr_ok = 0;
    static uint8_t tbytes[PIN_ACAPDIAG_TRACE_N * 4];
    int trace_ok = 0;
    if (diag) {
        ac_wr(d, PIN_ACAPDIAG_REG_INJECT, 0);
        dgr_ok = rs_rd(d, PIN_ACAPDIAG_REG_DETP, dgr, 7) == 0;
        if (dgr_ok && (dgr[4] & 2)) {
            trace_ok = 1;
            for (unsigned pg = 0; pg < PIN_ACAPDIAG_TRACE_N / PIN_ACAPDIAG_TRACE_PAGE && trace_ok; pg++) {
                uint8_t *q = tbytes + pg * 128;
                if (ac_wr(d, PIN_ACAPDIAG_REG_PAGE, (uint8_t)pg) || rs_rd(d, PIN_ACAPDIAG_REG_WINDOW, q, 64) != 0 ||
                    rs_rd(d, PIN_ACAPDIAG_REG_WINDOW + 64, q + 64, 64) != 0)
                    trace_ok = 0;
            }
        }
    }
    if (sc.p) {
        /* the stream ended in run_stream (pin_fpkt flushed): close the frame and the audio */
        pin_acap_flush(x->a);
    }

    /* 10. summary */
    {
        const pin_acap_stats_t *s = pin_acap_stats(x->a);
        const pin_acapout_tally_t *t = &x->tally;
        printf("\nRecords: %llu (malformed %llu, other %llu); audio samples carried %llu = %.4f per record",
               (unsigned long long)s->records, (unsigned long long)s->malformed, (unsigned long long)s->unknown,
               (unsigned long long)t->samples, t->records ? (double)t->samples / (double)t->records : 0.0);
        printf(" (0-7: %llu %llu %llu %llu %llu %llu %llu %llu)\n", (unsigned long long)t->by_samples[0],
               (unsigned long long)t->by_samples[1], (unsigned long long)t->by_samples[2],
               (unsigned long long)t->by_samples[3], (unsigned long long)t->by_samples[4],
               (unsigned long long)t->by_samples[5], (unsigned long long)t->by_samples[6],
               (unsigned long long)t->by_samples[7]);
        if (!is_raw) {
            printf("BT.656: %llu field starts; lines per field F=0 %u..%u (%llu fields), F=1 %u..%u (%llu fields); "
                   "missing line records %llu\n", (unsigned long long)t->field_starts,
                   t->fields_counted[0] ? t->fl_min[0] : 0, t->fl_max[0], (unsigned long long)t->fields_counted[0],
                   t->fields_counted[1] ? t->fl_min[1] : 0, t->fl_max[1], (unsigned long long)t->fields_counted[1],
                   (unsigned long long)s->records_missing);
            printf("  lines with video %llu (flagged %llu), stubs %llu, VDROP stubs %llu, SYNTH %llu, RESYNC %llu, "
                   "outside the window %llu, unplaced %llu\n", (unsigned long long)(s->lines_ok + s->lines_flagged),
                   (unsigned long long)s->lines_flagged, (unsigned long long)s->stubs, (unsigned long long)s->lines_vdrop,
                   (unsigned long long)s->synth, (unsigned long long)s->resyncs, (unsigned long long)s->lines_outside,
                   (unsigned long long)s->lines_unplaced);
            printf("  samples per line %.4f; frames %llu (good %llu, flagged %llu, incomplete %llu); slots %llu: "
                   "good %llu, damaged %llu, repeated %llu, black %llu (no video %llu)\n",
                   t->line_records ? (double)t->samples / (double)t->line_records : 0.0, (unsigned long long)s->frames,
                   (unsigned long long)s->frames_good, (unsigned long long)s->frames_flagged,
                   (unsigned long long)s->frames_incomplete, (unsigned long long)s->slots,
                   (unsigned long long)s->slots_good, (unsigned long long)s->slots_damaged,
                   (unsigned long long)s->slots_repeated, (unsigned long long)s->slots_black,
                   (unsigned long long)s->slots_novideo);
            printf("  vertical sync: fields started at V blanking %llu (field starts by the alternation against F %llu), "
                   "dead fields %llu (%llu lines), V periods %llu (%llu out of range), unlocked %llu time(s), "
                   "%llu field(s), %llu slot(s)\n",
                   (unsigned long long)s->fields_vcut, (unsigned long long)s->parity_alt,
                   (unsigned long long)s->fields_dead, (unsigned long long)s->lines_dead,
                   (unsigned long long)s->vperiods, (unsigned long long)s->vperiods_bad,
                   (unsigned long long)s->unlocks, (unsigned long long)s->fields_unlocked,
                   (unsigned long long)s->slots_unlocked);
        } else {
            double ratio = s->raw_coded_bytes ? (double)s->raw_coded_raw / (double)s->raw_coded_bytes : 0;
            printf("Raw: %llu records (%llu lost in %llu gaps), VDROP %llu, decimated %llu; coded %llu (2-D %llu): "
                   "%.3fx (%llu bytes), not decodable %llu (no reference %llu)\n", (unsigned long long)s->raw_records,
                   (unsigned long long)s->raw_lost, (unsigned long long)s->raw_gaps, (unsigned long long)t->vdrop,
                   (unsigned long long)s->raw_decimated, (unsigned long long)s->raw_coded,
                   (unsigned long long)s->raw_coded_2d, ratio, (unsigned long long)s->raw_coded_bytes,
                   (unsigned long long)s->raw_badcode, (unsigned long long)s->raw_noref);
            printf("  Y / C phase: %d (%s), set %llu times, records delivered before it was known %llu; coder %s",
                   pin_acap_raw_phase(x->a), pin_acap_raw_phase(x->a) < 0 ? "unknown" :
                   pin_acap_raw_phase(x->a) ? "Y 2nd byte on VPO" : "Y 1st byte on VPO",
                   (unsigned long long)s->raw_phase_changes, (unsigned long long)s->raw_phase_unknown,
                   x->coder_reg < 0 ? "not switched on" : "2a = ");
            if (x->coder_reg >= 0)
                printf("%02x from %.2f s", x->coder_reg, x->coder_t);
            printf("\n");
            if (x->lane_rewrites || x->lane_held)
                printf("  lane bit (2a b3) rewritten %u time(s) after a CLK record; %u phase change(s) without one not "
                       "followed\n", x->lane_rewrites, x->lane_held);
            if (s->audio_samples)
                printf("  LLC pairs per audio sample %.4f (nominal 281.25; %llu records x %u pairs)\n",
                       (double)s->raw_next * pc.raw_pairs / (double)s->audio_samples,
                       (unsigned long long)s->raw_next, pc.raw_pairs);
            printf("  line flags: %llu records; SHORT %llu, LONG %llu, STRAY %llu, SLIP %llu (slip guard), TIMEOUT %llu, "
                   "LOST %llu, CLK %llu (time base restarted), other %llu\n",
                   (unsigned long long)s->raw_flagged, (unsigned long long)s->raw_line_flag[0],
                   (unsigned long long)s->raw_line_flag[1], (unsigned long long)s->raw_line_flag[2],
                   (unsigned long long)s->raw_line_flag[3], (unsigned long long)s->raw_line_flag[5],
                   (unsigned long long)s->raw_line_flag[6], (unsigned long long)s->raw_line_flag[7],
                   (unsigned long long)s->raw_line_flag[4]);
        }
        if (!is_raw)
            printf("  line flags (lines with video): SHORT %llu, LONG %llu (%llu used truncated), NOEAV %llu, PROT %llu, "
                   "FVCHG %llu, TIMEOUT %llu, LOST %llu, CLK %llu (time base restarted)\n", (unsigned long long)s->line_flag[0],
                   (unsigned long long)s->line_flag[1], (unsigned long long)s->lines_truncated,
                   (unsigned long long)s->line_flag[2], (unsigned long long)s->line_flag[3],
                   (unsigned long long)s->line_flag[4], (unsigned long long)s->line_flag[5],
                   (unsigned long long)s->line_flag[6], (unsigned long long)s->line_flag[7]);
        pin_acapout_saa_text(saa0, saa_txt, sizeof saa_txt);
        printf("SAA7113: start %s; ", saa_txt);
        pin_acapout_saa_text(saa1, saa_txt, sizeof saa_txt);
        printf("end %s\n", saa_txt);
        if (is_raw) {
            const pin_acapout_level_t *lv = &x->level;
            printf("Raw level: samples %u..%u over %llu bytes; sync tips (below %02x): %llu samples, %llu of %llu "
                   "records with %u or more\n", lv->samples ? lv->min : 0, lv->samples ? lv->max : 0,
                   (unsigned long long)lv->samples, lv->thr, (unsigned long long)lv->tip_samples,
                   (unsigned long long)lv->tip_records, (unsigned long long)lv->records, PIN_ACAPOUT_TIP_MIN);
            printf("Slot grid: from the stream start (raw records have no frame starts)\n");
        } else {
            printf("Slot grid: %s, slot 0 at sample %llu (lead-in %llu samples, %llu records, restarted %llu time(s) "
                   "after a gap)\n", s->aligned ? "aligned to the first frame start" :
                   "NOT aligned (no frame start in the lead-in: slot 0 = the stream start)",
                   (unsigned long long)s->slot0_sample, (unsigned long long)s->audio_lead,
                   (unsigned long long)s->lead_records, (unsigned long long)s->lead_restarts);
        }
        if (pll_ok && d->f.revision >= 4)
            printf("PLL1 (register 35 = %02x): %u lock drop(s)%s, %u LLC-side restart(s)%s\n", pll35, pll35 & 0x0f,
                   (pll35 & 0x0f) == 15 ? " or more" : "", pll35 >> 4, pll35 ? "" : ": the LLC clock was clean all stream");
        if (up_ok && up_t1 > up_t0) {
            printf("FPGA: IFCLK %.2f MHz (uptime register over %.1f s of host time)", (double)g_up.total /
                   ((double)(up_t1 - up_t0) * 1000.0), (up_t1 - up_t0) / 1000.0);
        } else {
            printf("FPGA: IFCLK not measured");
        }
        if (cdc_ok && d->f.revision >= 3)
            printf("; LLC -> IFCLK FIFO max fill %u of 256 words%s\n", cdcmax,
                   cdcmax >= 248 ? " (FULL: data lost there)" : "");
        else
            printf("\n");
        if (glitch_ok)
            printf("AC-link: %u%s BIT_CLK runt(s) %s (register 3f)\n", glitch3f, glitch3f == 255 ? "+" : "",
                   acd ? "seen beside the BIT_CLK-clocked receiver" : "rejected by the sampled receiver");
        if (s->clk_records)
            printf("CLK records (the LLC side restarted after a PLL1 lock loss): %llu\n", (unsigned long long)s->clk_records);
        if (o->i2c_load)
            printf("I2C load: %llu register reads during the stream (%llu failed)\n", (unsigned long long)x->i2c_reads,
                   (unsigned long long)x->i2c_fail);
        if (diag) {
            static char rep[16384];
            pin_acapdiag_report(&x->dg, secs / 3600.0, rep, sizeof rep);
            fputs(rep, stdout);
            if (dgr_ok)
                printf("  registers: + detections %u, - %u (this stream), threshold %u, trace %s\n",
                       dgr[0] | dgr[1] << 8, dgr[2], dgr[3], (dgr[4] & 2) ? "frozen" : (dgr[4] & 1) ? "triggered" : "not triggered");
            if (trace_ok) {
                uint32_t raw[PIN_ACAPDIAG_TRACE_N], ord[PIN_ACAPDIAG_TRACE_N];
                pin_acapdiag_trace_t tr;
                unsigned wa = dgr[5] | (unsigned)(dgr[6] >> 7) << 8;
                pin_acapdiag_trace_entries(tbytes, raw);
                pin_acapdiag_trace_analyse(raw, wa, x->dg.c.window * 3 / 2, &tr, ord);
                printf("  trace: detection at entry %u; N steps %+.2f LLC edges at entry %d; within +-8 cycles: SLWR %u, "
                       "FD edges %u, SDATA_OUT edges %u, SCL edges %u, SDA edges %u (whole trace: SLWR %u, FD edges %u)\n",
                       tr.det, tr.step, tr.step_at, tr.slwr8, tr.fde8, tr.sdo8, tr.scl8, tr.sda8, tr.slwr_all, tr.fde_all);
                if (o->diag_trace) {
                    FILE *ft = pin_fs_fopen(o->diag_trace, "w");
                    if (ft) {
                        fprintf(ft, "# acap_diag trace, oldest first: entry N[5:0] FDedges SLWR FIFOADR1 SDO SCL SDA PST DET INJ\n");
                        for (unsigned i = 0; i < PIN_ACAPDIAG_TRACE_N; i++) {
                            uint32_t e = ord[i];
                            fprintf(ft, "%u %u %u %u %u %u %u %u %u %u %u\n", i, PIN_ACAPDIAG_T_N(e), PIN_ACAPDIAG_T_FDE(e),
                                    !!(e & PIN_ACAPDIAG_T_SLWR), !!(e & PIN_ACAPDIAG_T_FA1), !!(e & PIN_ACAPDIAG_T_SDO),
                                    !!(e & PIN_ACAPDIAG_T_SCL), !!(e & PIN_ACAPDIAG_T_SDA), !!(e & PIN_ACAPDIAG_T_PST),
                                    !!(e & PIN_ACAPDIAG_T_DET), !!(e & PIN_ACAPDIAG_T_INJ));
                        }
                        fclose(ft);
                        printf("  trace written to %s\n", o->diag_trace);
                    } else {
                        perror(o->diag_trace);
                    }
                }
            } else if (dgr_ok) {
                printf("  trace: not frozen (no detection in this stream)\n");
            }
        }
        if (x->stall.stalls)
            printf("STALL: the stream delivered no records for %.2f s (first at %.2f s, %llu stalls)\n",
                   x->stall.longest, x->stall.first_t, (unsigned long long)x->stall.stalls);
        printf("Audio: %llu samples (%.2f s) received %llu, silence filled %llu in %llu gaps, jumps %llu; "
               "records with SOVF %llu, codec not ready %llu, invalid %llu\n", (unsigned long long)s->audio_samples,
               s->audio_samples / 48000.0, (unsigned long long)s->audio_received, (unsigned long long)s->audio_fill,
               (unsigned long long)s->audio_gaps, (unsigned long long)s->audio_jumps,
               (unsigned long long)s->audio_sovf, (unsigned long long)s->audio_not_ready,
               (unsigned long long)s->audio_invalid);
        printf("Audio clicks (one-sample spikes, AC-link slips; acap-image.md 16.4): L %llu, R %llu; mid-stream AC-link "
               "error records %llu%s\n", (unsigned long long)s->audio_spikes[0], (unsigned long long)s->audio_spikes[1],
               (unsigned long long)s->audio_aclink_errors,
               s->audio_spikes[0] + s->audio_spikes[1] + s->audio_aclink_errors ? " (AUDIO DAMAGED)" : "");
        if (x->raw) {
            if (pin_acapout_raw_finish(x->raw) != 0)
                x->write_error = 1;
            const pin_acapout_raw_stats_t *rs = pin_acapout_raw_stats(x->raw);
            printf("%s.u8: %llu bytes, %llu records (%llu filled with the last pair), Y first: held until known %llu, "
                   "as they came (phase unknown) %llu\n", o->out, (unsigned long long)rs->bytes,
                   (unsigned long long)rs->records, (unsigned long long)rs->fill_records, (unsigned long long)rs->held,
                   (unsigned long long)rs->unknown);
            FILE *ft = ac_open(o->out, "txt", path, sizeof(path));
            if (ft) {
                pin_acapout_txt_t tt;
                memset(&tt, 0, sizeof(tt));
                tt.base = o->out;
                tt.source = "MarvinFpgaTool fw-acap-capture, araw image";
                tt.svideo = svideo;
                tt.ntsc = ntsc;
                tt.raw_pairs = pc.raw_pairs;
                tt.coder_reg = x->coder_reg < 0 ? 0 : (unsigned)x->coder_reg;
                tt.coded = s->raw_coded;
                tt.coded_bytes = s->raw_coded_bytes;
                tt.coded_raw_bytes = s->raw_coded_raw;
                tt.coded_2d = s->raw_coded_2d;
                tt.noref = s->raw_noref;
                tt.audio_frames = x->wav.frames;
                tt.audio_fill = s->audio_fill;
                tt.pairs_per_sample = s->audio_samples ? (double)s->raw_next * pc.raw_pairs / (double)s->audio_samples : 0;
                tt.seconds = secs;
                if (pin_acapout_write_txt(ft, &tt, rs) != 0)
                    x->write_error = 1;
                fclose(ft);
            }
            if (rs->write_error)
                x->write_error = 1;
        }
        if (x->avi || x->fyuv)
            printf("%s.%s: %llu frames (%ux%u UYVY%s)\n", o->out, x->avi ? "avi" : "yuv", (unsigned long long)x->frames,
                   pc.line_len / 2, height, x->avi ? " as YUY2, with the audio" : "");
        if (x->fwav)
            printf("%s.wav: %llu frames (48 kHz stereo)\n", o->out, (unsigned long long)x->wav.frames);
        char nowhy[200];
        int input = pin_acapout_input_ok(is_raw, o->test_pattern, &x->level, saa0, saa1, nowhy, sizeof nowhy);
        if (!input)
            printf("NO INPUT: %s\n", nowhy);
        /* audio clicks / AC-link error records: the audio is damaged (acap-image.md 16.4), not OK */
        int fault = bad || s->malformed || s->raw_badcode || s->audio_jumps || x->stall.stalls ||
                    s->audio_spikes[0] || s->audio_spikes[1] || s->audio_aclink_errors;
        printf("RESULT: %s%s\n", !input ? "CHECK (no input signal: see above)" :
               fault ? "CHECK (losses, malformed or undecodable records, a stall, or audio clicks: see above)" : "OK",
               x->write_error ? ", WRITE ERROR" : "");
        fault |= !input;
        if (code == EXIT_OK && (fault || x->write_error))
            code = EXIT_CHECK;
    }
out:
    g_ac = NULL;
    if (x->avi && x->an)   /* the audio after the last frame */
        avi_write_audio(x->avi, (const uint8_t *)x->abuf, x->an * 4);
    if (x->avi && avi_close(x->avi) != 0 && code == EXIT_OK)
        code = EXIT_CHECK;
    if (x->fwav) {
        if (pin_wav_close(&x->wav) != 0 && code == EXIT_OK)
            code = EXIT_CHECK;
        fclose(x->fwav);
    }
    if (x->fu8)
        fclose(x->fu8);
    if (x->facd && fclose(x->facd) != 0 && code == EXIT_OK)
        code = EXIT_CHECK;
    if (x->fyuv)
        fclose(x->fyuv);
    if (sc.raw)
        fclose(sc.raw);
    if (sc.p)
        pin_fpkt_free(sc.p);
    pin_acapout_raw_free(x->raw);
    if (x->a)
        pin_acap_free(x->a);
    free(x->abuf);
    free(x->conv);
    free(x);
    return code;
}

/* fx2-restore-vendor: the vendor firmware back without a replug (pinnacle_fx2fw_restore_vendor):
 * our POWER_DOWN first (if ours runs), the unit's own EEPROM C2 image into RAM, release, then
 * follow the vendor's re-enumeration and probe f8. */
static int cmd_fx2_restore_vendor(devctx_t *d, const opts_t *o)
{
    uint16_t pid = d->dev.model ? d->dev.model->pid : 0;
    char path[1200];
    if (o->image) {
        snprintf(path, sizeof(path), "%s", o->image);
    } else {
        const char *name = pinnacle_fx2ram_eeprom_name(pid);
        if (!name) {
            fprintf(stderr, "error: no vendor EEPROM dump known for PID %04x (510 / 710: not read out yet; the Deluxe "
                    "has no EEPROM firmware): replug the unit instead, or give --image FILE (a C2 dump of THIS "
                    "model's EEPROM)\n", pid);
            return EXIT_USAGE;
        }
        if (find_eeprom_image(name, path, sizeof(path)) != 0) {
            fprintf(stderr, "error: docs/datasheets/fx2-eeprom/%s not found from here: give --image FILE (no dump of "
                    "this model yet: make the first one with MarvinFpgaTool -d ID ee-dump FILE on a freshly plugged "
                    "unit and keep it there under that name)\n", name);
            return EXIT_USAGE;
        }
    }
    static uint8_t raw[0x10000];
    long n = read_whole(path, raw, sizeof(raw));
    if (n < 0) {
        fprintf(stderr, "error: cannot read %s (or larger than 64 KB)\n", path);
        return EXIT_USAGE;
    }
    pinnacle_fx2ram_t s;
    if (fx2_session(d, o, &s) != 0)
        return EXIT_DEVICE;
    pinnacle_fx2ram_image_t *img = pinnacle_fx2ram_image_new();
    if (!img)
        return EXIT_DEVICE;
    char why[200] = "";
    if (pinnacle_fx2ram_parse_c2(raw, (size_t)n, s.code_end, img, why, sizeof(why)) != PINNACLE_FX2RAM_OK) {
        fprintf(stderr, "error: %s: %s\n", path, why);
        free(img);
        return EXIT_USAGE;
    }
    printf("Image %s: C2, PID %04x, config %02x, %u records\n", path, img->pid, img->config, img->nrecords);
    char id[PINNACLE_ENUM_ID_MAX];
    int addr;
    fx2_port(d, id, sizeof(id), &addr);
    s.io.version = NULL;   /* the old handle dies with the vendor's re-enumeration: followed below */
    pinnacle_fx2fw_t c;
    pinnacle_fx2fw_attach(&c, &d->dev);
    pinnacle_fx2fw_restore_opts_t ro;
    pinnacle_fx2fw_restore_defaults(&ro);
    ro.pid = pid;
    ro.force = o->force;
    pinnacle_fx2fw_restore_report_t r;
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_restore_vendor(&c, &s, img, &ro, &r);
    free(img);
    if (r.ours_other)
        printf("Before: another build of our firmware (%u.%u; not spoken to, no POWER_DOWN)\n", r.probe.fw_major,
               r.probe.fw_minor);
    else if (r.ours_before)
        printf("Before: our firmware %u.%u\n", r.probe.fw_major, r.probe.fw_minor);
    else if (r.vendor_before)
        printf("Before: vendor firmware (f8 answers %02x): restarted from the image\n", r.probe.vendor_version);
    else if (ro.force)
        printf("Before: no answer (--force)\n");
    if (r.powered_down)
        printf("POWER_DOWN: power %s (IOA %02x OEA %02x IOD %02x OED %02x): FPGA cleared, rail off\n",
               pinnacle_fx2fw_power_name(r.power.state), r.power.ioa, r.power.oea, r.power.iod, r.power.oed);
    if (r.i2ctl_set)
        printf("I2C speed: as the boot loader sets it\n");
    if (r.load.cmp.compared)
        fx2_print_report(&r.load);
    if (e != PINNACLE_FX2FW_OK) {
        printf("%s\nRESULT: %s\n", r.msg, pinnacle_fx2fw_strerror(e));
        return e == PINNACLE_FX2FW_ERR_MODEL || e == PINNACLE_FX2FW_ERR_IMAGE ? EXIT_USAGE : EXIT_DEVICE;
    }
    int back = fx2_follow_release(d, id, addr, 0, 0);
    uint8_t v = 0;
    if (back && pinnacle_cfg_op(&d->dev, 0xf8, 0x00, &v) == PINNACLE_OK && v != 0x65)
        printf("Note: f8 answers %02x (the 500 / 700 vendor firmware answers 65)\n", v);
    printf("RESULT: %s\n", back ? "the vendor firmware runs again (FPGA unconfigured, power off until it is used)"
                                : "written and started, but the unit did not come back: replug it");
    return back ? EXIT_OK : EXIT_DEVICE;
}

/* ------------------------------------------------------------------ fw-1394 (host 1394 stack over the dv image) */

/* The tunnel transport (src/core/p1394_transport_tunnel.c) over our firmware: OHCI register cycles
 * are tunnel entries through EP1 I2C ops to the image's slave 0xf0 (p1394_tunnel_i2c_fx2fw), the
 * FW3226's DMA writes come back as stream-2 records (alt 3, PA3 low, streams on), read by a USB thread
 * into a queue that the stack's pump drains (f1394_poll). One process: every tool open raises PA3
 * and resets the image state (docs/reference/fpga-tool.md "fw-1394"). */

typedef struct { uint8_t rt, len; uint8_t d[16]; } f1394_rec_t;
#define F1394_Q 65536
static f1394_rec_t g_fq[F1394_Q];
static unsigned g_fq_head, g_fq_tail;
static unsigned long g_fq_over;

static struct {
    devctx_t *d;
    pinnacle_fx2fw_t *c;
    /* the stream reader */
    sctx_t sc;
    usb_arg_t u;
    pthread_t ut;
    int streaming;
    uint64_t lost_seen;
    /* the link */
    int up;
    pinnacle_1394_t l;
    p1394_tunnel_t t;
    p1394_tunnel_i2c_io_t s;
    unsigned long incoming;
    unsigned resets_seen;
    /* fw-dv-capture: stream-1 records (stream thread, sc.mu held), stream-2 loss notice (main thread),
     * USB read set-up (0 = fw-1394's 64 x 512 bytes), the final pin_fpkt counters (kept at streams off) */
    pin_fpkt_record_fn iso_fn;
    void *iso_user;
    void (*on_async_loss)(void);
    unsigned transfers, stall_ms, stall_every_ms;
    pin_fpkt_stats_t last_stats;
    int have_last_stats;
} F;

/* stream thread, c->mu held */
static void f1394_on_record(void *ctx, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len)
{
    (void)ctx;
    if (stream == PIN_FPKT_ST_ISO && F.iso_fn) {
        F.iso_fn(F.iso_user, stream, rtype, p, len);
        return;
    }
    if (stream != PIN_FPKT_ST_ASYNC || len > sizeof(g_fq[0].d))
        return;
    unsigned n = (g_fq_head + 1) % F1394_Q;
    if (n == g_fq_tail) {
        g_fq_over++;
        return;
    }
    f1394_rec_t *r = &g_fq[g_fq_head];
    r->rt = (uint8_t)rtype;
    r->len = (uint8_t)len;
    memcpy(r->d, p, len);
    g_fq_head = n;
}

/* p1394_tunnel_io_t.poll: hands queued records to the transport; a stream loss (or a queue overflow)
 * makes it resynchronise */
static int f1394_poll(void *user, pinnacle_1394_t *l, unsigned timeout_ms)
{
    (void)user;
    static f1394_rec_t loc[4096];
    uint64_t t0 = mono_ms();
    int handled = 0;
    for (;;) {
        unsigned n = 0;
        uint64_t lost;
        pthread_mutex_lock(&F.sc.mu);
        while (g_fq_tail != g_fq_head && n < 4096) {
            loc[n++] = g_fq[g_fq_tail];
            g_fq_tail = (g_fq_tail + 1) % F1394_Q;
        }
        const pin_fpkt_stream_stats_t *s = &pin_fpkt_stats(F.sc.p)->stream[PIN_FPKT_ST_ASYNC];
        lost = s->lost + s->framing_errors + g_fq_over;
        pthread_mutex_unlock(&F.sc.mu);
        if (lost != F.lost_seen) {
            printf("fw-1394: stream 2 loss / framing error / queue overflow (%llu so far): resynchronising\n",
                   (unsigned long long)lost);
            F.lost_seen = lost;
            p1394_tunnel_stream_loss(l);
            if (F.on_async_loss)
                F.on_async_loss();
        }
        for (unsigned i = 0; i < n; i++)
            p1394_tunnel_record(l, loc[i].rt, loc[i].d, loc[i].len);
        handled += (int)n;
        if (handled || g_stop || mono_ms() - t0 >= timeout_ms)
            break;
        sleep_ms(1);
    }
    return handled ? handled : g_stop ? -1 : 0;
}

static int f1394_request(void *user, const uint8_t *rec, unsigned len, unsigned ack)
{
    (void)user;
    F.incoming++;
    unsigned q0 = rec[0] | rec[1] << 8 | (unsigned)rec[2] << 16 | (unsigned)rec[3] << 24;
    printf("fw-1394: incoming request tcode %x from %04x (%u bytes, ack %02x):", (q0 >> 4) & 0xf,
           (unsigned)(rec[6] | rec[7] << 8), len, ack);
    for (unsigned i = 0; i < len && i < 32; i++)
        printf(" %02x", rec[i]);
    printf("%s\n", len > 32 ? " .." : "");
    return 0;   /* the core's default: a write response is owed when acked pending */
}

/* alt 3, PA3 low, the dv image, events held while streams are off (55 = 03: + fault notices), streams on */
static int f1394_stream_on(void)
{
    devctx_t *d = F.d;
    if (F.streaming)
        return 0;
    int rc = libusb_set_interface_alt_setting(d->dev.handle, PINNACLE_INTERFACE_NUM, 3);
    if (rc) {
        printf("fw-1394: SET_INTERFACE 3: %s\n", libusb_error_name(rc));
        return -1;
    }
    if (pinnacle_fx2fw_line(F.c, FX2FW_LINE_FPGA_BLK, FX2FW_LEVEL_LOW, NULL) != PINNACLE_FX2FW_OK) {
        printf("fw-1394: PA3 low failed\n");
        return -1;
    }
    uint8_t id[4] = { 0 };
    int rd = pinnacle_fx2fw_i2c_read(F.c, PINNACLE_FPKT_I2C, (const uint8_t[]){ 0 }, 1, id, 4) == PINNACLE_FX2FW_OK;
    char why[240];
    int r = pin_image_running_check(-1, rd, id, PIN_FPKT_DESIGN_DV, why, sizeof(why));
    if (r != PIN_RUNNING_OK) {
        fw_refuse("fw-1394", r, why, PIN_FPKT_DESIGN_DV, NULL);
        return -1;
    }
    d->f.dev = &d->dev;
    d->f.magic = id[0];
    d->f.design = id[1];
    d->f.version = id[2];
    d->f.revision = id[3];
    d->fw = F.c;
    if (rs_wr(d, 0x55, 0x03) != 0 || rs_wr(d, PIN_FPKT_REG_FX2, 0) != 0)
        return -1;

    memset(&F.sc, 0, sizeof(F.sc));
    pin_fpkt_config_t pc;
    memset(&pc, 0, sizeof(pc));
    pc.expect_design = PIN_FPKT_DESIGN_DV;
    pc.endpoints = 2;
    pc.timeout_ms = 1000;
    pc.on_record = on_record;
    pc.user = &F.sc;
    F.sc.on_record_extra = f1394_on_record;
    if (!(F.sc.p = pin_fpkt_new(&pc)))
        return -1;
    pthread_mutex_init(&F.sc.mu, NULL);
    g_fq_head = g_fq_tail = 0;
    g_fq_over = 0;
    F.lost_seen = 0;
    memset(&F.u, 0, sizeof(F.u));
    F.u.d = d;
    F.u.c = &F.sc;
    F.u.cfg.transfers = F.transfers ? F.transfers : 64;
    F.u.cfg.transfer_bytes = 512;          /* a read completes per packet: records reach the stack at once */
    F.u.cfg.stall_ms = F.stall_ms;         /* fw-dv-capture --pause-ms */
    F.u.cfg.stall_every_ms = F.stall_every_ms;
    F.u.cfg.tick = on_tick;
    F.u.cfg.ring_bytes = (size_t)g_ring_mb << 20;   /* parsing and files on a worker (--ring-mb) */
    g_stop = 0;
    pthread_create(&F.ut, NULL, usb_main, &F.u);
    F.streaming = 1;
    sleep_ms(100);
    if (rs_wr(d, PIN_FPKT_REG_CTRL, 0) || pinnacle_fx2fw_fifo_reset(F.c) != PINNACLE_FX2FW_OK ||
        rs_wr(d, PIN_FPKT_REG_CTRL, PIN_FPKT_CTRL_STREAMS)) {
        printf("fw-1394: cannot start the streams\n");
        return -1;
    }
    printf("fw-1394: dv image (format %u, HDL revision %u), alt 3, PA3 low, streams on\n", id[2], id[3]);
    return 0;
}

static void f1394_stream_off(void)
{
    if (!F.streaming)
        return;
    int stop = g_stop;
    rs_wr(F.d, PIN_FPKT_REG_CTRL, 0);
    sleep_ms(50);
    g_stop = 1;
    /* bounded: the read loop returns within ~2 s of the stop even with stuck transfers (pinnacle_fpkt
     * PINNACLE_FPKT_CANCEL_MS); if it still has not, the thread is abandoned (the tool exits anyway) */
    uint64_t tj = mono_ms();
    while (!F.u.done && mono_ms() - tj < 5000)
        sleep_ms(10);
    if (!F.u.done) {
        printf("fw-1394: the USB reader did not stop within 5 s: abandoned (stream statistics as far as known)\n");
        pthread_detach(F.ut);
        pthread_mutex_lock(&F.sc.mu);
        F.last_stats = *pin_fpkt_stats(F.sc.p);
        F.have_last_stats = 1;
        pthread_mutex_unlock(&F.sc.mu);
        F.streaming = 0;            /* F.sc.p stays allocated: the abandoned thread may still use it */
        g_stop = stop;
        return;
    }
    pthread_join(F.ut, NULL);
    g_stop = stop;
    if (F.u.stats.stuck_transfers)
        printf("fw-1394: %u USB read(s) never completed after their cancellation (left behind)\n",
               F.u.stats.stuck_transfers);
    pin_fpkt_flush(F.sc.p);
    F.last_stats = *pin_fpkt_stats(F.sc.p);
    F.have_last_stats = 1;
    int bad = print_stats(pin_fpkt_stats(F.sc.p), stdout);
    uint8_t ev[2] = { 0, 0 };
    rs_rd(F.d, 0x90, ev, 2);
    printf("fw-1394: streams off%s; events the image discarded (90) %u, queue overflows %lu\n",
           bad ? " (stream errors above)" : "", ev[0] | ev[1] << 8, g_fq_over);
    pin_fpkt_free(F.sc.p);
    pthread_mutex_destroy(&F.sc.mu);
    F.sc.p = NULL;
    F.streaming = 0;
}

static void f1394_print_stats(const char *tag)
{
    p1394_tunnel_t *t = &F.t;
    printf("fw-1394 %s: entries %lu (failed %lu, cycle errors %lu, grant timeouts %lu), events %lu (stale %lu, "
           "type 3 dropped %lu, unknown %lu), AR req %lu / %lu errors, AR rsp %lu / %lu errors, notices %lu "
           "(faults %lu, last %02x), keep-alive reads %lu, bus resets %u, incoming requests %lu\n",
           tag, t->entries, t->entry_failures, t->cycle_errors, t->gnt_timeouts, t->events, t->stale_events,
           t->events_type3_dropped, t->unknown_writes, t->ar[0].packets, t->ar[0].errors, t->ar[1].packets,
           t->ar[1].errors, t->notices, t->fault_notices, t->last_fault, t->keepalives, F.l.bus_resets, F.incoming);
}

static void f1394_print_topology(void)
{
    const uint32_t *q;
    unsigned n;
    p1394_selfids_t s;
    printf("fw-1394: node %u of %d, generation %d\n", F.l.local_node & 0x3f, F.l.node_count, F.l.bus_generation);
    if (p1394_tunnel_ops.self_ids(&F.l, &q, &n) != 0) {
        printf("fw-1394: no self-IDs\n");
        return;
    }
    int ok = p1394_selfid_parse(q, n, &s) == 0;
    printf("fw-1394: self-IDs (%u quadlets%s):", n, ok ? "" : ", NOT consistent");
    for (unsigned i = 0; i < n && i < 32; i++)
        printf(" %08x", q[i]);
    printf("\n");
    static const char *sp[] = { "S100", "S200", "S400", "S?" };
    static const char *pst[] = { "-", "off", "parent", "child" };
    for (int i = 0; i < s.node_count; i++) {
        printf("  node %d%s%s: link %s, contender %u, %s, ports", i, i == (int)(F.l.local_node & 0x3f) ? " (us)" : "",
               i == s.root ? " root" : "", s.node[i].link_active ? "on" : "off", s.node[i].contender,
               sp[s.node[i].speed & 3]);
        for (unsigned p = 0; p < s.node[i].nports && p < 16; p++)
            printf(" %s", pst[s.node[i].ports[p] & 3]);
        printf("\n");
    }
    printf("  root %d, IRM %d, gap count %d%s\n", s.root, s.irm, s.gap_count, s.consistent_gap ? "" : " (not consistent)");
}

static int f1394_up(void)
{
    devctx_t *d = F.d;
    if (F.up)
        return 0;
    if (f1394_stream_on() != 0)
        return -1;
    uint32_t sh = 0, sl = 0, gh, gl;
    if (pinnacle_read_guid(&d->dev, &sh, &sl) != PINNACLE_OK)
        printf("fw-1394: no GUID from the firmware's info block: the fallback GUID is used\n");
    p1394_init(&F.l, &d->dev);
    p1394_tunnel_i2c_t bus;
    p1394_tunnel_io_t io;
    p1394_tunnel_i2c_fx2fw(&bus, F.c);
    p1394_tunnel_io_i2c(&io, &F.s, &bus);
    io.poll = f1394_poll;
    p1394_tunnel_config_t cfg;
    p1394_tunnel_config_default(&cfg);
    cfg.phy_disable_ports = 0;        /* round 4: no port disabled (the socket is on port 0) */
    p1394_tunnel_attach(&F.l, &F.t, &io, &cfg);
    p1394_set_request_handler(&F.l, f1394_request, NULL);
    p1394_tunnel_stream_loss(&F.l);   /* events from before: resync at the first type 2 */
    p1394_tunnel_guid(&d->dev, &gh, &gl);
    uint64_t t0 = mono_ms();
    int rc = p1394_link_init(&F.l);
    printf("fw-1394: link_init %s in %llu ms (%s)\n", rc ? "FAILED" : "ok", (unsigned long long)(mono_ms() - t0),
           F.l.step ? F.l.step : "");
    uint8_t r3[4] = { 0 }, off = 0;
    rs_rd(d, 0x3c, r3, 4);
    rs_rd(d, 0x3b, &off, 1);
    printf("fw-1394: image 3c-3f %02x %02x %02x %02x, 3b %02x\n", r3[0], r3[1], r3[2], r3[3], off);
    if (rc) {
        f1394_print_stats("link_init failed");
        return -1;
    }
    F.up = 1;
    F.resets_seen = F.l.bus_resets;
    char snb[48];
    printf("fw-1394: GUID %08x %08x (S/N %s; vendor driver order, halves swapped against IEEE; stored %08x%08x)%s\n", F.t.guid_hi, F.t.guid_lo,
           F.t.guid_locked ? "foreign" : sn_ieee(F.t.guid_lo, F.t.guid_hi, snb, sizeof(snb)), sh, sl,
           F.t.guid_locked ? "" : ", published");
    if (F.t.guid_locked)
        printf("fw-1394: WARNING: the FW3226 keeps GUID %08x %08x from an earlier writer (ours: %08x %08x); "
               "`fw-power cycle`, `fw-fpga-load dv.rbf`, then again\n", F.t.guid_hi, F.t.guid_lo, gh, gl);
    f1394_print_topology();
    f1394_print_stats("after link_init");
    return 0;
}

/* link off (linkEnable, LPS), the PCI layer off, streams off */
static void f1394_end(void)
{
    if (F.up) {
        f1394_print_stats("end");
        p1394_reg_write(&F.l, P1394_OHCI_HC_CONTROL_CLEAR, P1394_HC_LINK_ENABLE);
        p1394_reg_write(&F.l, P1394_OHCI_HC_CONTROL_CLEAR, P1394_HC_LPS);
        p1394_tunnel_ctl(&F.t, 0);
        F.up = 0;
    }
    if (F.streaming) {
        rs_wr(F.d, 0x3b, 0);   /* the layer off (also if link_init stopped half-way) */
        f1394_stream_off();
    }
}

/* Waits ms while serving the bus: pump (keep-alive included), owed write responses, bus resets. */
static void f1394_service(unsigned ms)
{
    uint64_t t0 = mono_ms(), tl = t0;
    while (!g_stop && mono_ms() - t0 < ms) {
        if (p1394_pump(&F.l, 50) < 0)
            break;
        if (F.l.n_owed) {
            int n = F.l.n_owed;
            uint64_t a0 = mono_ms();
            p1394_answer_owed(&F.l);
            printf("fw-1394: answered %d owed write response(s) in %llu ms\n", n, (unsigned long long)(mono_ms() - a0));
        }
        if (F.l.bus_resets != F.resets_seen) {
            F.resets_seen = F.l.bus_resets;
            int tr = p1394_read_topology(&F.l);
            printf("fw-1394: bus reset (%u so far): topology %s\n", F.l.bus_resets, tr ? "FAILED" : "read");
            if (!tr)
                f1394_print_topology();
        }
        if (mono_ms() - tl >= 5000) {
            tl = mono_ms();
            f1394_print_stats("idle");
        }
        if (F.t.layer_off)
            break;
    }
}

/* NODE: a node number (0-62, decimal), ffcN (hex), or "other" (the first node that is not us) */
static int f1394_node(const char *s, uint16_t *node)
{
    if (!strcmp(s, "other")) {
        if (F.up) {
            for (int i = 0; i < F.l.node_count; i++)
                if (i != (int)(F.l.local_node & 0x3f)) {
                    *node = (uint16_t)(0xffc0 | i);
                    return 0;
                }
            printf("fw-1394: no other node on the bus\n");
            return -1;
        }
        return 0;   /* argument check before the link is up */
    }
    char *e;
    unsigned long v = strtoul(s, &e, 0);
    if (*e == 0 && v < 63) {
        *node = (uint16_t)(0xffc0 | v);
        return 0;
    }
    v = strtoul(s, &e, 16);
    if (*e == 0 && (v & 0xffc0) == 0xffc0 && (v & 0x3f) < 63) {
        *node = (uint16_t)v;
        return 0;
    }
    return -1;
}

/* argument check: up | rom NODE | avc NODE BYTE.. | idle SECS | reset */
static int f1394_args(const char **pos, int npos)
{
    uint16_t n;
    if (npos == 1 && (!strcmp(pos[0], "up") || !strcmp(pos[0], "reset")))
        return 0;
    if (npos == 2 && !strcmp(pos[0], "rom") && f1394_node(pos[1], &n) == 0)
        return 0;
    if (npos == 2 && !strcmp(pos[0], "idle") && atof(pos[1]) > 0)
        return 0;
    if (npos >= 3 && npos <= 2 + 128 && !strcmp(pos[0], "avc") && f1394_node(pos[1], &n) == 0) {
        for (int i = 2; i < npos; i++) {
            unsigned b;
            if (parse_hex(pos[i], 0xff, &b))
                return -1;
        }
        return 0;
    }
    return -1;
}

static int f1394_cmd(const opts_t *o, const char **pos, int npos)
{
    if (f1394_up() != 0)
        return EXIT_DEVICE;
    const char *op = pos[0];
    uint16_t node = 0;
    if (!strcmp(op, "up"))
        return EXIT_OK;
    if (!strcmp(op, "idle")) {
        f1394_service((unsigned)(atof(pos[1]) * 1000));
        f1394_print_stats("after idle");
        return F.t.layer_off ? EXIT_DEVICE : EXIT_OK;
    }
    if (!strcmp(op, "reset")) {
        int br = p1394_bus_reset(&F.l);
        p1394_sleep_ms(20);
        while (p1394_pump(&F.l, 20) > 0)
            ;
        int tr = br ? -1 : p1394_read_topology(&F.l);
        F.resets_seen = F.l.bus_resets;
        printf("fw-1394: bus reset %s, topology %s\n", br ? "FAILED" : "sent", tr ? "FAILED" : "read");
        if (!tr)
            f1394_print_topology();
        return br || tr ? EXIT_DEVICE : EXIT_OK;
    }
    while (p1394_pump(&F.l, 0) > 0)
        ;
    if (F.l.bus_resets != F.resets_seen) {   /* a reset since the last line: our node ID may have changed */
        F.resets_seen = F.l.bus_resets;
        int tr = p1394_read_topology(&F.l);
        printf("fw-1394: bus reset (%u so far): topology %s\n", F.l.bus_resets, tr ? "FAILED" : "read");
        if (!tr)
            f1394_print_topology();
    }
    if (f1394_node(pos[1], &node) != 0)
        return EXIT_DEVICE;
    if (node == F.l.local_node)
        printf("fw-1394: note: %04x is our own node\n", node);
    if (!strcmp(op, "rom")) {
        unsigned want = o->have_len && o->len ? o->len : P1394_ROM_WORDS;
        static uint32_t q[256];
        if (want > 256)
            want = 256;
        unsigned ok = 0;
        uint64_t t0 = mono_ms();
        for (; ok < want && !g_stop; ok++)
            if (p1394_read_quadlet(&F.l, node, P1394_CSR_CONFIG_ROM + 4 * ok, &q[ok]) != 0) {
                printf("fw-1394: read of quadlet %u failed (xferStatus event %02x)\n", ok, (unsigned)F.l.at_evt & 0xff);
                break;
            }
        printf("fw-1394: config ROM of %04x: %u / %u quadlets in %llu ms\n", node, ok, want,
               (unsigned long long)(mono_ms() - t0));
        for (unsigned i = 0; i < ok; i++)
            printf("%s%08x%s", i % 8 ? " " : "  ", q[i], i % 8 == 7 || i + 1 == ok ? "\n" : "");
        if (ok >= 5) {
            char snb[48];
            /* our boxes publish the vendor driver's order (halves swapped, p1394_tunnel_guid): the OUI is in the
             * second word; any other node (a camera) is IEEE */
            int ours = (q[4] >> 8) == 0x00308du && (q[3] >> 8) != 0x00308du;
            printf("fw-1394: bus info block: GUID %08x %08x (S/N %s), node vendor id %06x%s\n", q[3], q[4],
                   ours ? sn_ieee(q[4], q[3], snb, sizeof(snb)) : sn_ieee(q[3], q[4], snb, sizeof(snb)),
                   ours ? q[4] >> 8 : q[3] >> 8, ours ? " (vendor driver order)" : "");
            uint32_t exp[P1394_ROM_WORDS];
            unsigned eq = 0, cmp = ok < P1394_ROM_WORDS ? ok : P1394_ROM_WORDS;
            p1394_config_rom_build(exp, q[3], q[4], 0);
            for (unsigned i = 0; i < cmp; i++)
                eq += q[i] == exp[i];
            printf("fw-1394: %u / %u quadlets equal to our ROM for that GUID (p1394_config_rom_build)\n", eq, cmp);
            uint32_t vid = 0, mid = 0;
            char vn[64] = "", mn[64] = "";
            int ir = p1394_read_identity(&F.l, node, &vid, &mid, vn, sizeof vn, mn, sizeof mn);
            printf("fw-1394: identity %s: vendor %06x '%s', model %06x '%s'\n", ir ? "FAILED" : "read", vid, vn, mid, mn);
        }
        return ok == want ? EXIT_OK : EXIT_DEVICE;
    }
    /* avc */
    uint8_t cmd[128], resp[512];
    unsigned n = 0;
    for (int i = 2; i < npos; i++) {
        unsigned b;
        parse_hex(pos[i], 0xff, &b);
        cmd[n++] = (uint8_t)b;
    }
    uint64_t t0 = mono_ms();
    int r = p1394_avc(&F.l, node, cmd, n, resp, sizeof resp, 1000);
    printf("fw-1394: AV/C to %04x (%u bytes):", node, n);
    if (r < 0) {
        printf(" no response after %llu ms (the FCP write's xferStatus event %02x: 11 complete, 12 pending)\n",
               (unsigned long long)(mono_ms() - t0), (unsigned)F.l.at_evt & 0xff);
        return EXIT_CHECK;
    }
    printf(" response after %llu ms:", (unsigned long long)(mono_ms() - t0));
    for (int i = 0; i < r; i++)
        printf(" %02x", resp[i]);
    printf("\n");
    return EXIT_OK;
}

/* ------------------------------------------------------------------ fw-dv-capture (phase 2: IR into the dv image) */

/* DV / HDV capture with the dv image (HDL revision 3, docs/handoff/phase2-dv-capture.md), one process:
 * the fw-1394 link (f1394_up: alt 3, PA3 low, streams on, link_init), the source on its oPCR[0]
 * (p1394_find_camera / p1394_connect, as the app's pinnacle_stream_start), p1394_ir_start on its
 * channel (else 63), AV/C PLAY / STOP through pin_deck. The image's records of stream 1 go, in the
 * stream thread (F.sc.mu held), through pin_dvrec into PATH.dv (whole DIF frames, missing blocks
 * zero-filled: what the app's raw DV sink writes) / PATH.m2t (188-byte TS packets); a stream-1 loss
 * on USB (pin_fpkt lost / FPGA-dropped / framing) is reported to pin_dvrec before the next record.
 * The main thread serves the bus (pump, owed responses, bus resets, keep-alive) and once a second
 * reads the parser's status (99 desync, 9a) and the IR ContextControl (dead / not running: the
 * context is restarted, pin_dvrec reset). --raw: register 98 b2 instead; the FW3226's raw writes come
 * back as events (stream 0), p1394_tunnel_t.ir_raw_fn hands each quadlet to the dump file and the
 * decoder (pin_dvcap_raw). Ctrl-C ends the capture cleanly (its own flag: the bus stays served). */

typedef struct {
    pin_dvrec_t *rec;
    char base[1024];              /* output path without extension; "" = nothing written */
    FILE *fdv, *fts;
    int write_error;
    uint64_t dv_bytes, ts_bytes, frames_written;
    int fmt;                      /* last CIP format (FORMAT event), -1 none */
    uint64_t s1_bad_seen;         /* stream-1 lost + dropped + framing errors already reported */
    uint64_t first_ms, last_ms;   /* first / last stream-1 record */
    unsigned printed;
    uint64_t t0;
    /* raw mode (main thread) */
    pin_dvcap_raw_t *raw;
    FILE *fraw;
    unsigned dump, odd_printed;
} dvcap_t;

static dvcap_t *g_dvc;
static volatile int g_dvc_stop;
/* Ctrl-C: 1st ends the capture cleanly (the bus stays served while IR, deck and plug are released);
 * 2nd also stops the USB reader and every wait (g_stop); 3rd exits at once */
static void dvc_on_signal(int sig)
{
    (void)sig;
    if (g_dvc_stop >= 2)
        _Exit(130);
    if (g_dvc_stop++)
        g_stop = 1;
}

static double dvc_t(const dvcap_t *x) { return (double)(mono_ms() - x->t0) / 1000.0; }

static FILE *dvc_open(dvcap_t *x, const char *ext)
{
    char path[1100];
    snprintf(path, sizeof(path), "%s.%s", x->base, ext);
    FILE *f = pin_fs_fopen(path, "wb");
    if (!f) {
        perror(path);
        x->write_error = 1;
        return NULL;
    }
    setvbuf(f, NULL, _IOFBF, 4 << 20);
    printf("%6.2f s  writing %s\n", dvc_t(x), path);
    return f;
}

/* pin_dvrec callbacks: stream thread */
static void dvc_on_frame(void *user, const uint8_t *frame, unsigned len, unsigned missing, unsigned flags)
{
    dvcap_t *x = user;
    (void)missing;
    (void)flags;
    if (!x->base[0] || x->write_error || (!x->fdv && !(x->fdv = dvc_open(x, "dv"))))
        return;
    if (fwrite(frame, 1, len, x->fdv) != len)
        x->write_error = 1;
    x->dv_bytes += len;
    x->frames_written++;
}

static void dvc_on_ts(void *user, const uint8_t *ts, uint32_t sph)
{
    dvcap_t *x = user;
    (void)sph;
    if (!x->base[0] || x->write_error || (!x->fts && !(x->fts = dvc_open(x, "m2t"))))
        return;
    if (fwrite(ts, 1, PIN_DVREC_TS_PACKET, x->fts) != PIN_DVREC_TS_PACKET)
        x->write_error = 1;
    x->ts_bytes += PIN_DVREC_TS_PACKET;
}

static void dvc_on_event(void *user, const pin_dvrec_event_t *ev)
{
    dvcap_t *x = user;
    const pin_dvrec_cip_t *c = &ev->cip;
    if (ev->kind == PIN_DVREC_EV_FORMAT)
        x->fmt = (int)c->fmt;
    if (x->printed >= 40) {
        if (x->printed++ == 40)
            printf("%6.2f s  (further pin_dvrec events are counted only)\n", dvc_t(x));
        return;
    }
    x->printed++;
    unsigned long long r = (unsigned long long)ev->record;
    switch (ev->kind) {
    case PIN_DVREC_EV_FORMAT:
        printf("%6.2f s  format: FMT %02x (%s), FDF %02x%s, DBS %u, FN %u, SPH %u, SID %u, DBC %u (record %llu)\n",
               dvc_t(x), c->fmt, c->fmt == PIN_DVREC_FMT_DV ? "DV" : c->fmt == PIN_DVREC_FMT_MPEG2TS ? "MPEG-2 TS" : "?",
               c->fdf, c->fmt == PIN_DVREC_FMT_DV ? ((c->fdf & 0x80) ? " 625/50" : " 525/60") : "", c->dbs, c->fn, c->sph,
               c->sid, c->dbc, r);
        break;
    case PIN_DVREC_EV_DBC_BREAK:
        if (ev->bus_reset)
            printf("%6.2f s  gap after the bus reset (not a loss): DBC +%u mod 256%s%llu packet(s), %u whole frame(s) "
                   "not received (record %llu, DBC now %u)\n", dvc_t(x), ev->blocks_lost, ev->resolved ? ", " : ", not resolved; ",
                   (unsigned long long)ev->packets_lost, ev->frames_lost, r, c->dbc);
        else if (ev->resolved)
            printf("%6.2f s  DBC break: %llu packet(s) lost on the 1394 side (DBC +%u mod 256), %u whole frame(s) "
                   "(record %llu, DBC now %u)\n", dvc_t(x), (unsigned long long)ev->packets_lost, ev->blocks_lost,
                   ev->frames_lost, r, c->dbc);
        else
            printf("%6.2f s  DBC break: %u data block(s) lost on the 1394 side, mod 256 (record %llu, DBC now %u)\n",
                   dvc_t(x), ev->blocks_lost, r, c->dbc);
        break;
    case PIN_DVREC_EV_BAD_STATUS:
        printf("%6.2f s  record type 3: the previous packet was bad (xferStatus / cut by an overflow): its blocks "
               "dropped (record %llu)\n", dvc_t(x), r);
        break;
    case PIN_DVREC_EV_USB_LOSS:
        printf("%6.2f s  USB-side loss on stream 1: DBC unknown until the next full CIP\n", dvc_t(x));
        break;
    case PIN_DVREC_EV_BYTE_ORDER:
        printf("%6.2f s  CIP with swapped EOH bits (record %llu): the payload byte order is wrong\n", dvc_t(x), r);
        break;
    default:
        printf("%6.2f s  bad record: type %u, %u bytes (record %llu)\n", dvc_t(x), ev->rtype, ev->len, r);
        break;
    }
}

/* F.iso_fn: stream thread, F.sc.mu held */
static void dvc_on_iso(void *user, unsigned stream, unsigned rtype, const uint8_t *p, unsigned len)
{
    dvcap_t *x = user;
    const pin_fpkt_stream_stats_t *s = &pin_fpkt_stats(F.sc.p)->stream[PIN_FPKT_ST_ISO];
    uint64_t bad = s->lost + s->dropped + s->framing_errors;
    if (bad != x->s1_bad_seen) {
        x->s1_bad_seen = bad;
        pin_dvrec_loss(x->rec);
    }
    x->last_ms = mono_ms();
    if (!x->first_ms)
        x->first_ms = x->last_ms;
    pin_dvrec_on_record(x->rec, stream, rtype, p, len);
}

/* raw mode: main thread (the pump) */
static void dvc_raw_packet(void *user, const pin_dvcap_raw_packet_t *p)
{
    dvcap_t *x = user;
    int odd = p->truncated || p->event != 0x11 || !p->run || p->header_swapped ||
              (p->len > 8 && p->cip_rc != 0) || p->fill_at >= 0;
    if (!p->truncated && p->index < x->dump) {
        pin_dvcap_raw_packet_print(stdout, p);
    } else if (odd && x->odd_printed < 12) {
        x->odd_printed++;
        pin_dvcap_raw_packet_print(stdout, p);
    }
}

static void dvc_raw_fn(void *user, uint32_t off, uint32_t data)
{
    dvcap_t *x = user;
    if (x->fraw)
        pin_dvcap_dump_quadlet(x->fraw, off, data);
    pin_dvcap_raw_feed(x->raw, off, data);
}

static void dvc_async_loss(void)
{
    dvcap_t *x = g_dvc;
    if (x && x->raw) {
        if (x->fraw)
            pin_dvcap_dump_gap(x->fraw);
        pin_dvcap_raw_gap(x->raw);
    }
}

static void dvc_print_opcr(const char *what, uint32_t v)
{
    printf("fw-dv-capture: %s %08x (on-line %u, broadcast %u, point-to-point %u, channel %u, rate S%u, payload %u "
           "quadlets)\n", what, v, v >> 31, (v >> 30) & 1, (v >> 24) & 0x3f, (v >> 16) & 0x3f, 100u << ((v >> 14) & 3),
           v & 0x3ff);
}

/* the source's GUID, for finding it again after a bus reset (dvc_bus_reset) */
static int g_dvc_have_guid;
static uint32_t g_dvc_guid_hi, g_dvc_guid_lo;

/* The source: --node, else the first other node with an oMPR; connected on its oPCR[0] (else the
 * oPCR read for its channel). *node = 0: none. */
static void dvc_source(const opts_t *o, uint16_t *node, int *connected, uint32_t *opcr, int *have_opcr)
{
    uint32_t ompr = 0;
    *node = 0;
    *connected = *have_opcr = 0;
    *opcr = 0;
    g_dvc_have_guid = 0;
    if (o->node) {
        if (f1394_node(o->node, node) != 0) {
            printf("fw-dv-capture: --node %s: no such node\n", o->node);
            *node = 0;
            return;
        }
        if (p1394_read_quadlet(&F.l, *node, P1394_CSR_OMPR, &ompr) != 0)
            printf("fw-dv-capture: node %04x has no oMPR (not an AV/C output device?)\n", *node);
    } else if (p1394_find_camera(&F.l, node, &ompr) != 0) {
        printf("fw-dv-capture: no other node answers an oMPR read: no source; listening anyway\n");
        *node = 0;
        return;
    }
    uint32_t vid = 0, mid = 0;
    char vn[64] = "", mn[64] = "";
    p1394_read_identity(&F.l, *node, &vid, &mid, vn, sizeof vn, mn, sizeof mn);
    printf("fw-dv-capture: source node %u (%04x): vendor %06x '%s', model %06x '%s', oMPR %08x\n", *node & 0x3f, *node,
           vid, vn, mid, mn, ompr);
    g_dvc_have_guid = p1394_node_guid(&F.l, *node, &g_dvc_guid_hi, &g_dvc_guid_lo) == 0;
    if (g_dvc_have_guid)
        printf("fw-dv-capture: source GUID %08x %08x\n", g_dvc_guid_hi, g_dvc_guid_lo);
    else
        printf("fw-dv-capture: the source's GUID cannot be read (after a bus reset its old node ID is used)\n");
    if (p1394_connect(&F.l, *node, opcr) == 0) {
        *connected = *have_opcr = 1;
        dvc_print_opcr("connected on oPCR[0], now", *opcr);
    } else if (p1394_read_quadlet(&F.l, *node, P1394_CSR_OPCR(0), opcr) == 0) {
        *have_opcr = 1;
        dvc_print_opcr("connecting FAILED; oPCR[0]", *opcr);
    } else {
        printf("fw-dv-capture: oPCR[0] of %04x cannot be read\n", *node);
    }
}

static void dvc_deck(uint16_t node, pin_deck_cmd_t cmd, const char *name)
{
    uint8_t resp[64];
    int rl = 0;
    uint64_t t0 = mono_ms();
    pin_status_t st = pin_deck_cmd_sync(&F.l, node, cmd, resp, sizeof resp, &rl);
    printf("fw-dv-capture: AV/C %s to %04x: %s after %llu ms (%s)", name, node, st == PIN_OK ? "accepted" : "FAILED",
           (unsigned long long)(mono_ms() - t0), pin_deck_answer_name(resp, st == PIN_OK || rl > 0 ? rl : 0));
    for (int i = 0; i < rl && i < 8; i++)
        printf(" %02x", resp[i]);
    printf("\n");
}

/* a bus reset during the capture: the topology again, and our connection re-established on the
 * source found again by its GUID (p1394_restore_connection, as the app's pin_dvlink: IEC 61883-1,
 * within 1 s). The source gone or the restore failed: *connected = 0, so the end never releases a
 * plug we no longer own. *node follows the source (deck commands go there). */
static void dvc_bus_reset(uint16_t *node, int *connected)
{
    F.resets_seen = F.l.bus_resets;
    /* the stream's gap that follows is the reset's (the talker stops until the connection is made
     * again): pin_dvrec counts it apart from loss */
    if (g_dvc) {
        pthread_mutex_lock(&F.sc.mu);
        pin_dvrec_bus_reset(g_dvc->rec);
        pthread_mutex_unlock(&F.sc.mu);
    }
    int tr = p1394_read_topology(&F.l);
    printf("fw-dv-capture: bus reset (%u so far): topology %s, %d node(s)\n", F.l.bus_resets, tr ? "FAILED" : "read",
           F.l.node_count);
    if (!*connected || !*node)
        return;
    uint16_t was = *node;
    uint32_t cur = 0;
    int kept = 0;
    int r = p1394_restore_connection(&F.l, g_dvc_have_guid, g_dvc_guid_hi, g_dvc_guid_lo, node, &cur, &kept);
    if (r == -1) {
        printf("fw-dv-capture: the source (GUID %08x %08x) is no longer on the bus: no connection to restore\n",
               g_dvc_guid_hi, g_dvc_guid_lo);
        *connected = 0;
        *node = 0;
        return;
    }
    if (r != 0) {
        printf("fw-dv-capture: re-establishing the connection on %04x FAILED\n", *node);
        *connected = 0;
        return;
    }
    if (*node != was)
        printf("fw-dv-capture: the source moved from node %u to %u\n", was & 0x3f, *node & 0x3f);
    dvc_print_opcr(kept ? "connection kept by the device, oPCR[0]" : "connection re-established, oPCR[0]", cur);
}

#define DVC_TRANSFERS     256u   /* x 512 bytes per endpoint */
#define DVC_POLL_MS       100u   /* parser status (99 / 9a / 9b) */

static int fw_dv_capture(devctx_t *d, pinnacle_fx2fw_t *c, opts_t *o)
{
    int code = EXIT_OK, raw = o->raw != NULL, started = 0, connected = 0, have_opcr = 0;
    double secs = o->have_secs ? o->secs : raw ? 0.2 : 10.0;
    uint16_t node = 0;
    uint32_t opcr = 0;
    pin_dvcap_wd_t wd;
    memset(&wd, 0, sizeof(wd));
    uint64_t t_start = 0, t_end = 0;

    /* 1. the image (manifest / lint gated in fw_args); without IMAGE the running dv, or the shipped dv
     * loaded when another image runs (owner 2026-12-19) */
    if (o->image && (code = fw_fpga_load(d, c, o)) != EXIT_OK)
        return code;
    if (!o->image && !o->any_design) {
        char why[240];
        int r = fw_running(c, PIN_FPKT_DESIGN_DV, NULL, why, sizeof(why));
        if (r != PIN_RUNNING_OK && (code = fw_autoload(d, c, PIN_FPKT_DESIGN_DV, "fw-dv-capture", r, why)) != EXIT_OK)
            return code;
    }
    dvcap_t *x = calloc(1, sizeof(*x));
    if (!x)
        return EXIT_DEVICE;
    x->fmt = -1;
    x->dump = o->dump ? o->dump : raw ? 8 : 0;
    if (o->out && !raw) {
        snprintf(x->base, sizeof(x->base), "%s", o->out);
        size_t bl = strlen(x->base);
        static const char *const ext[] = { ".dv", ".m2t", ".ts" };
        for (unsigned k = 0; k < 3; k++) {
            size_t el = strlen(ext[k]);
            if (bl > el && !strcmp(x->base + bl - el, ext[k]))
                x->base[bl - el] = 0;
        }
    }
    pin_dvrec_config_t rc;
    memset(&rc, 0, sizeof(rc));
    rc.on_frame = dvc_on_frame;
    rc.on_ts = dvc_on_ts;
    rc.on_event = dvc_on_event;
    rc.user = x;
    if (!(x->rec = pin_dvrec_new(&rc))) {
        free(x);
        return EXIT_DEVICE;
    }
    g_dvc = x;
    g_dvc_stop = 0;
    F.iso_fn = dvc_on_iso;
    F.iso_user = x;
    F.on_async_loss = dvc_async_loss;
    if (o->pause_ms) {
        F.stall_ms = o->pause_ms;
        F.stall_every_ms = 1000;
        F.transfers = o->have_transfers ? o->transfers : 4;   /* the queued reads would absorb a short pause */
    } else {
        /* 256 x 512 bytes per endpoint = 256 KB queued: ~70 ms of DV before the image / FX2 / FW3226
         * buffers (~3.3 ms more) start to fill; a read completes per packet, so latency stays low */
        F.transfers = o->have_transfers ? o->transfers : DVC_TRANSFERS;
    }
    signal(SIGINT, dvc_on_signal);
    signal(SIGTERM, dvc_on_signal);
    x->t0 = mono_ms();

    /* 2. link up (fw-1394 up), the image must have the IR path (revision 3) */
    if (f1394_up() != 0) {
        code = EXIT_DEVICE;
        goto done;
    }
    if (d->f.revision < 3) {
        printf("fw-dv-capture: the running dv image is HDL revision %u: no IR path (revision 3: fpga/dv/out/dv.rbf)\n",
               d->f.revision);
        code = EXIT_DEVICE;
        goto done;
    }
    pthread_mutex_lock(&F.sc.mu);
    F.sc.dump = raw ? 0 : o->dump;
    pthread_mutex_unlock(&F.sc.mu);

    /* 3. the source and the channel */
    dvc_source(o, &node, &connected, &opcr, &have_opcr);
    int why = 0;
    unsigned ch = pin_dvcap_channel(o->channel, have_opcr, opcr, &why);
    printf("fw-dv-capture: channel %u (%s)\n", ch, why == PIN_DVCAP_CH_OVERRIDE ? "--channel"
           : why == PIN_DVCAP_CH_OPCR ? "the source's oPCR[0]" : "broadcast: no on-line oPCR");
    if (why == PIN_DVCAP_CH_OVERRIDE && have_opcr && (opcr >> 31) && ((opcr >> 16) & 0x3f) != ch)
        printf("fw-dv-capture: note: the source's oPCR[0] names channel %u\n", (opcr >> 16) & 0x3f);
    if (o->play && !node)
        printf("fw-dv-capture: --play: no source node: no AV/C\n");

    /* 4. raw mode set-up: the dump, the decoder, the transport's raw hook; PLAY first (the tape runs
     * when the short window opens) */
    if (raw) {
        if (!(x->fraw = pin_fs_fopen(o->raw, "w"))) {
            perror(o->raw);
            code = EXIT_USAGE;
            goto stop;   /* the connection is released there */
        }
        fprintf(x->fraw, "# MarvinFpgaTool fw-dv-capture --raw: dv image raw IR mode (register 98 b2), channel %u, "
                "dv HDL revision %u\n# one line per FW3226 write quadlet into region 2 + 0xF000: OFFSET DATA (hex, "
                "AD[7:0] = the low byte); \"gap\" = events lost. Decode: MarvinFpgaTool dv-raw FILE\n", ch,
                d->f.revision);
        x->raw = malloc(sizeof(*x->raw));
        if (!x->raw) {
            code = EXIT_DEVICE;
            goto stop;
        }
        pin_dvcap_raw_init(x->raw, dvc_raw_packet, x);
        F.t.cfg.ir_raw = 1;
        F.t.ir_raw_fn = dvc_raw_fn;
        F.t.ir_raw_user = x;
        if (o->play && node) {
            dvc_deck(node, PIN_DECK_CMD_PLAY, "PLAY");
            f1394_service(2000);   /* the tape up to speed before the window opens */
        }
    } else {
        F.t.cfg.ir_raw = 0;
    }

    /* 5. IR on */
    if (p1394_ir_start(&F.l, ch) != 0) {
        printf("fw-dv-capture: IR start FAILED (%s): ContextControl %08x\n", F.l.step ? F.l.step : "",
               F.t.ir_ctl_read);
        code = EXIT_DEVICE;
        goto stop;
    }
    started = 1;
    t_start = mono_ms();
    x->t0 = t_start;
    {
        uint8_t s99 = 0, p9a = 0;
        p1394_tunnel_ir_status(&F.l, &s99, &p9a);
        printf("fw-dv-capture: IR context %u on channel %u%s: ContextControl %08x, 99 = %02x, 9a = %02x\n",
               F.t.cfg.ir_context, ch, raw ? " (raw mode)" : "", F.t.ir_ctl_read, s99, p9a);
    }
    if (!raw && o->play && node)
        dvc_deck(node, PIN_DECK_CMD_PLAY, "PLAY");

    /* 6. receive: serve the bus; the parser's status every DVC_POLL_MS, a status line a second (parsed
     * mode). Revision 4 resyncs by itself after a FW3226 IR FIFO overflow (9b counts it); the restart
     * decision (a lasting desync, a dead or a silent context; bounded) is pin_dvcap_wd's. */
    uint64_t tl = mono_ms(), tp = tl, rec_l = 0, data_l = 0;
    pin_dvcap_wd_init(&wd, d->f.revision >= 4, tl);
    {
        pin_dvcap_wd_in_t w0;
        memset(&w0, 0, sizeof(w0));
        w0.now_ms = tl;
        if (!raw)
            w0.regs_ok = p1394_tunnel_ir_status3(&F.l, &w0.s99, &w0.p9a, &w0.r9b) == 0;
        pin_dvcap_wd_poll(&wd, &w0, NULL);
    }
    int bus_reset_sent = 0;
    while (!g_dvc_stop && !g_stop && mono_ms() - t_start < (uint64_t)(secs * 1000)) {
        if (p1394_pump(&F.l, raw ? 5 : 20) < 0 && g_stop)
            break;
        if (F.l.n_owed)
            p1394_answer_owed(&F.l);
        if (o->bus_reset_at > 0 && !bus_reset_sent && mono_ms() - t_start >= (uint64_t)(o->bus_reset_at * 1000)) {
            /* a bus reset from inside the capturing process (round-13 dvout step 8): a second process
             * opening this box would raise PA3 and reset the image's state */
            bus_reset_sent = 1;
            int br = p1394_bus_reset(&F.l);
            printf("fw-dv-capture: --bus-reset-at %.1f: bus reset %s\n", o->bus_reset_at, br ? "FAILED" : "sent");
        }
        if (F.l.bus_resets != F.resets_seen)
            dvc_bus_reset(&node, &connected);
        if (F.t.layer_off) {
            printf("fw-dv-capture: the image's layer went off (41 = %02x): capture ended\n", F.t.status41);
            code = EXIT_DEVICE;
            break;
        }
        uint64_t now = mono_ms();
        if (raw || now - tp < DVC_POLL_MS)
            continue;
        tp = now;
        pthread_mutex_lock(&F.sc.mu);
        pin_dvrec_stats_t rs = *pin_dvrec_stats(x->rec);
        pin_fpkt_stream_stats_t s1 = pin_fpkt_stats(F.sc.p)->stream[PIN_FPKT_ST_ISO];
        int had = x->last_ms != 0;
        pthread_mutex_unlock(&F.sc.mu);
        pin_dvcap_wd_in_t wi;
        memset(&wi, 0, sizeof(wi));
        wi.now_ms = now;
        wi.regs_ok = p1394_tunnel_ir_status3(&F.l, &wi.s99, &wi.p9a, &wi.r9b) == 0;
        wi.records = rs.records;
        wi.had_data = had;
        int second = now - tl >= 1000;
        if (second || pin_dvcap_wd_wants_ctl(&wd, &wi))
            wi.ctl_ok = p1394_reg_read(&F.l, P1394_OHCI_IR_CTX(F.t.cfg.ir_context) + P1394_OHCI_CTX_SET, &wi.ctl) == 0;
        int refused = 0;
        int why = pin_dvcap_wd_poll(&wd, &wi, &refused);
        if (wd.last_resyncs)
            printf("%6.2f s  the image resynced %u time(s) (9b = %02x: a cut packet, FW3226 IR FIFO overflow; the damaged "
                   "packet is flagged, the loss shows as a DBC break)\n", dvc_t(x), wd.last_resyncs, wi.r9b);
        if (second) {
            double dt = (double)(now - tl) / 1000.0;
            printf("%6.1f s  records %llu (%.0f / s), %.3f MB/s, frames %llu (partial %llu, lost %llu), TS %llu | DBC "
                   "breaks %llu (%llu blocks, %llu packets) | USB lost %llu, dropped %llu | 99 %02x 9a %02x 9b %02x, IR "
                   "%08x\n", (double)(now - t_start) / 1000.0, (unsigned long long)rs.records,
                   (double)(rs.records - rec_l) / dt, (double)(rs.data_bytes - data_l) / dt / 1e6,
                   (unsigned long long)rs.frames, (unsigned long long)rs.partial_frames,
                   (unsigned long long)rs.frames_lost, (unsigned long long)rs.ts_packets,
                   (unsigned long long)rs.dbc_breaks, (unsigned long long)rs.blocks_lost,
                   (unsigned long long)rs.packets_lost, (unsigned long long)s1.lost, (unsigned long long)s1.dropped,
                   wi.s99, wi.p9a, wi.r9b, wi.ctl);
            fflush(stdout);
            rec_l = rs.records;
            data_l = rs.data_bytes;
            tl = now;
        }
        if (refused && (wd.refused == 1 || wd.restarts >= wd.max_restarts) && wd.refused <= 3)
            printf("%6.2f s  IR restart due but not done (%s)\n", dvc_t(x), wd.restarts >= wd.max_restarts ?
                   "the automatic restarts are used up" : "the last one was less than 2 s ago");
        if (why == PIN_DVCAP_WD_NONE)
            continue;
        printf("%6.2f s  %s: IR restarted (stop the context, 98 = 0, 1, start)\n", dvc_t(x), pin_dvcap_wd_reason(why));
        p1394_ir_stop(&F.l);
        int rr = p1394_ir_start(&F.l, ch);
        pthread_mutex_lock(&F.sc.mu);
        pin_dvrec_reset(x->rec);   /* the open frame goes out (partial): never merged across the gap */
        pthread_mutex_unlock(&F.sc.mu);
        uint8_t p9a = 0, r9b = 0;
        int ok = p1394_tunnel_ir_status3(&F.l, NULL, &p9a, &r9b) == 0;
        pin_dvcap_wd_restarted(&wd, why, mono_ms(), ok, p9a, r9b);
        if (rr != 0) {
            printf("fw-dv-capture: IR restart FAILED: ContextControl %08x\n", F.t.ir_ctl_read);
            code = EXIT_DEVICE;
            started = 0;
            break;
        }
    }
    t_end = mono_ms();
    if (g_dvc_stop)
        printf("fw-dv-capture: stopped (signal)\n");

stop:
    /* 7. IR off, the deck stopped, the last events drained, the plug released, link and streams off */
    if (started) {
        int sr = p1394_ir_stop(&F.l);
        uint8_t s99 = 0, p9a = 0;
        p1394_tunnel_ir_status(&F.l, &s99, &p9a);
        printf("fw-dv-capture: IR stop %s; 99 = %02x, 9a = %02x\n", sr ? "FAILED" : "ok", s99, p9a);
    }
    if (o->play && node)
        dvc_deck(node, PIN_DECK_CMD_STOP, "STOP (WIND stop)");
    if (raw) {
        uint64_t t0 = mono_ms();
        while (mono_ms() - t0 < 200)
            p1394_pump(&F.l, 10);
        F.t.ir_raw_fn = NULL;
        F.t.cfg.ir_raw = 0;
    }
    if (connected) {
        uint32_t v = 0;
        if (p1394_disconnect(&F.l, node, &v) == 0)
            dvc_print_opcr("released oPCR[0], now", v);
        else
            printf("fw-dv-capture: releasing oPCR[0] FAILED\n");
    }
done:
    f1394_end();
    F.iso_fn = NULL;
    F.on_async_loss = NULL;
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    pin_dvrec_flush(x->rec);
    if (x->fdv && fclose(x->fdv) != 0)
        x->write_error = 1;
    if (x->fts && fclose(x->fts) != 0)
        x->write_error = 1;

    if (raw && x->raw) {
        pin_dvcap_raw_finish(x->raw);
        if (x->fraw && fclose(x->fraw) != 0)
            x->write_error = 1;
        x->fraw = NULL;
        printf("fw-dv-capture: %lu raw quadlets from the transport, dump %s\n", F.t.ir_raw_quadlets, o->raw);
        int ok = pin_dvcap_raw_report(stdout, &x->raw->st);
        printf("RESULT: %s\n", code != EXIT_OK ? "FAILED" : ok ? "raw layout as assumed" : "CHECK (see the answers above)");
        if (code == EXIT_OK && !ok)
            code = EXIT_CHECK;
    } else if (started || t_end) {
        pin_dvcap_sum_in_t in;
        memset(&in, 0, sizeof(in));
        in.ir_resyncs = wd.resyncs;
        in.ir_restarts = wd.restarts;
        in.secs = t_end > t_start ? (double)(t_end - t_start) / 1000.0 : 0;
        in.data_secs = x->last_ms > x->first_ms ? (double)(x->last_ms - x->first_ms) / 1000.0 : 0;
        in.rec = pin_dvrec_stats(x->rec);
        in.ir_restarts_end = pin_dvcap_wd_end_restarts(&wd, in.rec->records);
        if (F.have_last_stats) {
            const pin_fpkt_stream_stats_t *s1 = &F.last_stats.stream[PIN_FPKT_ST_ISO];
            in.s1_packets = s1->packets;
            in.s1_lost = s1->lost;
            in.s1_dropped = s1->dropped;
            in.s1_framing_errors = s1->framing_errors;
            in.s1_records = s1->records;
            in.s1_record_bytes = s1->record_bytes;
            in.s1_pad_bytes = s1->pad_bytes;
            in.usb_bytes = F.last_stats.bytes[0] + F.last_stats.bytes[1];
        }
        pin_dvcap_sum_t s;
        pin_dvcap_summary(&in, x->fmt, &s);
        pin_dvcap_summary_print(stdout, &in, &s);
        if (o->pause_ms)
            printf("fw-dv-capture: forced read pauses: %llu x %u ms (%u x 512-byte reads stay queued: ~%.1f ms of "
                   "DV absorbed by them)\n", (unsigned long long)F.u.stats.stalls, o->pause_ms, F.u.cfg.transfers,
                   2.0 * F.u.cfg.transfers * 512.0 / 3.7e3);
        if (wd.restarts || wd.refused)
            printf("fw-dv-capture: IR restarted %u time(s) (%u desync, %u dead context, %u silent context; %u more due "
                   "but held back: bounded)\n", wd.restarts, wd.restarts_desync, wd.restarts_dead, wd.restarts_silent,
                   wd.refused);
        if (wd.resyncs)
            printf("fw-dv-capture: the image resynced by itself %llu time(s) (register 9b)\n",
                   (unsigned long long)wd.resyncs);
        printf("fw-dv-capture: USB reads queued: %u x 512 bytes per endpoint (~%.0f ms of DV); longest time with no "
               "read queued: EP 0x82 %u ms, EP 0x86 %u ms\n", F.u.cfg.transfers, 2.0 * F.u.cfg.transfers * 512.0 / 3.7e3,
               F.u.stats.max_queue_empty_ms[0], F.u.stats.max_queue_empty_ms[1]);
        if (x->base[0])
            printf("fw-dv-capture: written: %llu DV frame(s) (%llu bytes) to %s.dv, %llu bytes of TS to %s.m2t\n",
                   (unsigned long long)x->frames_written, (unsigned long long)x->dv_bytes, x->base,
                   (unsigned long long)x->ts_bytes, x->base);
        else
            printf("fw-dv-capture: no --out: nothing written\n");
        if (x->write_error)
            printf("fw-dv-capture: writing the output FAILED\n");
        printf("RESULT: %s\n", code != EXIT_OK ? "FAILED" : s.no_data ? "NO DATA (no packet arrived; nothing lost or damaged)"
               : s.clean && !x->write_error ? "OK (no loss, no damage)" : "CHECK (loss or damage above)");
        if (code == EXIT_OK && s.no_data)
            code = EXIT_NODATA;
        else if (code == EXIT_OK && (!s.clean || x->write_error))
            code = EXIT_CHECK;
    }
    g_dvc = NULL;
    free(x->raw);
    pin_dvrec_free(x->rec);
    free(x);
    F.transfers = F.stall_ms = F.stall_every_ms = 0;
    return code;
}

/* dv-raw FILE: a --raw dump decoded offline */
static int cmd_dv_raw(const char *path, const opts_t *o)
{
    FILE *fp = pin_fs_fopen(path, "r");
    if (!fp) {
        perror(path);
        return EXIT_USAGE;
    }
    dvcap_t x;
    memset(&x, 0, sizeof(x));
    x.dump = o->dump ? o->dump : 8;
    pin_dvcap_raw_t *d = malloc(sizeof(*d));
    if (!d) {
        fclose(fp);
        return EXIT_DEVICE;
    }
    pin_dvcap_raw_init(d, dvc_raw_packet, &x);
    char line[256];
    unsigned long bad = 0, ln = 0;
    while (fgets(line, sizeof line, fp)) {
        uint32_t off, q;
        ln++;
        int k = pin_dvcap_dump_parse(line, &off, &q);
        if (k == 1)
            pin_dvcap_raw_feed(d, off, q);
        else if (k == 2)
            pin_dvcap_raw_gap(d);
        else if (k < 0 && bad++ < 3)
            fprintf(stderr, "%s:%lu: not a dump line\n", path, ln);
    }
    fclose(fp);
    pin_dvcap_raw_finish(d);
    int ok = pin_dvcap_raw_report(stdout, &d->st);
    free(d);
    printf("RESULT: %s\n", ok ? "raw layout as assumed" : "CHECK (see the answers above)");
    return ok ? EXIT_OK : EXIT_CHECK;
}

/* the fw-* arguments, checked before the device is opened (also per line of fw-script) */
typedef struct {
    uint8_t bytes[64];
    int nb;
    unsigned a, b;
    int need_ours;
} fw_args_t;

static int fw_args(const char *cmd, opts_t *o, const char **pos, int npos, fw_args_t *x)
{
    uint8_t bytes[64] = { 0 };
    int nb = 0;
    unsigned a = 0, b = 0;
    int need_ours = 1;
    if (!strcmp(cmd, "fw-load")) {
        if (npos) { fprintf(stderr, "error: fw-load takes no arguments (--ihx FILE for a file)\n"); return EXIT_USAGE; }
        if (!o->yes) {
            fprintf(stderr, "fw-load replaces the running FX2 firmware in RAM until the unit is replugged\n"
                    "(the boot EEPROM is not written). Add --yes to do it.\n");
            return EXIT_USAGE;
        }
        if (o->alt_given && (o->alt < 0 || o->alt > 3)) { fprintf(stderr, "error: --alt 0..3\n"); return EXIT_USAGE; }
        need_ours = 0;
    } else if (!strcmp(cmd, "fw-desc-check") || !strcmp(cmd, "fw-probe")) {
        if (npos) { fprintf(stderr, "error: %s takes no arguments\n", cmd); return EXIT_USAGE; }
        need_ours = 0;
    } else if (!strcmp(cmd, "fw-info") || !strcmp(cmd, "fw-ports") || !strcmp(cmd, "fw-fifo-reset") ||
               !strcmp(cmd, "fw-fpga-status") || !strcmp(cmd, "fw-fpga-abort")) {
        if (npos) { fprintf(stderr, "error: %s takes no arguments\n", cmd); return EXIT_USAGE; }
    } else if (!strcmp(cmd, "fw-echo")) {
        if ((nb = fw_hex_list(pos, 0, npos, bytes, 61)) < 0) return EXIT_USAGE;
    } else if (!strcmp(cmd, "fw-port-write")) {
        if (npos < 3 || npos % 3 || npos > 60) { fprintf(stderr, "error: fw-port-write PORT MASK VALUE [..] (hex)\n"); return EXIT_USAGE; }
        if ((nb = fw_hex_list(pos, 0, npos, bytes, 60)) < 0) return EXIT_USAGE;
    } else if (!strcmp(cmd, "fw-line")) {
        if (npos != 2 || fw_line_id(pos[0], &a)) { fprintf(stderr, "error: fw-line LINE LEVEL\n"); return EXIT_USAGE; }
        if (!strcmp(pos[1], "low") || !strcmp(pos[1], "0")) b = FX2FW_LEVEL_LOW;
        else if (!strcmp(pos[1], "high") || !strcmp(pos[1], "1")) b = FX2FW_LEVEL_HIGH;
        else if (!strcmp(pos[1], "float") || !strcmp(pos[1], "2")) b = FX2FW_LEVEL_FLOAT;
        else { fprintf(stderr, "error: LEVEL low|high|float\n"); return EXIT_USAGE; }
    } else if (!strcmp(cmd, "fw-ifclk")) {
        if (npos != 1 || (strcmp(pos[0], "30") && strcmp(pos[0], "48"))) { fprintf(stderr, "error: fw-ifclk 30|48 [--invert]\n"); return EXIT_USAGE; }
        a = (!strcmp(pos[0], "48") ? FX2FW_IFCLK_48MHZ : 0) | (o->invert ? FX2FW_IFCLK_INVERT : 0);
    } else if (!strcmp(cmd, "fw-i2c-wr")) {
        if (npos < 1 || parse_hex(pos[0], 0xff, &a) || (nb = fw_hex_list(pos, 1, npos, bytes, 61)) < 0) {
            fprintf(stderr, "error: fw-i2c-wr ADDR BYTE.. (hex)\n");
            return EXIT_USAGE;
        }
    } else if (!strcmp(cmd, "fw-i2c-rd")) {
        if (npos < 2 || parse_hex(pos[0], 0xff, &a) || parse_hex(pos[1], 61, &b) || !b ||
            (nb = fw_hex_list(pos, 2, npos, bytes, 8)) < 0) {
            fprintf(stderr, "error: fw-i2c-rd ADDR N [WBYTE..] (hex, N 1..3d, up to 8 bytes written)\n");
            return EXIT_USAGE;
        }
    } else if (!strcmp(cmd, "fw-i2c-speed")) {
        if (npos != 1 || (strcmp(pos[0], "100") && strcmp(pos[0], "400"))) { fprintf(stderr, "error: fw-i2c-speed 100|400\n"); return EXIT_USAGE; }
        a = !strcmp(pos[0], "400");
    } else if (!strcmp(cmd, "fw-alt")) {
        if (npos != 1 || parse_hex(pos[0], 3, &a)) { fprintf(stderr, "error: fw-alt N (0..3)\n"); return EXIT_USAGE; }
    } else if (!strcmp(cmd, "fw-power")) {
        if (npos != 1 || fw_power_arg(pos[0]) < 0) {
            fprintf(stderr, "error: fw-power up|down|status|cycle [--off-ms N]\n");
            return EXIT_USAGE;
        }
        if (o->off_ms > 10000) { fprintf(stderr, "error: --off-ms 0..10000\n"); return EXIT_USAGE; }
    } else if (!strcmp(cmd, "fw-stream")) {
        if (npos) { fprintf(stderr, "error: fw-stream takes no arguments\n"); return EXIT_USAGE; }
    } else if (!strcmp(cmd, "fw-aplay-out")) {
        if (npos) { fprintf(stderr, "error: fw-aplay-out takes no arguments\n"); return EXIT_USAGE; }
        if (o->fill && strcmp(o->fill, "pad") && strcmp(o->fill, "lines")) {
            fprintf(stderr, "error: --fill pad|lines\n");
            return EXIT_USAGE;
        }
    } else if (!strcmp(cmd, "fw-acap-capture")) {
        if (npos > 1) { fprintf(stderr, "error: fw-acap-capture [IMAGE.rbf] [options]\n"); return EXIT_USAGE; }
        if ((o->input && strcmp(o->input, "composite") && strcmp(o->input, "svideo")) ||
            (o->coder && strcmp(o->coder, "on") && strcmp(o->coder, "off")) ||
            (o->std_name && strcmp(o->std_name, "pal") && strcmp(o->std_name, "ntsc"))) {
            fprintf(stderr, "error: --input composite|svideo, --coder on|off, --std pal|ntsc\n");
            return EXIT_USAGE;
        }
        if (o->alt_given || o->pa3_low) {
            fprintf(stderr, "error: fw-acap-capture selects alt 3 and lowers PA3 itself\n");
            return EXIT_USAGE;
        }
        if (npos == 1) {
            /* the gates of fw-fpga-load; then only acap (2) or araw (4) */
            o->image = pos[0];
            if (!o->design)
                o->design = fw_design_by_name(o->image);
            if (image_identity(o) != 0 || lint_report(o, 0) != 0)
                return EXIT_USAGE;
            if (o->design != PIN_FPKT_DESIGN_ACAP && o->design != PIN_FPKT_DESIGN_ARAW) {
                fprintf(stderr, "error: %s is not an acap or araw image (design %x)\n", o->image, o->design);
                return EXIT_USAGE;
            }
        }
    } else if (!strcmp(cmd, "fw-fpga-load")) {
        if (npos != 1) { fprintf(stderr, "error: fw-fpga-load IMAGE.rbf\n"); return EXIT_USAGE; }
        o->image = pos[0];
        if (!o->design)
            o->design = fw_design_by_name(o->image);
        if (image_identity(o) != 0)
            return EXIT_USAGE;
        if (!o->design)
            fprintf(stderr, "Design unknown (no --design, no known file name): IFCLK 30 MHz, PRST# held\n");
        if (lint_report(o, o->design == PIN_FPKT_DESIGN_PINMON) != 0)
            return EXIT_USAGE;
        if (o->design == PIN_FPKT_DESIGN_TEST && pciprobe_lint_ok(o->image) != 0)
            return EXIT_USAGE;
        if ((o->design == PIN_FPKT_DESIGN_DV || o->design == FW_DV_OUT_DESIGN) && dv_lint_ok(o->image) != 0)
            return EXIT_USAGE;
    } else if (!strcmp(cmd, "fw-1394")) {
        if (f1394_args(pos, npos) != 0) {
            fprintf(stderr, "error: fw-1394 up | rom NODE [--len N] | avc NODE BYTE.. | idle SECS | reset\n"
                    "       (NODE: 0-62, ffcN or other)\n");
            return EXIT_USAGE;
        }
    } else if (!strcmp(cmd, "fw-dv-capture")) {
        uint16_t nd;
        if (npos > 1) { fprintf(stderr, "error: fw-dv-capture [IMAGE.rbf] [options]\n"); return EXIT_USAGE; }
        if (o->alt_given || o->pa3_low) {
            fprintf(stderr, "error: fw-dv-capture selects alt 3 and lowers PA3 itself\n");
            return EXIT_USAGE;
        }
        if (o->raw && o->out) {
            fprintf(stderr, "error: --raw FILE is the raw IR dump: not with --out\n");
            return EXIT_USAGE;
        }
        if (o->have_secs && (o->secs <= 0 || o->secs > 86400)) { fprintf(stderr, "error: --secs 0..86400\n"); return EXIT_USAGE; }
        if (o->node && f1394_node(o->node, &nd) != 0) {
            fprintf(stderr, "error: --node 0-62, ffcN or other\n");
            return EXIT_USAGE;
        }
        if (npos == 1) {
            /* the gates of fw-fpga-load, for the dv design only */
            o->image = pos[0];
            if (o->design && o->design != PIN_FPKT_DESIGN_DV) {
                fprintf(stderr, "error: fw-dv-capture needs the dv image (design 1)\n");
                return EXIT_USAGE;
            }
            o->design = PIN_FPKT_DESIGN_DV;
            if (image_identity(o) != 0 || lint_report(o, 0) != 0 || dv_lint_ok(o->image) != 0)
                return EXIT_USAGE;
        }
    } else if (!strcmp(cmd, "fw-script")) {
        if (npos != 1) { fprintf(stderr, "error: fw-script FILE\n"); return EXIT_USAGE; }
    } else {
        fprintf(stderr, "error: unknown command %s (--help)\n", cmd);
        return EXIT_USAGE;
    }
    /* every open sends SET_CONFIGURATION: alt 0, and (fw 0.3 full) PA3 high. --alt N / --pa3-low
     * put the state back for this invocation, before the command */
    if (strcmp(cmd, "fw-load")) {
        if ((o->alt_given || o->pa3_low) && (!need_ours || !strcmp(cmd, "fw-alt"))) {
            fprintf(stderr, "error: --alt / --pa3-low only with the fw-* commands that need our firmware (not %s)\n", cmd);
            return EXIT_USAGE;
        }
        if (o->alt_given && (o->alt < 0 || o->alt > 3)) { fprintf(stderr, "error: --alt 0..3\n"); return EXIT_USAGE; }
    } else if (o->pa3_low) {
        fprintf(stderr, "error: --pa3-low not with fw-load (run the next command with it)\n");
        return EXIT_USAGE;
    }

    memcpy(x->bytes, bytes, sizeof(bytes));
    x->nb = nb;
    x->a = a;
    x->b = b;
    x->need_ours = need_ours;
    return 0;
}

/* --alt N, then --pa3-low (after the open, before the command) */
static int fw_pre(devctx_t *d, pinnacle_fx2fw_t *c, const opts_t *o)
{
    if (o->alt_given) {
        int rc = libusb_set_interface_alt_setting(d->dev.handle, PINNACLE_INTERFACE_NUM, o->alt);
        printf("--alt %d: SET_INTERFACE %s\n", o->alt, rc ? libusb_error_name(rc) : "OK");
        if (rc)
            return EXIT_DEVICE;
    }
    uint8_t ports[7];
    pinnacle_fx2fw_err_t e;
    if (o->pa3_low) {
        if ((e = pinnacle_fx2fw_line(c, FX2FW_LINE_FPGA_BLK, FX2FW_LEVEL_LOW, ports)) != PINNACLE_FX2FW_OK) {
            printf("--pa3-low: ");
            return fw_result(c, e);
        }
        printf("--pa3-low: PA3 low (FPGA I2C block running)\n");
    }
    return EXIT_OK;
}

/* Runs one fw-* command on the open unit (our firmware answering); the exit code. */
static int fw_exec(devctx_t *d, pinnacle_fx2fw_t *c, const char *cmd, opts_t *o, const char **pos, int npos,
                   const fw_args_t *x)
{
    uint8_t bytes[64], buf[64], ports[7];
    memcpy(bytes, x->bytes, sizeof(bytes));
    int nb = x->nb, code = EXIT_OK;
    unsigned a = x->a, b = x->b;
    pinnacle_fx2fw_err_t e = PINNACLE_FX2FW_OK;
    aplay_ctx_t ap = { d, c, 0, NULL };
    /* image registers: the running image first (fw_f0_gate) */
    if ((!strcmp(cmd, "fw-i2c-wr") || !strcmp(cmd, "fw-i2c-rd")) && a == PINNACLE_FPKT_I2C &&
        (code = fw_f0_gate(c, o, cmd)) != 0)
        return code;
    /* lines that can change the image: the next f0 access checks again */
    if (!strcmp(cmd, "fw-fpga-load") || !strcmp(cmd, "fw-power") || !strcmp(cmd, "fw-fpga-abort") ||
        !strcmp(cmd, "fw-acap-capture") || !strcmp(cmd, "fw-dv-capture"))
        G_img.checked = 0;
    if ((!strcmp(cmd, "fw-line") && a == FX2FW_LINE_CODEC_RST && aplay_guard(&ap, 2, 0, NULL, 0) != 0) ||
        (!strcmp(cmd, "fw-i2c-wr") && nb >= 1 && a == PINNACLE_FPKT_I2C &&
         aplay_guard(&ap, 0, bytes[0], bytes + 1, (unsigned)nb - 1) != 0) ||
        (!strcmp(cmd, "fw-i2c-wr") && nb >= 1 && a == 0x4a &&
         aplay_guard(&ap, 1, bytes[0], bytes + 1, (unsigned)nb - 1) != 0)) {
        return EXIT_CHECK;
    }
    if (!strcmp(cmd, "fw-info")) {
        e = pinnacle_fx2fw_info(c, buf);
        if (!e) {
            int ok = !memcmp(buf, FX2FW_INFO_MAGIC, 4);
            printf("Info block: %s, version %u, flags %02x, configuration %u, alt %u at load time\n",
                   ok ? "MCIB" : "not filled in", buf[FX2FW_INFO_OFF_VERSION], buf[FX2FW_INFO_OFF_FLAGS],
                   buf[FX2FW_INFO_OFF_CONFIG], buf[FX2FW_INFO_OFF_ALT]);
            const uint8_t *g = buf + FX2FW_INFO_OFF_GUID;
            char snb[48];
            printf("GUID: %02x%02x%02x%02x%02x%02x%02x%02x (S/N %s), PID %04x\n", g[0], g[1], g[2], g[3], g[4], g[5],
                   g[6], g[7], sn_stored(g, snb, sizeof(snb)), buf[FX2FW_INFO_OFF_PID] | buf[FX2FW_INFO_OFF_PID + 1] << 8);
        }
    } else if (!strcmp(cmd, "fw-echo")) {
        e = pinnacle_fx2fw_echo(c, bytes, nb, buf);
        if (!e)
            printf("Echo: %d bytes back, identical\n", nb);
    } else if (!strcmp(cmd, "fw-ports")) {
        if (!(e = pinnacle_fx2fw_port_read(c, ports)))
            fw_print_ports(ports);
    } else if (!strcmp(cmd, "fw-port-write")) {
        if (!(e = pinnacle_fx2fw_port_write(c, bytes, nb / 3, ports)))
            fw_print_ports(ports);
    } else if (!strcmp(cmd, "fw-line")) {
        if (!(e = pinnacle_fx2fw_line(c, (uint8_t)a, (uint8_t)b, ports)))
            fw_print_ports(ports);
    } else if (!strcmp(cmd, "fw-ifclk")) {
        uint8_t ifc;
        if (!(e = pinnacle_fx2fw_ifclk(c, (uint8_t)a, &ifc)))
            printf("IFCONFIG %02x (%s MHz%s)\n", ifc, (ifc & 0x40) ? "48" : "30", (ifc & 0x10) ? ", inverted" : "");
    } else if (!strcmp(cmd, "fw-fifo-reset")) {
        e = pinnacle_fx2fw_fifo_reset(c);
    } else if (!strcmp(cmd, "fw-i2c-wr")) {
        int acked = 0;
        e = pinnacle_fx2fw_i2c_write(c, (uint8_t)a, bytes, nb, &acked);
        printf("I2C %02x: %d of %d bytes acknowledged\n", a, acked, nb);
    } else if (!strcmp(cmd, "fw-i2c-rd")) {
        if (!(e = pinnacle_fx2fw_i2c_read(c, (uint8_t)a, bytes, nb, buf, (int)b))) {
            printf("I2C %02x:", a);
            for (unsigned k = 0; k < b; k++)
                printf(" %02x", buf[k]);
            printf("\n");
        }
    } else if (!strcmp(cmd, "fw-i2c-speed")) {
        uint8_t i2ctl;
        if (!(e = pinnacle_fx2fw_i2c_speed(c, (int)a, &i2ctl)))
            printf("I2CTL %02x\n", i2ctl);
    } else if (!strcmp(cmd, "fw-fpga-status")) {
        pinnacle_fx2fw_fpga_t st;
        if (!(e = pinnacle_fx2fw_fpga_status(c, &st)))
            printf("FPGA: state %u, nSTATUS %u, CONF_DONE %u, overrun %u, remaining %u, shifted %u\n", st.state,
                   st.nstatus, st.conf_done, st.overrun, (unsigned)st.remaining, (unsigned)st.shifted);
    } else if (!strcmp(cmd, "fw-fpga-abort")) {
        e = pinnacle_fx2fw_fpga_abort(c);
    } else if (!strcmp(cmd, "fw-power")) {
        pinnacle_fx2fw_power_t ps;
        int act = fw_power_arg(pos[0]);
        if (!pinnacle_fx2fw_has_power(c)) {
            printf("Power: no power enable op on this unit (Deluxe or the minimal image)\n");
        } else if (act == 3) {
            printf("Power cycle: down, %u ms off, up\n", o->off_ms ? o->off_ms : PINNACLE_FX2FW_POWER_OFF_MS);
            if (!(e = pinnacle_fx2fw_power_cycle(c, o->off_ms, &ps)))
                fw_print_power(&ps);
        } else if (!(e = act == 1 ? pinnacle_fx2fw_power_up(c, &ps) : act == 0 ? pinnacle_fx2fw_power_down(c, &ps)
                                  : pinnacle_fx2fw_power(c, FX2FW_PWR_STATUS, &ps))) {
            fw_print_power(&ps);
        }
    } else if (!strcmp(cmd, "fw-alt")) {
        int rc = libusb_set_interface_alt_setting(d->dev.handle, PINNACLE_INTERFACE_NUM, (int)a);
        printf("SET_INTERFACE %u: %s\n", a, rc ? libusb_error_name(rc) : "OK");
        e = rc ? PINNACLE_FX2FW_ERR_IO : PINNACLE_FX2FW_OK;
    } else if (!strcmp(cmd, "fw-stream")) {
        uint8_t id[4] = { 0 };
        int rd = pinnacle_fx2fw_i2c_read(c, PINNACLE_FPKT_I2C, (const uint8_t[]){ 0 }, 1, id, 4) == PINNACLE_FX2FW_OK;
        char why[240];
        int r = pin_image_running_check(-1, rd, id, o->expect_design, why, sizeof(why));
        if (r != PIN_RUNNING_OK && !(o->any_design && rd)) {
            code = fw_refuse("fw-stream", r, why, o->expect_design, " (PA3 low? --pa3-low; alt 3? --alt 3)");
        } else {
            d->f.dev = &d->dev;
            d->f.magic = id[0];
            d->f.design = id[1];
            d->f.version = id[2];
            d->f.revision = id[3];
            d->fw = c;
            fprintf(stderr, "Image: design %x, format %u, HDL revision %u (registers through our firmware)\n", id[1], id[2], id[3]);
            code = cmd_stream(d, o);
        }
        return code;
    } else if (!strcmp(cmd, "fw-aplay-out")) {
        code = fw_aplay_out(d, c, &ap, o);
        return code;
    } else if (!strcmp(cmd, "fw-acap-capture")) {
        return fw_acap_capture(d, c, o);
    } else if (!strcmp(cmd, "fw-fpga-load")) {
        code = fw_fpga_load(d, c, o);
        return code;
    } else if (!strcmp(cmd, "fw-1394")) {
        return f1394_cmd(o, pos, npos);
    } else if (!strcmp(cmd, "fw-dv-capture")) {
        return fw_dv_capture(d, c, o);
    }
    return fw_result(c, e);
}

static void opts_default(opts_t *o);

/* fw-script FILE: fw-* commands, one per line, in this one process (# comments; the "fw-" prefix may be
 * left out; a line ending in " !" goes on after a failure). Also: sleep MS (serves the bus while the
 * link is up); expect-design NAME (the design the script's f0 lines are for: checked at once, and again
 * after a line that can change the image; without it an f0 line needs any image of ours). Not in a script: fw-load, fw-desc-check, fw-probe, fw-stream, fw-aplay-out, fw-acap-capture,
 * fw-dv-capture, fw-script.
 * fw-1394 lines share one link (brought up by the first); any other line except fw-i2c-rd / -wr,
 * fw-info / -ports / -echo / -fpga-status takes the link and the streams down first. */
static int fw_script(devctx_t *d, pinnacle_fx2fw_t *c, const char *file)
{
    FILE *fp = fopen(file, "r");
    if (!fp) {
        perror(file);
        return EXIT_USAGE;
    }
    static const char *const refused[] = { "fw-load", "fw-desc-check", "fw-probe", "fw-stream", "fw-aplay-out",
                                           "fw-acap-capture", "fw-dv-capture", "fw-script" };
    static const char *const keep[] = { "fw-1394", "fw-i2c-rd", "fw-i2c-wr", "fw-info", "fw-ports", "fw-echo",
                                        "fw-fpga-status" };
    char line[1024], cmdbuf[64];
    int code = EXIT_OK, lineno = 0;
    while (code == EXIT_OK && !g_stop && fgets(line, sizeof(line), fp)) {
        lineno++;
        char *h = strchr(line, '#');
        if (h)
            *h = 0;
        char *tok[72];
        int n = 0;
        for (char *t = strtok(line, " \t\r\n"); t && n < 72; t = strtok(NULL, " \t\r\n"))
            tok[n++] = t;
        if (!n)
            continue;
        int go_on = 0;
        if (n > 1 && !strcmp(tok[n - 1], "!")) {
            go_on = 1;
            n--;
        }
        printf("\n[%s:%d]", file, lineno);
        for (int i = 0; i < n; i++)
            printf(" %s", tok[i]);
        printf("\n");
        fflush(stdout);
        int rc;
        if (!strcmp(tok[0], "expect-design")) {
            /* the image the script's f0 lines are written for: checked now, and again before the next f0
             * line after anything that can change the image (fw-fpga-load, fw-power, fw-fpga-abort) */
            unsigned want = n == 2 ? pin_image_design_by_name(tok[1]) : 0;
            if (!want) {
                printf("error: expect-design NAME (dv, acap, aplay, araw, dvout, pinmon, pciprobe, an image name or "
                       "a hex id)\n");
                rc = EXIT_USAGE;
            } else {
                char why[240], t[48];
                G_img.expect = want;
                G_img.checked = 0;
                int r = fw_running(c, want, NULL, why, sizeof(why));
                if (r != PIN_RUNNING_OK) {
                    rc = fw_refuse("the script", r, why, want, NULL);
                } else {
                    pin_image_design_text(want, t, sizeof(t));
                    printf("expect-design: %s runs\n", t);
                    G_img.checked = 1;
                    G_img.checked_want = want;
                    rc = EXIT_OK;
                }
            }
        } else if (!strcmp(tok[0], "sleep")) {
            unsigned ms = n == 2 ? (unsigned)atoi(tok[1]) : 0;
            if (n != 2) {
                printf("error: sleep MS\n");
                rc = EXIT_USAGE;
            } else {
                if (F.up)
                    f1394_service(ms);
                else
                    sleep_ms(ms);
                rc = EXIT_OK;
            }
        } else {
            snprintf(cmdbuf, sizeof(cmdbuf), "%s%s", strncmp(tok[0], "fw-", 3) ? "fw-" : "", tok[0]);
            const char *cmd = cmdbuf;
            rc = EXIT_OK;
            for (unsigned k = 0; k < sizeof(refused) / sizeof(refused[0]); k++)
                if (!strcmp(cmd, refused[k])) {
                    printf("error: %s is not for a script (run it on its own)\n", cmd);
                    rc = EXIT_USAGE;
                }
            opts_t lo;
            opts_default(&lo);
            const char *pos[64];
            int npos = 0;
            fw_args_t x;
            if (rc == EXIT_OK && (parse_opts(n, tok, 1, &lo, pos, &npos, 64) != 0 ||
                                  fw_args(cmd, &lo, pos, npos, &x) != 0))
                rc = EXIT_USAGE;
            if (rc == EXIT_OK) {
                int k, keeps = 0;
                for (k = 0; k < (int)(sizeof(keep) / sizeof(keep[0])); k++)
                    keeps |= !strcmp(cmd, keep[k]);
                if (!keeps && (F.up || F.streaming)) {
                    printf("(link and streams down first)\n");
                    f1394_end();
                }
                if ((rc = fw_pre(d, c, &lo)) == EXIT_OK)
                    rc = fw_exec(d, c, cmd, &lo, pos, npos, &x);
            }
        }
        if (rc != EXIT_OK) {
            printf("[%s:%d] failed (exit code %d)%s\n", file, lineno, rc, go_on ? ", going on ('!')" : "");
            if (!go_on)
                code = rc;
        }
        fflush(stdout);
    }
    fclose(fp);
    f1394_end();
    if (g_stop)
        printf("fw-script: stopped (signal)\n");
    return code;
}

static int cmd_fw(const char *cmd, const char *device, opts_t *o, const char **pos, int npos)
{
    fw_args_t x;
    int code = fw_args(cmd, o, pos, npos, &x);
    if (code != 0)
        return code;

    devctx_t d;
    if (fw_dev_open(&d, device) != 0)
        return EXIT_DEVICE;
    pinnacle_fx2fw_t c;
    pinnacle_fx2fw_attach(&c, &d.dev);
    pinnacle_fx2fw_probe_t p;
    if (!strcmp(cmd, "fw-load") || !strcmp(cmd, "fw-desc-check")) {
        code = fw_takeover(&d, o, cmd[3] == 'd');
        dev_close(&d);
        return code;
    }
    /* fw-probe only looks; everything else opens our firmware (PA3 raised first: pinnacle_fx2fw_open) */
    pinnacle_fx2fw_err_t e;
    if (!strcmp(cmd, "fw-probe")) {
        pinnacle_fx2fw_drain(&c, 20, 8);
        e = pinnacle_fx2fw_probe(&c, 150, &p);
    } else {
        e = pinnacle_fx2fw_open(&c, 150, &p);
    }
    if (!strcmp(cmd, "fw-probe")) {
        if (e == PINNACLE_FX2FW_OK)
            fw_print_probe(&p);
        else if (e == PINNACLE_FX2FW_ERR_VENDOR)
            printf("Firmware: vendor (f8 answers %02x)\n", p.vendor_version);
        else
            printf("Firmware: no answer to f8 (%s)\n", pinnacle_fx2fw_strerror(e));
        dev_close(&d);
        return e == PINNACLE_FX2FW_OK || e == PINNACLE_FX2FW_ERR_VENDOR ? EXIT_OK : EXIT_DEVICE;
    }
    if (x.need_ours && e != PINNACLE_FX2FW_OK) {
        fprintf(stderr, "error: our firmware does not run on this unit (%s): MarvinFpgaTool fw-load --yes first\n",
                pinnacle_fx2fw_strerror(e));
        dev_close(&d);
        return EXIT_DEVICE;
    }
    memset(&F, 0, sizeof(F));
    memset(&G_img, 0, sizeof(G_img));
    F.d = &d;
    F.c = &c;
    if ((code = fw_pre(&d, &c, o)) == EXIT_OK) {
        if (!strcmp(cmd, "fw-script"))
            code = fw_script(&d, &c, pos[0]);
        else
            code = fw_exec(&d, &c, cmd, o, pos, npos, &x);
    }
    f1394_end();
    dev_close(&d);
    return code;
}

/* load / image-check: the identity gate (manifest) and the lint gates, before any device is opened.
 * The design comes from --design, else the file name (pinmon*, pciprobe*, dvout*, dv*), else the manifest.
 * Returns 0 to go on. */
static int load_gates(opts_t *o)
{
    /* the identity and lint gates before the device is opened */
    if (!o->design && named_pinmon(o->image)) {
        o->design = PIN_FPKT_DESIGN_PINMON;
        fprintf(stderr, "Taken as the pin monitor by its name: design d expected\n");
    }
    if (!o->design && named_prefix(o->image, "pciprobe")) {
        o->design = PIN_FPKT_DESIGN_TEST;
        fprintf(stderr, "Taken as pciprobe by its name: design e expected\n");
    }
    if (!o->design && named_prefix(o->image, "dvout")) {   /* before "dv": dvout.rbf is design 5 (round 13) */
        o->design = FW_DV_OUT_DESIGN;
        fprintf(stderr, "Taken as the dvout image by its name: design 5 expected\n");
    }
    if (!o->design && named_prefix(o->image, "dv")) {
        o->design = PIN_FPKT_DESIGN_DV;
        fprintf(stderr, "Taken as the dv image by its name: design 1 expected\n");
    }
    if (image_identity(o) != 0)
        return EXIT_USAGE;
    if (lint_report(o, o->design == PIN_FPKT_DESIGN_PINMON) != 0)
        return EXIT_USAGE;
    if (o->design == PIN_FPKT_DESIGN_TEST && pciprobe_lint_ok(o->image) != 0)
        return EXIT_USAGE;
    /* dvout drives the same PCI pads as dv: the same pad gate (as fw-dv-out applies it) */
    if ((o->design == PIN_FPKT_DESIGN_DV || o->design == FW_DV_OUT_DESIGN) && dv_lint_ok(o->image) != 0)
        return EXIT_USAGE;
    return 0;
}

/* ------------------------------------------------------------------ fw-dv-out (marvin_fpga_dvout.c) */

/* The command is pin_dvout_run (src/engine/pin_dvout.c), its options in marvin_fpga_dvout.c; here only what needs this file's static helpers: the
 * manifest identity gate, the open of the unit with our firmware, and the image load (fw_fpga_load). */
#include "marvin_fpga_dvout.h"

typedef struct { devctx_t *d; pinnacle_fx2fw_t *c; const fw_dv_out_opts_t *fo; } fw_dv_out_ctx_t;

static int fw_dv_out_load(void *user)
{
    fw_dv_out_ctx_t *x = user;
    const fw_dv_out_opts_t *fo = x->fo;
    opts_t o;
    opts_default(&o);
    o.image = fo->image;
    o.design = FW_DV_OUT_DESIGN;
    o.dev_image = fo->dev_image;
    return fw_fpga_load(x->d, x->c, &o);
}

static int fw_dv_out_main(const char *device, int argc, char **argv)
{
    /* line-buffered: the tool's lines (stdout) and the core's log lines (stderr: the per-command AV/C
     * latency lines) stay in order when both go to one file (the round-13 scripts: > FILE 2>&1) */
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (int k = 0; k < argc; k++) {   /* -d and --debug may also come after the command */
        if (!strcmp(argv[k], "-d") && k + 1 < argc) {
            device = argv[k + 1];
            memmove(&argv[k], &argv[k + 2], (size_t)(argc - k - 2) * sizeof(char *));
            argc -= 2;
            k--;
        } else if (!strcmp(argv[k], "--debug")) {
            g_debug = 1;
            memmove(&argv[k], &argv[k + 1], (size_t)(argc - k - 1) * sizeof(char *));
            argc--;
            k--;
        }
    }
    fw_dv_out_opts_t fo;
    if (fw_dv_out_parse(argc, argv, &fo) != 0 || fw_dv_out_check(&fo) != 0)
        return EXIT_USAGE;
    opts_t o;
    opts_default(&o);
    o.image = fo.image;
    o.design = FW_DV_OUT_DESIGN;
    o.dev_image = fo.dev_image;
    if (image_identity(&o) != 0 || lint_report(&o, 0) != 0)
        return EXIT_USAGE;
    g_ring_mb = o.ring_mb;
    pin_log_set_sink(log_sink, NULL);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    devctx_t d;
    if (fw_dev_open(&d, device) != 0)
        return EXIT_DEVICE;
    pinnacle_fx2fw_t c;
    pinnacle_fx2fw_attach(&c, &d.dev);
    pinnacle_fx2fw_probe_t p;
    pinnacle_fx2fw_err_t e = pinnacle_fx2fw_open(&c, 150, &p);
    if (e != PINNACLE_FX2FW_OK) {
        fprintf(stderr, "error: our firmware does not run on this unit (%s): MarvinFpgaTool fw-load --full --yes "
                "first\n", pinnacle_fx2fw_strerror(e));
        dev_close(&d);
        return EXIT_DEVICE;
    }
    fw_dv_out_ctx_t lx = { &d, &c, &fo };
    pin_dvout_host_t h = { &d.dev, &c, fw_dv_out_load, &lx, &g_stop, NULL, NULL, NULL };
    int code = cmd_fw_dv_out(&h, &fo);
    dev_close(&d);
    return code;
}

/* ------------------------------------------------------------------ main */

static void opts_default(opts_t *o)
{
    memset(o, 0, sizeof(*o));
    o->transfers = 16;
    o->transfer_kb = 64;
    o->ring_mb = 64;
    o->timeout_ms = 1000;
    o->alt = 3;
    o->fsel_pin = -1;
    o->trig_pin = -1;
    o->pre = 512;
    o->wait_secs = 5;
    o->trig_mask = 1;
    o->post = 384;
    o->expect_version = -1;
    o->fw_variant = -1;
    o->channel = -1;
    o->diag_inject = -1;
    o->diag_thresh = -1;
}

int main(int argc, char **argv)
{
    const char *device = NULL;
    int i = 1;
    g_argv0 = argv[0];
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(); return EXIT_OK; }
        else if (!strcmp(a, "-d")) {
            if (i + 1 >= argc) { fprintf(stderr, "error: -d needs a value\n"); return EXIT_USAGE; }
            device = argv[++i];
        } else if (!strcmp(a, "--debug")) g_debug = 1;
        else break;
    }
    if (i >= argc) {
        usage();
        return EXIT_USAGE;
    }
    const char *cmd = argv[i++];
    if (!strcmp(cmd, "fw-dv-out"))   /* its own options (marvin_fpga_dvout.c) */
        return fw_dv_out_main(device, argc - i, argv + i);
    opts_t o;
    opts_default(&o);
    const char *pos[64];
    int npos = 0;
    /* -d and --debug may also come after the command */
    for (int k = i; k < argc; k++) {
        if (!strcmp(argv[k], "-d") && k + 1 < argc) {
            device = argv[k + 1];
            memmove(&argv[k], &argv[k + 2], (size_t)(argc - k - 2) * sizeof(char *));
            argc -= 2;
            k--;
        } else if (!strcmp(argv[k], "--debug")) {
            g_debug = 1;
            memmove(&argv[k], &argv[k + 1], (size_t)(argc - k - 1) * sizeof(char *));
            argc--;
            k--;
        }
    }
    if (parse_opts(argc, argv, i, &o, pos, &npos, 64) != 0)
        return EXIT_USAGE;
    if (o.transfers < 1 || o.transfers > 8192 || o.transfer_kb > 4096 || o.ring_mb > 4096) {
        fprintf(stderr, "error: --transfers 1..8192, --transfer-kb 1..4096, --ring-mb 0..4096\n");
        return EXIT_USAGE;
    }
    pin_log_set_sink(log_sink, NULL);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (!strcmp(cmd, "parse")) {
        if (npos != 1) { fprintf(stderr, "error: parse RAWFILE\n"); return EXIT_USAGE; }
        return cmd_parse(pos[0], &o);
    }
    if (!strcmp(cmd, "dv-raw")) {
        if (npos != 1) { fprintf(stderr, "error: dv-raw FILE [--dump N]\n"); return EXIT_USAGE; }
        return cmd_dv_raw(pos[0], &o);
    }

    if (!strncmp(cmd, "fw-", 3))
        return cmd_fw(cmd, device, &o, pos, npos);

    int is_load = !strcmp(cmd, "load"), is_rd = !strcmp(cmd, "rd"), is_wr = !strcmp(cmd, "wr");
    unsigned reg = 0, n = 1;
    uint8_t wbytes[64];
    unsigned nw = 0;
    uint8_t i2c_addr = 0, i2c_sub = 0;
    unsigned i2c_n = 0;
    uint8_t fp_fill[16] = { 0x01, 0x03, 0x05, 0x07 }, fp_probe[16] = { 0x01, 0x03, 0x05, 0x07 };
    unsigned nfill = 4, nprobe = 4;
    if (is_load || !strcmp(cmd, "image-check")) {
        if (npos != 1) { fprintf(stderr, "error: %s IMAGE.rbf\n", cmd); return EXIT_USAGE; }
        o.image = pos[0];
    } else if (is_rd) {
        if (npos < 1 || npos > 2 || parse_hex(pos[0], 0xff, &reg) ||
            (npos == 2 && (parse_hex(pos[1], 0x100, &n) || n < 1)) || reg + n > 0x100) {
            fprintf(stderr, "error: rd REG [N] (hex, N 1..100)\n");
            return EXIT_USAGE;
        }
    } else if (is_wr) {
        if (npos < 2 || npos - 1 > PINNACLE_FPKT_MAX_IO || parse_hex(pos[0], 0xff, &reg)) {
            fprintf(stderr, "error: wr REG BYTE.. (hex, up to %d bytes)\n", PINNACLE_FPKT_MAX_IO);
            return EXIT_USAGE;
        }
        for (int k = 1; k < npos; k++) {
            unsigned b;
            if (parse_hex(pos[k], 0xff, &b)) {
                fprintf(stderr, "error: %s is not a hex byte\n", pos[k]);
                return EXIT_USAGE;
            }
            wbytes[nw++] = (uint8_t)b;
        }
        /* register 05 b2/b3 (flag and strobe polarity) are going away in the HDL: never set them */
        if (reg <= PIN_FPKT_REG_FX2 && reg + nw > PIN_FPKT_REG_FX2 && (wbytes[PIN_FPKT_REG_FX2 - reg] & 0x0c)) {
            fprintf(stderr, "error: refused: register 05 b2/b3 (polarity) must stay 0\n");
            return EXIT_USAGE;
        }
    } else if (!strcmp(cmd, "reset") || !strcmp(cmd, "release")) {
        if (npos != 1 || parse_hex(pos[0], 0xff, &reg) ||
            (reg != 0xf0 && reg != 0x4a && reg != 0x54 && reg != 0xf2)) {
            fprintf(stderr, "error: %s ADDR: f0 (FPGA, FX2 PA3), 4a (SAA7113), 54 (ADV7179, FX2 PD1) or f2 (codec) "
                    "only\n", cmd);
            return EXIT_USAGE;
        }
    } else if (!strcmp(cmd, "i2c-wr") || !strcmp(cmd, "i2c-rd")) {
        int w = cmd[4] == 'w';
        unsigned a = 0, sb = 0, v = 0;
        if (npos < 2 || parse_hex(pos[0], 0xff, &a) || parse_hex(pos[1], 0xff, &sb) || (a != 0x4a && a != 0x54) ||
            (w && (npos < 3 || npos - 2 > 59)) || (!w && npos > 3)) {
            fprintf(stderr, "error: i2c-wr ADDR SUB BYTE.. / i2c-rd ADDR SUB [N] (hex; ADDR 4a or 54 only, up to 59 "
                    "bytes)\n");
            return EXIT_USAGE;
        }
        i2c_addr = (uint8_t)a;
        i2c_sub = (uint8_t)sb;
        if (w) {
            for (int k = 2; k < npos; k++) {
                if (parse_hex(pos[k], 0xff, &v)) { fprintf(stderr, "error: %s is not a hex byte\n", pos[k]); return EXIT_USAGE; }
                wbytes[nw++] = (uint8_t)v;
            }
        } else {
            i2c_n = 1;
            if (npos == 3 && (parse_hex(pos[2], 59, &i2c_n) || !i2c_n)) {
                fprintf(stderr, "error: i2c-rd N: 1..3b (hex)\n");
                return EXIT_USAGE;
            }
        }
    } else if (!strcmp(cmd, "fifo-probe")) {
        if (npos) { fprintf(stderr, "error: fifo-probe takes no arguments\n"); return EXIT_USAGE; }
        if ((o.fill && parse_byte_list(o.fill, fp_fill, &nfill, 16)) ||
            (o.probe && parse_byte_list(o.probe, fp_probe, &nprobe, 16))) {
            fprintf(stderr, "error: --fill / --probe: comma lists of hex bytes, up to 16\n");
            return EXIT_USAGE;
        }
    } else if (!strcmp(cmd, "cold-check")) {
        if (npos) { fprintf(stderr, "error: cold-check takes no arguments\n"); return EXIT_USAGE; }
    } else if (!strcmp(cmd, "pci-status") || !strcmp(cmd, "pci-off") || !strcmp(cmd, "pci-trace") ||
               !strcmp(cmd, "pci-scan") || !strcmp(cmd, "pci-discover")) {
        if (npos) { fprintf(stderr, "error: %s takes no arguments (%s)\n", cmd, pos[0]); return EXIT_USAGE; }
    } else if (!strcmp(cmd, "pci")) {
        if (!npos) { fprintf(stderr, "error: pci OP.. (cfgrd A, cfgwr A D[:BE], memrd A, memwr A D[:BE], status, delay N)\n"); return EXIT_USAGE; }
        if (pci_parse_ops(pos, npos)) return EXIT_USAGE;
    } else if (!strcmp(cmd, "regs") || !strcmp(cmd, "stream") || !strcmp(cmd, "rate") ||
               !strcmp(cmd, "pinmon") || !strcmp(cmd, "trace")) {
        if (npos) { fprintf(stderr, "error: %s takes no arguments (%s)\n", cmd, pos[0]); return EXIT_USAGE; }
        if (!strcmp(cmd, "trace") && !o.out) { fprintf(stderr, "error: trace --out FILE.vcd\n"); return EXIT_USAGE; }
        if (o.alt1_secs != 0 && (strcmp(cmd, "trace") || o.alt1_secs < 0 || o.alt1_secs > 60)) {
            fprintf(stderr, "error: --alt1 S (0 < S <= 60) only with trace\n");
            return EXIT_USAGE;
        }
        if (!strcmp(cmd, "trace")) {
            o.vcd = o.out;
            o.out = NULL;
        }
        if (o.alt != 3 && (strcmp(cmd, "pinmon") || !o.i2c_only)) {
            fprintf(stderr, "error: --alt only with pinmon --i2c\n");
            return EXIT_USAGE;
        }
        if (o.alt != 0 && o.alt != 1 && o.alt != 3) {
            fprintf(stderr, "error: --alt 0 or 1\n");
            return EXIT_USAGE;
        }
        if ((!strcmp(cmd, "pinmon") || !strcmp(cmd, "trace")) && !o.have_transfer_kb) {
            /* slow streams: a read completes only when full, so one packet each */
            o.transfer_bytes = 512;
            o.transfers = 64;
        }
    } else if (!strcmp(cmd, "fx2-verify")) {
        if (npos) { fprintf(stderr, "error: fx2-verify takes no arguments (%s)\n", pos[0]); return EXIT_USAGE; }
    } else if (!strcmp(cmd, "fx2-dump")) {
        if (npos != 1) { fprintf(stderr, "error: fx2-dump FILE [--range START:LEN]\n"); return EXIT_USAGE; }
    } else if (!strcmp(cmd, "ee-dump")) {
        if (npos != 1) { fprintf(stderr, "error: ee-dump FILE\n"); return EXIT_USAGE; }
    } else if (!strcmp(cmd, "fx2-restore-vendor")) {
        if (npos) { fprintf(stderr, "error: fx2-restore-vendor takes no arguments (%s)\n", pos[0]); return EXIT_USAGE; }
        if (!o.yes) {
            fprintf(stderr, "fx2-restore-vendor powers the FPGA / analog section down (our firmware), replaces the FX2\n"
                    "firmware in RAM with the unit's vendor EEPROM image and lets it re-enumerate (RAM only; the\n"
                    "EEPROM is not written). Add --yes to do it.\n");
            return EXIT_USAGE;
        }
    } else if (!strcmp(cmd, "fx2-load")) {
        if (npos != 1) { fprintf(stderr, "error: fx2-load FILE.ihx --yes\n"); return EXIT_USAGE; }
        if (!o.yes) {
            fprintf(stderr, "fx2-load replaces the running FX2 firmware in RAM until the unit is replugged\n"
                    "(the boot EEPROM is not written). Add --yes to do it.\n");
            return EXIT_USAGE;
        }
    } else {
        fprintf(stderr, "error: unknown command %s (--help)\n", cmd);
        return EXIT_USAGE;
    }
    if (is_load && load_gates(&o) != 0)
        return EXIT_USAGE;
    if (!strcmp(cmd, "image-check")) {
        if (load_gates(&o) != 0)
            return EXIT_USAGE;
        const pin_image_entry_t *m = NULL;
        char why[600], drv[48];
        if (pin_image_verify_file(o.image, o.design, &m, why, sizeof(why)) != PIN_IMAGE_OK)
            m = NULL;
        int rel = 0, sel = image_clock_of(o.image, o.design ? o.design : fw_design_by_name(o.image), m, &rel, drv);
        printf("OK: %s passes the identity and lint gates (design %x); fw-fpga-load: IFCLK %s MHz, PRST# %s "
               "(%s%s)\n", o.image, o.design, (sel & FX2FW_IFCLK_48MHZ) ? "48" : "30", rel ? "released" : "held",
               m ? "manifest entry " : "development image: its name / .lint drive=", m ? m->name : drv[0] ? drv : "-");
        return EXIT_OK;
    }

    devctx_t d;
    /* restore: opened without the GUID probe (vendor ops our firmware answers UNKNOWN_OP) */
    int is_restore = !strcmp(cmd, "fx2-restore-vendor");
    if ((is_restore ? fw_dev_open(&d, device) : dev_open(&d, device)) != 0)
        return EXIT_DEVICE;
    int code;
    if (is_restore) {
        code = cmd_fx2_restore_vendor(&d, &o);
    } else if (is_load) {
        code = cmd_load(&d, &o);
    } else if (!strcmp(cmd, "i2c-wr")) {
        aplay_ctx_t ap = { &d, NULL, 0, NULL };
        if (i2c_addr == 0x4a && aplay_guard(&ap, 1, i2c_sub, wbytes, nw) != 0)
            code = EXIT_CHECK;
        else
            code = cmd_i2c_wr(&d, i2c_addr, i2c_sub, wbytes, nw);
    } else if (!strcmp(cmd, "i2c-rd")) {
        code = cmd_i2c_rd(&d, i2c_addr, i2c_sub, i2c_n);
    } else if (!strcmp(cmd, "reset") || !strcmp(cmd, "release")) {
        aplay_ctx_t ap = { &d, NULL, 0, NULL };
        if (reg == 0xf2 && aplay_guard(&ap, 2, 0, NULL, 0) != 0)
            code = EXIT_CHECK;
        else
            code = cmd_reset(&d, cmd[2] == 's' ? 0x03 : 0x04, (uint8_t)reg);
    } else if (!strcmp(cmd, "cold-check")) {
        code = cmd_cold_check(&d);
    } else if (!strcmp(cmd, "fx2-verify")) {
        code = cmd_fx2_verify(&d, &o);
    } else if (!strcmp(cmd, "fx2-dump")) {
        code = cmd_fx2_dump(&d, &o, pos[0]);
    } else if (!strcmp(cmd, "ee-dump")) {
        code = cmd_ee_dump(&d, &o, pos[0]);
    } else if (!strcmp(cmd, "fx2-load")) {
        code = cmd_fx2_load(&d, &o, pos[0]);
    } else if (dev_attach(&d, o.design) != 0) {
        code = EXIT_DEVICE;
    } else if (!strcmp(cmd, "pci-status")) {
        code = cmd_pci_status(&d);
    } else if (!strcmp(cmd, "pci-off")) {
        code = cmd_pci_off(&d);
    } else if (!strcmp(cmd, "pci-trace")) {
        code = cmd_pci_trace(&d, &o);
    } else if (!strcmp(cmd, "pci-scan")) {
        code = pci_session(&d, &o, body_scan, pos, npos);
    } else if (!strcmp(cmd, "pci-discover")) {
        code = pci_session(&d, &o, body_discover, pos, npos);
    } else if (!strcmp(cmd, "pci")) {
        code = pci_session(&d, &o, body_ops, pos, npos);
    } else if (!strcmp(cmd, "regs")) {
        code = cmd_regs(&d);
    } else if (!strcmp(cmd, "fifo-probe")) {
        code = cmd_fifo_probe(&d, fp_fill, nfill, fp_probe, nprobe);
    } else if (is_rd) {
        code = cmd_rd(&d, reg, n);
    } else if (is_wr) {
        aplay_ctx_t ap = { &d, NULL, d.f.design == PIN_FPKT_DESIGN_APLAY ? 1 : 2, "the running image is not aplay" };
        if (aplay_guard(&ap, 0, (uint8_t)reg, wbytes, nw) != 0)
            code = EXIT_CHECK;
        else
            code = pinnacle_fpkt_write(&d.f, (uint8_t)reg, wbytes, nw) == PINNACLE_OK ? EXIT_OK : EXIT_DEVICE;
    } else if (!strcmp(cmd, "stream")) {
        code = cmd_stream(&d, &o);
    } else if (!strcmp(cmd, "rate")) {
        code = cmd_rate(&d, &o);
    } else if (!strcmp(cmd, "pinmon")) {
        code = cmd_pinmon(&d, &o);
    } else {
        code = cmd_trace(&d, &o);
    }
    dev_close(&d);
    return code;
}
