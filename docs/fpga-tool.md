# MarvinFpgaTool: developer tool for our own FPGA images

A command-line tool for the own-bitstream work ([handoff/own-bitstreams-plan.md](handoff/own-bitstreams-plan.md)):
it loads one of our images, reads and writes its registers and receives its USB packet stream
([handoff/stream-format.md](handoff/stream-format.md)). Not part of the GUIs. It is built with the core
(`scripts/build.sh`, `scripts\build.ps1`) and lands in `build/<os>-<arch>/dist` next to MarvinCaptureCLI.
Works on the 500-USB and the 700-USB (any unit that runs the vendor FX2 firmware).

```
MarvinFpgaTool [-d ID] [--debug] COMMAND [options]
```

`-d` picks the unit (id such as `usb:2-1` or the 16-hex serial; default the first free one), as in the
other tools. `MarvinFpgaTool --help` lists everything.

## Safety

- **The lint gate.** `load` refuses an image unless `IMAGE.rbf.lint` exists and its first line holds
  the CRC-32 of the image (lowercase hex). `scripts/re/lint_rbf.py` writes that file only when every
  pad outside the image's allow-list classifies as an input or unused (every `fpga/<image>/build.sh`
  runs it). The next lines are the pad lists the image was linted against: `allow=<pins>` (may drive),
  `od=<pins>` (open drain), `pullup=<pins>` (comma lists, may be empty); `load` prints them. The
  check runs before the device is opened. `--force` loads an image without a matching `.lint` anyway:
  only for an image you have checked by other means.
- **The pin monitor's pads.** An image loaded as the pin monitor (`--design d`, or a file named
  `pinmon*.rbf`) is refused unless its `.lint` lists show `allow` within FD 1-7, 144 and 127, 128,
  130, 131, 132 and `od` within 143, forced or not (`--force` only gets past a `.lint` without lists).
  If an image turns out to be design d after a load without that check, the tool stops with an error
  (its streams are off) and the `.lint` is checked then.
- **pciprobe's pads.** An image loaded as pciprobe (`--design e`, or a file named `pciprobe*.rbf`)
  needs a passing `.lint` whose lists are within pciprobe's own (`fpga/pciprobe/pads.sh`: the FX2
  control pads, AD, C/BE#, FRAME#, IRDY#, GNT#; od 143; pull-ups 96-100, 125), and `--force` does not
  get past that. A design e image loaded under another name is checked after the load (its PCI layer
  is off after configuration).
