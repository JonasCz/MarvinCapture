# decode/codec: tools for the acap lossless line codec

The codec itself is `src/engine/pin_codec.{c,h}` (built into `pinnacle_engine_pure`, unit test
`tests/engine/test_pin_codec.c`). The bitstream, the layers and the measurements are in
[docs/handoff/codec-reference.md](../../docs/handoff/codec-reference.md). This folder holds the
research and golden-vector tools around it; they are not part of the main build.

```sh
cmake -S decode/codec -B build/wip-codec -DCMAKE_BUILD_TYPE=Release   # -DCODEC_SANITIZE=ON: ASan + UBSan
cmake --build build/wip-codec && ctest --test-dir build/wip-codec
export MARVIN_CAPTURES="$PWD/decode/captures"   # default: ../captures from the working directory
build/wip-codec/codec_bench -f 2                 # every source, every layer combination
```

- `codec_bench [-f frames] [-s source] [-q] [-c bytes]`: bits per sample per layer combination for
  each capture (rawcap S-Video Y / C, composite, the BT.656 AVI) and for the synthetic pictures;
  every line is decoded and compared (exit code 1 on any mismatch); encoder and decoder ns per
  sample. `-c` cuts each line record into segments of that many bytes (acap `seg_len`), each lane
  taking its share. `-s synth` needs no captures (use it for a phone benchmark).
- `codec_bench -t PRED FLAGS BLOCK synth-y|synth-c LINE [COUNT]`: golden vectors for the HDL test
  bench: per sample `i,x,p,cls,ctx,k,z,A,R,use_med,block_raw,group`, then the coded bytes in hex
  (synthetic source, deterministic). Example: `-t 2 0x12 2 synth-y 100 2` (LS 2-D, KCLASS + SWITCH;
  REF is added by the encoder).
- `codec_bench -w FILE [frames] [yodd]`: writes the synthetic pictures as raw S-Video pairs (C, Y with
  yodd = 1), 625 x 864 pairs per frame: stimulus for the acap coder benches (`fpga/sim/run_acap.sh coder`).
- `codec_fit PRED SOURCE...`: least-squares weights for a predictor set with the codec's own taps,
  classifier and edge rules, printed as the C initializer for `g_sets`. Sources:
  `raw:REL:FRAC:LANE:W:LINES` (LANE 0 = even byte) or `avi:REL:SKIP:FRAMES:PLANE`. Changing weights
  changes the format (new predictor id or version, doc, golden vector in the test).
- `codec_cvbs [-r R] [-L L] [-c chunks] [-n samples] [-f fitsrc] NAME=PATH:STRIDE:PHASE | NAME=sv:PATH:YODD ...`:
  the composite (one-lane) predictor study for araw ([acap-image.md](../../docs/handoff/acap-image.md)
  section 15): cuts each source into records of R samples as the coder does (2-D only with L samples of
  history, 1-D restart every 64 records), ranks predictor candidates by their exact coded size (its own
  cost model; the unit test checks that model against pin_codec) and fits least-squares candidates.
  `STRIDE 1` = a decimated `.u8` (fw-acap-capture composite), `2` = rawcap pairs; `sv:` makes composite
  from an S-Video rawcap (Y + C - 128). Absolute paths.
- `codec_synth.h`: the synthetic natural-ish pictures (not real footage); `codec_io.h`: loaders.
