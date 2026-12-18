# aplay: analog playout image (design id 3, 700/710 only)

Spec (stream, registers, status, safety, host set-up): [docs/handoff/aplay-image.md](../../docs/handoff/aplay-image.md).
**Never loaded on hardware yet.** Before the first load: an independent review of the pixel-bus
pads (47-53, 55; section 2 of the spec) and the host sequence that tri-states the SAA7113's VPO first.

| File | What |
|---|---|
| `aplay.v` | top level (IFCLK side): registers, FX2 OUT reader, record parser + dispatcher, slot/audio writers, status |
| `aplay_video.v` | LLC side: BT.656 raster (PAL/NTSC), test patterns, line player (3 slots), pixel output stage |
| `aplay_audio.v` | BIT_CLK side: AC-link (commands as rawcap, PCM out slots 3/4), sample player against S |
| `aplay_afifo.v` | dual-clock audio FIFO (gray pointers) |
| `../common/fx2_out_rd.v` | FX2 OUT FIFO reader (new, shared) |
| `../common/fx2_bus_arb.v` | FD bus sharing with `pkt_in` for the status-IN variant (new, shared) |

Build (Quartus 11.0 in the OrbStack VM `re`, then the two-gate lint):

```
fpga/aplay/build.sh        # out/aplay.rbf     default: no status-IN path, FD never driven
fpga/aplay/build.sh si     # out/aplay_si.rbf  STATUS_IN = 1 (needs a firmware layout with an IN FIFO)
```

Reports land in `out/` (`aplay.fit.rpt`, `aplay.sta.rpt` at IFCLK 30 MHz, `aplay48.sta.rpt` with IFCLK
48 MHz). The lint is seed-sensitive: if it fails, try other seeds (`SEED=n fpga/aplay/build.sh`) and put a
clean one into `aplay.qsf`.

Simulation: `fpga/sim/run_aplay.sh` (about 10 minutes; `quick` = the host scenario only, ~3 min).
`fpga/sim/aplay_gen.c` builds the OUT stream with the real host writer (`src/engine/pin_aplay.c`),
`fpga/sim/aplay_fx2_model.v` is the FX2 (OUT EP2/EP6 quad, IN EP8), `tb_aplay.v` has the AC'97 codec
model and a BT.656 checker, `check_aplay.py` checks timing rules and counters.

First hardware test (no host stream): ADV7179 and SAA7113 set-up as in the spec section 6, then
`T load fpga/aplay/out/aplay.rbf --design 3`, `T wr 21 01` (bars), `T wr 20 02` (PIXOE; after the SAA7113 VPO is off), the ADV7179 TR07 toggle (`T i2c-wr 54 07 88`, `T i2c-wr 54 07 08`); luma ramp for E7: `T wr 21 02`. The tool loads in alt 0 and runs in alt 3; playing a host stream needs our FX2 firmware (alt 2 with AUTOOUT on EP2/EP6) and a tool command for it (not written yet).
