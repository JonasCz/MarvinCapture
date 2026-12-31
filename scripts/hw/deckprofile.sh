#!/bin/sh
# Builds deckprofile (deckprofile.c) next to the core of the Windows build (which must have been built; Git Bash).
set -e
cd "$(dirname "$0")/../.."
export PATH="/c/msys64/ucrt64/bin:$PATH"
B=build/windows-x86_64/core
FF=third_party/ffmpeg-windows-x86_64
gcc -O2 -Wall -DMARVIN_BUILDING_LIBRARY '-DMARVIN_APP_VERSION="dev"' -Isrc/engine -Isrc/api -Isrc/core -Isrc/sinks -Isrc/playout -Idecode/ycdecode/include -I$FF/include \
    $(pkg-config --cflags libusb-1.0 2>/dev/null) scripts/hw/deckprofile.c src/api/marvin_api.c -o $B/deckprofile.exe \
    -Wl,--wrap=marvin_deck_async_start_query,--wrap=marvin_deck_async_poll,--wrap=marvin_previewer_push_dv,--wrap=hdv_error_analyze \
    -L$FF/lib $B/libmarvin_engine.a $B/libmarvin_devsel.a $B/libmarvin_dvout.a $B/src/playout/libmarvin_playout_pure.a -lwinmm \
    $B/src/sinks/libmarvin_sinks.a $B/libmarvin_hw_core.a -lusb-1.0 -lavrt -lpowrprof -lavfilter -lavformat -lavcodec -lmfuuid \
    -lstrmiids -lavutil -lm -luser32 -lbcrypt -latomic $B/src/engine/libmarvin_engine_pure.a $B/libmarvin_fs.a \
    -lshell32 -lole32 -lcfgmgr32 -lwinhttp -luuid
echo "$B/deckprofile.exe"
