# aplay: analog playout image (design id 3, 700/710 only)

Spec (stream, registers, status, safety, host set-up): [docs/handoff/aplay-image.md](../../docs/handoff/aplay-image.md).
**Never loaded on hardware yet.** Before the first load: an independent review of the pixel-bus
pads (47-53, 55; section 2 of the spec) and the host sequence that tri-states the SAA7113's VPO first.

| File | What |
|---|---|
| `aplay.v` | top level (IFCLK side): registers, FX2 OUT reader (SLRD via a PLL at 48 MHz), record parser + dispatcher (line records with their audio into the slots), status, pad gating |
| `aplay_video.v` | LLC side: BT.656 raster (PAL/NTSC), test patterns, line player (3 slots, per-line audio copy / silence fill), pixel output stage |
| `aplay_audio.v` | BIT_CLK side: AC-link (commands as rawcap, PCM out slots 3/4), one sample per frame from the line FIFO |
| `aplay_afifo.v` | dual-clock audio FIFO LLC -> BIT_CLK (gray pointers) |
| `slrd_sweep.sh` | builds SLRD PLL phase variants for the first hardware run |
| `../common/fx2_out_rd.v` | FX2 OUT FIFO reader (new, shared) |
| `../common/fx2_bus_arb.v` | FD bus sharing with `pkt_in` for the status-IN variant (new, shared) |

Build (Quartus 11.0 under FEX-Emu in the OrbStack VM `re`, launcher `fpga/tools/quartus`, then the
two-gate lint):

```
fpga/aplay/build.sh        # out/aplay.rbf     IFCLK 48 MHz, no status-IN path, FD never driven
fpga/aplay/build.sh 30     # out/aplay30.rbf   IFCLK 30 MHz fallback, no PLL
fpga/aplay/build.sh si     # out/aplay_si.rbf  STATUS_IN = 1 (needs a firmware layout with an IN FIFO)
fpga/aplay/slrd_sweep.sh   # out/aplay_ps<PS>.rbf  SLRD phase variants (spec section 7)
```

Reports land in `out/` (`<img>.fit.rpt`, `<img>.sta.rpt` slow model, `<img>_fast.sta.rpt` fast model;
IFCLK 48 MHz except the 30 build). The lint is seed-sensitive: if it fails, try other seeds (`SEED=n fpga/aplay/build.sh`) and put a
clean one into `aplay.qsf`.

Simulation: `fpga/sim/run_aplay.sh` (about 15 minutes; `quick` = the host scenario only, ~5 min).
`fpga/sim/aplay_gen.c` builds the OUT stream with the real host writer (`src/engine/pin_aplay.c`),
`fpga/sim/aplay_fx2_model.v` is the FX2 (OUT EP2/EP6 quad, IN EP8), `tb_aplay.v` has the AC'97 codec
model, a BT.656 checker, an SAA7113 VPO driver (contention check) and the pad-release tests (LLC /
BIT_CLK stopped, PA3), `check_aplay.py` checks timing rules, A/V lock and counters.

First hardware test (no host stream): follow the precondition sequence in the spec, section 6
(SAA7113 VPO off and read back, ADV7179 set-up, load, `wr 21 01` bars, `wr 20 02` PIXOE, TR07 toggle;
turn-off order). Luma ramp for E7: `wr 21 02`. Playing a host stream needs our FX2 firmware (alt 2,
AUTOOUT on EP2/EP6) and a tool command for it (not written yet).
