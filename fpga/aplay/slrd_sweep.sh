#!/bin/sh
# Builds aplay with several SLRD PLL phases (aplay-image.md section 7, "SLRD at 48 MHz"): each image
# out/aplay_ps<PS>.rbf has SLRD launched 20833 - PS ps ahead of IFCLK. More lead (smaller PS) moves
# the SLRD edge earlier at the FX2 (more setup, less hold). The PLL steps in ~186 ps.
#   fpga/aplay/slrd_sweep.sh [PS...]      default: 19350 18980 18600 (the default image is 19723)
set -e
here="$(cd "$(dirname "$0")" && pwd)"
for ps in ${*:-19350 18980 18600}; do
    PS=$ps "$here/build.sh" || echo "PS=$ps: build or lint FAILED"
done
