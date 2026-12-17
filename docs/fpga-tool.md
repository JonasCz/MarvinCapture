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

- **The lint gate.** `load` refuses an image unless `IMAGE.rbf.lint` exists and holds the CRC-32 of the
  image. `scripts/re/lint_rbf.py IMAGE.rbf ALLOW` writes that file only when every pad outside the
  image's allow-list classifies as an input or unused (every `fpga/<image>/build.sh` runs it). `--force`
  loads anyway: only for an image you have checked by other means.
- **The FX2 boot EEPROM is never written.** The core refuses (in `pinnacle_cfg_xfer`, so for every
  program) config opcode `81` (the firmware's EEPROM write), opcode `01` to I2C 0xA0-0xAF and opcode
  `02` to 0xA0-0xAF with more than the two address bytes in its write phase
  ([handoff/fx2-vendor-firmware.md](handoff/fx2-vendor-firmware.md) sections 6 and 12). The register
  commands of this tool only ever address the FPGA at I2C 0xf0.

## Commands

| Command | What it does |
|---|---|
| `load IMAGE.rbf [--force] [--design N]` | Power-up if the unit is cold, load the image (alt 0), alt 3, check register 00 = 0x4D and, with `--design`, the design id (hex: 1 dv, 2 acap, 3 aplay, d pinmon, e test). The streams stay off. |
| `regs` | The common registers 00-17, decoded. |
| `rd REG [N]` | N bytes (default 1) from register REG on (hex), one I2C read per 60 bytes. |
| `wr REG BYTE...` | Write bytes (hex) from REG on (auto-increment). |
| `stream [--secs N] [--ctrl HEX] [--dump N] [--out FILE] [--raw FILE]` | Receive the stream with register 04 = HEX (default 01): a status line per second, then per-stream counters. `--dump N` prints the first N records of each stream; `--out` writes every record as `u8 stream, u8 record type, u16 LE length, payload`; `--raw` writes every transfer as `u8 endpoint (0x82 / 0x86), 3 zero bytes, u32 LE length, data` for `parse`. |
| `rate --len L --secs N [--rate US] [--stall MS:EVERY_MS]` | Test-source rate test (registers 07, 08, 04 b1): records of L bytes (4..1020, a multiple of 4; register 07 = L / 4), one every US microseconds (0 = as fast as the image's FIFO takes them: never dropped, the image waits; n: one attempt every n us, dropped whole and counted when there is no room). Every test record is checked (length, contents, counter continuity), records missing by the counter are compared with the drop counts in the packet headers. `--stall`: every EVERY_MS ms the host stops resubmitting its reads for MS ms. |
| `pinmon [--secs N] [--fsel PIN] [--i2c [--alt N]]` | Pin monitor image (design d, [fpga/pinmon/README.md](../fpga/pinmon/README.md)): the snapshots (one per ms on the monitor stream); once a second the frequencies of LLC, BIT_CLK, the PCI clock and the pad `--fsel` selects (a pin number), at the end per pad: level, share of snapshots high, edges per second. `--i2c`: the streams stay off and the newest snapshot is polled over I2C (register 0x40), so it also works in another alt setting: `--alt 1` selects the DV alt setting (PCI reset released) meanwhile and goes back to 3 at the end. Edge counts are then only "toggling or not" (8-bit counters, polled every ~20 ms). |
| `trace --out FILE.vcd [--group G] [--div N] [--trig-pin P \| --chan C] [--mode M] [--pre N] [--wait S]` | Pin monitor image: a triggered trace of the 36 pads of group G (0..3, `fpga/pinmon/pads.md`), 1024 samples, one every N+1 IFCLK (default 0: 33 ns per sample, 34 us in all). Trigger on pin P (or channel C of the group), mode `now`, `rise`, `fall`, `edge`, `high` or `low` (default `now`), with N samples before it (default 512); forced if it has not come after S seconds (default 5). Snapshots are off while it runs. The VCD has one wire per pad (named by pin and net) and a `trigger` wire. |
| `parse RAWFILE [--dump N] [--out FILE] [--vcd FILE] [--ep2-only]` | Offline, no device: runs a `--raw` file through the parser; for a pin monitor stream also the pad table, and `--vcd` writes a whole trace found in it. |

Every command but `load` and `parse` works on the image that is running (a `load` in an earlier run);
it checks register 00 first.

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

The forced-stall test needs a short queue (`--transfers 2 --transfer-kb 16`): reads already queued keep
taking data during a stall, so a stall only bites once they are full. With `--rate 0` the test source
waits for room and nothing is dropped; with `--rate n` a record that finds no room is dropped whole and
counted. The expected result is counted loss of whole records only (the drop counts in the packet
headers match the gaps in the record counter), never a lost packet, a CRC or a framing error. Keep test
records at or below about 500 bytes (the pin monitor's test FIFO is 1 KB, fpga/pinmon/README.md).