- **PCI only inside a session, only in alt 1.** The `pci-*` session commands check the image (design
  e, registers 20/21 = `PC`, revision), streams off, the layer off and unfaulted, then select alt 1
  (the FX2 releases PRST# only there), wait Trhfa (1.2 s, `--trhfa`), check PA3 low and every control
  line idle (FRAME#, IRDY#, TRDY#, DEVSEL#, STOP#, GNT# all high), and enable the layer. It selects
  alt 3 for 10 ms before alt 1, so PRST# always pulses. On every way out: control 0 through the tunnel, the image's "off"
  register 3b, alt 3 (PRST# asserted), control read back as 0. `pinnacle_fpkt_quiesce` also writes 3b
  when it finds pciprobe, so every other command switches the layer off too. The image switches it
  off by itself on PA3 high and after 2.2 s without an I2C access (fpga/pciprobe/README.md).
- **Streams only in alt 3.** Register 04 b0 (streams on: the image drives FD) may be 1 only while the
  interface is in alt setting 3. Before any alt setting change (`load`: alt 0 for the upload; every
  other command: alt 3) the core checks for a running own image (op 06, then register 00 at 0xf0 =
  0x4D) and writes register 04 = 0 first (`pinnacle_fpkt_quiesce`). `pinmon --i2c --alt N` reads back
  04 = 00 and 05 b3 = 0 before it leaves alt 3, and selects alt 3 again on every way out.
- **Register 05** is written whole when streaming starts (flag select 0 = FLAGB, b4 from
  `--ep2-only`), never kept from an earlier run; `wr` refuses to set its b2/b3 (polarity bits, being
  removed from the HDL).
- **The FX2 boot EEPROM is never written.** The core refuses (in `pinnacle_cfg_xfer`, so for every
  program) config opcode `81` (the firmware's EEPROM write), opcode `01` to I2C 0xA0-0xAF, opcode
  `02` to 0xA0-0xAF with more than the two address bytes in its write phase, and opcode `01` to the
  firmware's pseudo-address 0x10 (it writes FX2 port D directly)
  ([handoff/fx2-vendor-firmware.md](handoff/fx2-vendor-firmware.md) sections 6 and 12). The register
  commands of this tool only ever address the FPGA at I2C 0xf0.
- **FX2 RAM (`fx2-*`).** These use only the EZ-USB core's own request 0xA0 (RAM up/download, handled
  by the FX2 silicon, not by the firmware; it cannot reach the EEPROM), through
  `src/core/pinnacle_fx2ram.c`, which enforces: no RAM read or write unless this run wrote CPUCS
  (0xE600) = 1 first; CPUCS is the only register ever written, one byte, 1 or 0; every transfer lies
  inside one host-reachable RAM range (code 0x0000-0x3FFF on the FX2LP, 0x0000-0x1FFF on the
  Deluxe's FX2 (guess), scratch 0xE000-0xE1FF); reads start on an even address. `fx2-verify` and
  `fx2-dump` only read and always write CPUCS = 0 at the end. `fx2-load` needs `--yes`; if a write or
  the read-back fails it leaves the 8051 **held in reset** (half-written code never runs): replug the
  unit, the vendor firmware boots again from its EEPROM. Nothing else in the process talks to the
  unit meanwhile (the tool holds the unit's lock and opens no stream).

## Commands

| Command | What it does |
|---|---|
| `load IMAGE.rbf [--force] [--design N]` | Power-up if the unit is cold, load the image (alt 0), alt 3, check register 00 = 0x4D and, with `--design`, the design id (hex: 1 dv, 2 acap, 3 aplay, d pinmon, e test / pciprobe). The streams stay off. |
| `regs` | The common registers 00-17, decoded. |
| `cold-check` | Op 06 (is a design running?) and, if so, registers 00-07 at I2C 0xf0. Changes nothing: no alt setting, no write (opening the device claims the interface as every tool does). |
| `reset ADDR`, `release ADDR` | Config op 03 / 04 for one chip, only `f0` (the FPGA's reset, FX2 PA3), `4a` (SAA7113), `54` (ADV7179, FX2 PD1) or `f2` (AC'97 codec, PD3); prints FX2 port D from the reply. For the PA3 and codec reset checks. |
| `rd REG [N]` | N bytes (default 1) from register REG on (hex), one I2C read per 60 bytes. |
| `wr REG BYTE...` | Write bytes (hex) from REG on (auto-increment). |
| `stream [--secs N] [--ctrl HEX] [--dump N] [--out FILE] [--raw FILE]` | Receive the stream with register 04 = HEX (default 01): a status line per second, then per-stream counters. `--dump N` prints the first N records of each stream; `--out` writes every record as `u8 stream, u8 record type, u16 LE length, payload`; `--raw` writes every transfer as `u8 endpoint (0x82 / 0x86), 3 zero bytes, u32 LE length, data` for `parse`. |
| `rate --len L --secs N [--rate US] [--stall MS:EVERY_MS]` | Test-source rate test (registers 07, 08, 04 b1): records of L bytes (4..1020, a multiple of 4; register 07 = L / 4), one every US microseconds (0 = as fast as the image's FIFO takes them: never dropped, the image waits; n: one attempt every n us, dropped whole and counted when there is no room). Every test record is checked (length, contents, counter continuity), records missing by the counter are compared with the drop counts in the packet headers. `--stall`: every EVERY_MS ms the host stops resubmitting its reads for MS ms. |
| `pinmon [--secs N] [--fsel PIN] [--i2c [--alt N]]` | Pin monitor image (design d, [fpga/pinmon/README.md](../fpga/pinmon/README.md)): the snapshots (one per ms on the monitor stream); once a second the frequencies of LLC, BIT_CLK, the PCI clock and the pad `--fsel` selects (a pin number), at the end per pad: level, share of snapshots high, edges per second. `--i2c`: the streams stay off and the newest snapshot is polled over I2C (register 0x40), so it also works in another alt setting: `--alt 0` or `--alt 1` (only these; 1 is the DV alt setting, PCI reset released) is selected meanwhile, after register 04 = 00 and 05 b3 = 0 are read back, and alt 3 again at the end. Edge counts are then only "toggling or not" (8-bit counters, polled every ~20 ms). |
| `trace --out FILE.vcd [--group G] [--div N] [--trig-pin P \| --chan C] [--mode M] [--pre N] [--wait S]` | Pin monitor image: a triggered trace of the 36 pads of group G (0..3, `fpga/pinmon/pads.md`), 1024 samples, one every N+1 IFCLK (default 0: 33 ns per sample, 34 us in all). Trigger on pin P (or channel C of the group), mode `now`, `rise`, `fall`, `edge`, `high` or `low` (default `now`), with N samples before it (default 512); forced if it has not come after S seconds (default 5). Snapshots are off while it runs. The VCD has one wire per pad (named by pin and net) and a `trigger` wire; for groups with 142/143 the I2C traffic in the trace is decoded and printed. `--alt1 S`: arm with the streams off, alt 1 for S seconds without any I2C from the tool, alt 3, then collect (E9: does anything use the I2C bus while PRST# is released). |
| `i2c-wr ADDR SUB BYTE...`, `i2c-rd ADDR SUB [N]` | I2C write / read through the FX2's config ops 01 / 02 (hex) for the SAA7113 (4a) and the ADV7179 (54) only, up to 59 bytes from sub-address SUB on. No FPGA image needed, no alt change. The core's guard still refuses EEPROM addresses (0xA0-0xAF) and 0x10. For the board experiments (handoff/board-unknowns.md section 3). |
| `pci-status` | pciprobe image: control register, status word (fault, code), why the layer was last switched off, the bus lines and pads now, tunnel counters, trace state. No PCI cycle, no alt change beyond the usual alt 3. |
| `pci-off` | Switch the layer off (register 3b, then control 0 through the tunnel). |
| `pci-scan [--no-par] [--repeat N] [--trhfa MS] [--trace FILE ...]` | PCI session: a configuration read with no AD pad high (claimed = IDSEL is not on an AD line, as on the 500), then one per AD pad (2..31, pad order) alone, N times each: ok / target abort / master abort counts, the data, a class (IDs = an ignored address bit, another register = AD2-7, master abort = function number or not IDSEL). Address parity is matched to the predicted PAR (below) unless `--no-par`. |
| `pci-discover [--mem [--lps]] [--out FILE] [--trhfa MS] [--trace FILE ...]` | PCI session: the AD bit-order discovery (`pin_pcidisc` in src/engine/pin_pci.c, docs/handoff/phase1-pci.md section 7): scan, the register-number pads, all 64 combinations of them, BAR0 sizing (one configuration write of all ones). `--mem` adds writes: interrupt line ff and back, Command = memory enable, IntMaskClear, OHCI registers (Version, GUID_ROM, BusID read; ATRetries, BusOptions, FairnessControl all ones and back; ConfigROMhdr per byte lane and back; IntEvent set and cleared), the AD9/AD10 echo test (IR context 0 ContextMatch), Command = 0. `--lps` (implies `--mem`, owner-approved 2026-12-17) adds the link-power stage: HCControlSet (050) with the pads that may be AD19 (LPS; refused if any of them may be softReset AD16 or linkEnable AD17), wait for SCLK (BusOptions stops reading ffffffff, at most 40 reads), ConfigROMhdr per byte lane and back, PHY registers 1-5 and (page 1) 8-15 read through PhyControl (0EC), PHY writes only to register 7 (page select 20, then 00) and register 4 (Pwr_class bit 2 on, then the old value), HCControlClear (054) with the same pads; every check soft. Prints the findings and the map as qsf lines (`--out FILE`); open bits with their candidates and, if the pad-order guess fits them, the guess marked GUESS. Exit 0 only when all 32 are solved. |
| `pci OP... [--no-retry] [--trhfa MS] [--trace FILE ...]` | PCI session running the ops in order (hex; addresses and data as on the AD pads, i.e. pad order): `cfgrd A`, `cfgwr A D[:BE]`, `memrd A`, `memwr A D[:BE]`, `status` (op 6), `delay N` (IFCLK, hex, up to 1000000 = 2^24, 0.56 s), `badpar-a` / `badpar-d` (pciprobe revision 3: the next op's address / write data PAR inverted, E8). Configuration ops get 4 address-stepping clocks. Raw as typed (a target abort is printed and the next op runs); `--par` applies the parity handling and prints the address actually used. Stops at the first fault / refusal. |
| `pci-trace [--out FILE]` | The trace buffer as it is: a table (stdout or FILE) or a VCD (FILE.vcd). `--trace FILE` on the session commands arms the trace before the first cycle (`--trig tunnel,frame,fault,off`, default `tunnel`; `--post N` samples after the trigger, default 384; `--change`: only samples that differ) and writes it after the session. |
| `fx2-verify [--image FILE] [--force] [--chunk N]` | Read-only check of the FX2 RAM route (handoff-2026-12-17.md section 8.7 step 1): `f8` must answer (the vendor firmware runs; `--force` goes on without), CPUCS = 1, the code range of the C2 image (from its records: 0x0000-0x15CC for ee700/ee500) read back over 0xA0 in N-byte transfers (default 512), compared, CPUCS = 0, `f8` must answer again with the same value. Image by PID: `docs/datasheets/fx2-eeprom/ee700.bin` (0212) or `ee500.bin` (0213), found from the current directory or the tool's directory upwards; other models need `--image` (510/710: no dump yet; the Deluxe has no EEPROM firmware). An image for another PID is refused unless `--force`. Bytes the running vendor firmware patches in its own RAM (the descriptor type bytes 0x007D / 0x0121, switched between 02 and 07 by its USBRESET / HISPEED handlers) are listed as expected, not failures. Exit 0 only for a match and the same `f8` answer; 4 for a mismatch or no answer after. |
| `fx2-dump FILE [--range START:LEN] [--chunk N]` | CPUCS = 1, read FX2 RAM (default the whole code RAM; hex START even, inside 0000-3fff or e000-e1ff), CPUCS = 0, write the bytes raw to FILE. Then the `f8` answer. |
| `fx2-load FILE.ihx --yes [--expect HEX] [--chunk N]` | Our own FX2 firmware (steps 2-3): parse the Intel HEX (sdcc `.ihx`; checksums, RAM ranges, an LJMP at 0000 required; a C2 or raw binary is refused), CPUCS = 1, write each segment, read all back and compare, CPUCS = 0, then the `f8` answer (`--expect HEX`: must be that value). **Replaces the running FX2 firmware until the unit is replugged** (RAM only; the EEPROM is never written). On a failed write or read-back the 8051 stays held: replug. |
| `fw-desc-check [--minimal\|--full] [--ihx FILE]` | **Read-only.** The own-firmware image's descriptor block (0x0060-0x01AF) with the PID and HS bmAttributes / bMaxPower patched from the device's own descriptors, compared byte for byte with what the device returns for GET_DESCRIPTOR (device, qualifier, both configurations, strings). Nothing is written. The first hardware step for our firmware. |
| `fw-load [--minimal\|--full] [--ihx FILE] [--alt N] [--no-guid] [--reload] --yes` | Our own FX2 firmware, takeover without re-enumeration (handoff/fx2-own-firmware.md section 8): the vendor answers `f8` (2 bytes), the GUID is read with the vendor firmware into the image's info block (`--no-guid`: not), PID / power patched from the live descriptors, the descriptor compare (**refused on any difference**), CPUCS = 1, write, read back, CPUCS = 0, SET_CONFIGURATION 1 + SET_INTERFACE N (default 0), stale EP1 replies drained, our PROBE must answer `MCFW` for the right board. Default image: the embedded minimal one for the unit's board; `--full`, or a file with `--ihx`. On any failure after the first RAM write: replug the unit (the EEPROM is never written). On the Deluxe our firmware re-enumerates: run `fw-probe` again after ~2 s. Exit 4 for a descriptor / model mismatch. |
| `fw-probe` | Which firmware answers `f8`: the vendor's (its version byte) or ours (protocol, variant, board, USB state, alt, features, FPGA loader state, IFCONFIG, I2CTL, CPUCS, REVID). Changes nothing (opening claims the interface and sends SET_CONFIGURATION, as every command). |
| `fw-info` | Our firmware's host info block: magic, configuration / alt at load time, the GUID and PID stashed by `fw-load`. |
| `fw-echo BYTE...`, `fw-ports`, `fw-fifo-reset` | EP1 round trip; PORT_READ (IOA IOD OEA OED IOE OEE IOC, and what PRST# is doing); FIFORESET. |
| `fw-port-write PORT MASK VALUE...`, `fw-line LINE LEVEL` | Port writes (hex triples, port 0 IOA, 1 IOD, 2 OEA, 3 OED) and named lines (`saa-ce`, `enc-rst`, `prst`, `codec-rst`, `fpga-blk`, `aux`; `low`, `high`, `float`) under the firmware's policy (fx2fw/src/board.h), checked on the host first: a refused request is not sent. PD6 (nCONFIG) and the FPGA config pins are never writable here. |
| `fw-ifclk 30\|48 [--invert]` | IFCLK op. Interlock (firmware and host): 48 MHz only while PRST# (PD2) is driven low; PRST# is never released at 48 MHz. Firmware 1.1 accepts the op only while the FPGA is unconfigured; the normal way is `fw-fpga-load`. |
| `fw-i2c-wr ADDR BYTE...`, `fw-i2c-rd ADDR N [WBYTE...]`, `fw-i2c-speed 100\|400` | I2C through our firmware, 8-bit addresses `4a`, `54`, `f0` only (0xA0-0xAF and everything else refused on the host and in the firmware); write: the bytes as given (first byte = sub-address); read: up to 8 bytes written, then N (1..3d) read. |
| `fw-fpga-load IMAGE.rbf [--design X] [--ep2] [--clocks N] [--pulse US] [--force]` | Load an FPGA image with our firmware's PS loader, after the same lint gate as `load`. Per image (design from `--design` or the file name `dv*`, `acap*`, `aplay*`, `pinmon*`, `pciprobe*`): PRST# asserted, then FPGA_BEGIN with the image's IFCLK (switched while nCONFIG is low: dv / pciprobe / pinmon 30 MHz, acap / aplay 48 MHz), the data over EP1 (62 bytes per round trip) or `--ep2` (EP 0x02, alt 0, high speed), FPGA_END with N extra DCLKs (default 300, guess), and PRST# released only for dv. Unknown design: 30 MHz, PRST# held. |
| `fw-fpga-status`, `fw-fpga-abort`, `fw-alt N` | Loader state (nSTATUS, CONF_DONE, remaining, shifted); stop the loader (never touches nCONFIG); SET_INTERFACE N. |
| `parse RAWFILE [--dump N] [--out FILE] [--vcd FILE] [--ep2-only]` | Offline, no device: runs a `--raw` file through the parser; for a pin monitor stream also the pad table, and `--vcd` writes a whole trace found in it. |

`regs`, `rd`, `wr`, `stream`, `rate`, `pinmon` and `trace` work on the image that is running (a `load`
in an earlier run): they switch its streams off, select alt 3 and check register 00.

Stream options (`stream`, `rate`, `pinmon`, `trace`):

- `--ep2-only`: single-endpoint mode (register 05 b4 set; reads on EP 0x82 only). Default: both.
- `--transfers N`, `--transfer-kb N`: reads queued per endpoint and their size (default 16 x 64 KB;
  `pinmon` and `trace`: 64 x 512 bytes). A bulk read completes only when it is full, so a slow stream
  wants small transfers.
- `--timeout MS`: how long the merge waits for a missing packet before it counts it lost (default 1000).

Exit codes: 0 ok, 1 usage, 2 device error, 4 the data was not as expected (CRC errors, lost packets,
framing errors, bad test records).

## What the counters mean

Per endpoint: packets, CRC errors; then bad headers (good CRC but wrong version, design id, offset or
a reserved stream type) and short bytes (a transfer that was not whole packets: the image never sends
a short packet, so this is a fault). Per stream (src/engine/pin_fpkt.h):

- **lost**: sequence numbers that never arrived. With two endpoints a missing packet is declared lost
  as soon as both endpoints have delivered a later packet of that stream; if one endpoint carries no
  packets of that stream, after `--timeout` (counted in "given up by time/window"). Packets lost at the
  very end of a run (after the last one received) cannot be seen.
- **duplicate**: a packet older than the one expected (normally 0).
- **restarts**: packets with the "first after (re)start" flag (one per stream per run).
- **dropped by the FPGA**: the sum of the per-packet drop counts (records the image could not queue);
  "or more" when a count was saturated (63).
- **framing errors**: a packet's offset field disagreed with the record stream; the parser
  resynchronised at the offset (should be 0). **broken records**: partial records thrown away at a loss
  or framing error; **skipped**: bytes skipped while resynchronising.
- **held max**: the most packets held while waiting for the other endpoint.

The tool also prints the transfers per endpoint, the forced stalls and the longest time an endpoint had
no read queued, and at the end the image's own counters (packets sent, records dropped, overflow).

## Typical runs

```sh
python3 scripts/re/lint_rbf.py fpga/pinmon/out/pinmon.rbf 1,2,3,4,5,6,7,144,127,128,130,131,132,143
MarvinFpgaTool load fpga/pinmon/out/pinmon.rbf --design d
MarvinFpgaTool regs
MarvinFpgaTool rate --len 496 --secs 10                      # expect ~27-28 MB/s, no loss
MarvinFpgaTool rate --len 496 --secs 10 --rate 1 --stall 20:500 --transfers 2 --transfer-kb 16
MarvinFpgaTool stream --secs 2 --dump 4 --raw /tmp/s.raw
MarvinFpgaTool parse /tmp/s.raw
MarvinFpgaTool pinmon --secs 5 --fsel 54                     # 500: FD/IFCLK confirmed if this runs clean
MarvinFpgaTool pinmon --i2c --alt 1 --secs 2                 # PCI pads with PRST# released
MarvinFpgaTool trace --out /tmp/i2c.vcd --group 0 --div 29 --trig-pin 143 --mode fall --pre 100
```

**Address parity.** pciprobe revision 1 drives no PAR (revision 2 drives PAR on 129: the host sees register
41 b6 and switches all of the following off), and the FW3226 target-aborts a cycle whose address
parity is wrong (measured on the 500, 2026-12-17). The undriven PAR line keeps the level the FW3226
last drove (the parity of its last read data). `pci-scan`, `pci-discover` and `pci --par` predict it
and match each configuration address with a filler pad (the measured anchors AD15/22/23/24, ignored
by a type 0 configuration decode), retrying once with the other parity after a target abort; memory
cycles get a "setter" configuration read first (`pin_pci_par_cycle`, src/engine/pin_pci.h).

FX2 RAM route, step 1 (read-only; a 700 here, `-d` picks the unit):

```sh
MarvinFpgaTool --debug fx2-verify                            # expect RESULT: match, f8 65 before and after
MarvinFpgaTool fx2-dump /tmp/fx2ram-700.bin                  # the whole 16 KB, for the record
```

PCI bring-up with pciprobe (the full sequence with expected results: fpga/pciprobe/README.md and
docs/handoff/phase1-pci.md section 12):

```sh
MarvinFpgaTool load fpga/pciprobe/out/pciprobe.rbf          # design e, lint lists checked
MarvinFpgaTool pci-status
MarvinFpgaTool pci status                                    # session: alt 1, enable, op 6, off, alt 3
MarvinFpgaTool pci-scan --trace /tmp/scan.vcd
MarvinFpgaTool pci-discover --out /tmp/admap.txt
MarvinFpgaTool pci-discover --mem --out /tmp/admap.txt
```

The forced-stall test needs a short queue (`--transfers 2 --transfer-kb 16`): reads already queued keep
taking data during a stall, so a stall only bites once they are full. With `--rate 0` the test source
waits for room and nothing is dropped; with `--rate n` a record that finds no room is dropped whole and
counted. The expected result is counted loss of whole records only (the drop counts in the packet
headers match the gaps in the record counter), never a lost packet, a CRC or a framing error. Keep test
records at or below about 500 bytes (the pin monitor's test FIFO is 1 KB, fpga/pinmon/README.md).

## Our own FX2 firmware (`fw-*`)

The host side is `src/core/pinnacle_fx2fw.[ch]` (EP1 client, takeover), the 1394 tunnel's I2C over it
`src/core/p1394_transport_i2c_fx2fw.[ch]`, tests `tests/test_fx2fw_client.c` (built per board, the fake
device uses the firmware's own `fx2fw/src/policy.c`). The `fw-*` commands list the units without the
GUID probe the other commands do (that probe sends vendor config ops, which our firmware answers
UNKNOWN_OP). Every command but `fw-load`, `fw-desc-check` and `fw-probe` needs our firmware running.

Images: the four generated C arrays in `src/core/fx2fw_images/` are committed (owner, 2026-12-18) and
built into the core (`cmake/fx2fw_images.cmake`); `scripts/fx2fw-embed.sh` regenerates them from
`fx2fw/` (sdcc 4.6), `scripts/fx2fw-embed.sh --check` (the ctest `fx2fw_images_current`, skipped without
sdcc 4.6) fails when they differ from what `fx2fw/` builds now. A file can always be given with `--ihx`.

First hardware run (500/700, minimal image, nothing else open on the unit):

```
MarvinFpgaTool --debug fw-probe                  # Firmware: vendor (f8 answers 65)
MarvinFpgaTool --debug fw-desc-check             # Descriptors: identical (... bytes compared), RESULT: OK
MarvinFpgaTool --debug fw-load --minimal --yes   # ... CPUCS = 0 written, SET_CONFIGURATION 1 + SET_INTERFACE 0: OK,
                                                 # Firmware: ours (MCFW) ... minimal ..., RESULT: OK
MarvinFpgaTool --debug fw-probe                  # again, from a new process: ours, configuration 1, alt 0
MarvinFpgaTool --debug fw-info                   # MCIB, the GUID read before the load
MarvinFpgaTool --debug fw-echo 01 02 03          # Echo: 3 bytes back, identical
```

Then replug and run `fw-probe` once more: the vendor firmware is back.

