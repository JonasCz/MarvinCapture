# Pinnacle Studio 500-USB open driver -- round-13 hardware scripts: shared library (sourced, not run).
#
# The set-up it describes: ONE playout box (a MovieBox Deluxe or a 700-USB running the aplay image,
# S-Video and composite out at the same time) and one or more CAPTURE boxes recording at once (any of
# the 500, 510, 700, each on its own input: one on S-Video, one on composite). Roles come from the
# environment or a config file (R13_CONF, a shell file setting the same variables):
#
#   PLAYOUT="deluxe"                     model[@SELECTOR]: deluxe | 700 | 710 | none
#   CAPTURE="500:svideo 510:composite"   model[@SELECTOR]:INPUT ... (500 | 510 | 700 | 710; svideo | composite)
#   STD=pal | ntsc
#   OUT=build/hw-tests-round13          output root (one directory per box: MODEL-SERIAL, or MODEL-usbBUS-PORTS)
#   TOOL=.../MarvinFpgaTool  CLI=.../MarvinCaptureCLI  ANACHECK=.../anacheck
#   DRY_RUN=1                           print the commands, run nothing (also: --dry-run)
#   R13_DUMP=0                          no transfer dumps (--raw; acap ~1.3 GB a minute per box): no anacheck then
#   R13_AVI=0                           no capture outputs (no --out: acap BASE.avi + BASE.wav, ~1.25 GB a minute
#                                       per box; araw BASE.u8 + .wav + .txt): only the log and its summary (default 1)
#   DV_RX="500"                         DV tests only: the box running the dv image (model[@SELECTOR])
#   DV_TX="deluxe"                      DV tests only: the box sending DV over the FireWire cable (model[@SELECTOR]
#                                       or none = a camera / deck / other source of yours). The tool does not
#                                       drive it (the Deluxe plays through the vendor MarvinPlayoutDV); DV_TX_CMD
#                                       (a shell command) is started in the background for each run if set.
#   R13_FORCE_BUS=1                     go on although two captures share a USB bus (they will lose data)
#   BUS_MAX_MBS=30                      what one USB 2.0 bus is allowed to carry (MB/s, with margin)
#   DELUXE_I2C_KHZ=100                  the Deluxe's I2C fallback (default 400 kHz since fw 0.7, as every box;
#                                       the app's [USB] deluxe_i2c_khz=100). Every Deluxe step dumps all 128 ID
#                                       EEPROM bytes before and after and compares them (deluxe-ee-guard.sh;
#                                       a difference stops the script, exit 5). DELUXE_EE_REF=FILE: compare with
#                                       a known dump (docs/datasheets/fx2-eeprom/deluxe-<serial>.bin)
#   R13_510_OK=1                        load images on a 510 without the first510 marker (see below)
#
# 510 ordering: `round13-analog.sh first510` writes OUT/510-SERIAL/first510.ok when the first contact
# passes; every other step refuses to load firmware or an image onto that 510 without it (R13_510_OK=1
# overrides).
#
# SELECTOR picks one unit when there are several of a model: its USB id as MarvinCaptureCLI
# --list-devices prints it (usb:BUS-PORT.PORT...) or its label serial (...61702907, the last 8 digits
# are enough). Both MarvinFpgaTool and MarvinCaptureCLI take either with -d (pin_devsel_pick); the
# library always passes the USB id (stable while the unit stays plugged into the same port, also
# across our firmware's takeover and the Deluxe's re-enumeration).
#
# USB bandwidth rule (two analog captures from one Mac): every capture box must be on its own USB
# bus (root hub / controller) unless the sum of their rates fits one bus: acap ~21.5 MB/s, araw coded
# ~11 MB/s (uncoded 27), USB 2.0 bulk ~35-40 MB/s in practice, BUS_MAX_MBS 30 with margin. Two acap on
# one bus (a shared hub, a dock, both on one controller) do not fit: refused. A box behind a hub only
# warns (the hub shares its bandwidth with whatever else is on it). The bus is the number in the USB id
# (libusb bus = root hub; on macOS one per controller / USB-C port; a USB 3 hub puts all its USB 2
# devices on one bus). The playout box's internal sources (bars, counter + flash + beep) need no USB
# bandwidth; a host stream to aplay (~21 MB/s) would count like a capture.
#
# Functions (bash 3.2: indexed arrays only):
#   r13_init "$@"           options --dry-run, --conf FILE, --out DIR; leaves the rest in R13_ARGS
#   r13_roles               resolves PLAYOUT / CAPTURE to units: P_*, CAP_ID[i], CAP_MODEL[i], CAP_SERIAL[i],
#                           CAP_INPUT[i], CAP_DIR[i], CAP_KEY[i], NCAP
#   r13_show                prints the roles, buses, hub depth
#   r13_check_buses MODE    MODE acap | araw | araw-raw: refuses (exit 3) when two captures overload one bus
#   r13_check_disk MODE SECS  refuses when what the captures write will not fit: the dumps (R13_DUMP) and
#                           the outputs (R13_AVI), SECS of capture per box in all
#   r13_tool ID ARGS...     MarvinFpgaTool -d ID ARGS (dry run: printed)
#   r13_firmware ID MODEL   our full firmware on the unit (skipped when it already runs) + power up
#   r13_capture_all TAG SECS IMAGE [fw-acap-capture options; {BASE} = the box's DIR/TAG]
#                           every capture box: image loaded first (one by one), then the captures start
#                           together (background, common start) and are waited for; per box
#                           DIR/TAG.raw (the transfer dump, R13_DUMP), DIR/TAG.log, DIR/TAG.* outputs (R13_AVI)
#   r13_check_all TAG [anacheck options]   anacheck per box -> DIR/TAG.check, a summary line per box;
#                           a box without video (acap: lines 0, araw: records 0) fails
#   r13_playout_setup SOURCE  r13_playout_load + r13_playout_config SOURCE on the playout box
#   r13_playout_load        firmware + the shipped aplay image on the playout box
#   r13_playout_config SOURCE  the player's devices after any aplay image is loaded: SAA CE, VPO off,
#                           ADV7179 for S-Video and composite at once (MR3 = 0x08), codec, source, PIXOE.
#                           SOURCE bars | flash (counter + flash every 50 frames + beep) | ramp | host
#                           | grey (21 = 33: counter + flash, mid-grey field, silence) | grey-tone (13: the same with the
#                           1 kHz tone: every AC-link slip a click) | bars-silent (31) | ramp-silent (32)
#                           (no test pattern: the host streams, fw-aplay-out)
#   r13_load ID MODEL IMAGE LOG   power cycle (not the Deluxe), fw-fpga-load IMAGE (--dev-image when not a
#                           shipped one: its .lint must pass); output to LOG; returns 1 on failure
#   r13_video_lines LOG     lines with video from a fw-acap-capture log (araw: raw records); "" = no summary
#   r13_run_valid LOG [novideo]  0 when LOG has RESULT OK and video (novideo: the summary is enough)
#   r13_deluxe_ee ID MODEL WHEN  a Deluxe: its ID EEPROM dumped and compared (deluxe-ee-guard.sh); others: nothing
#   r13_tool_out ID ARGS... MarvinFpgaTool -d ID ARGS, output to stdout (dry run: the command, to stderr)
#   r13_dv_roles            DV_RX / DV_TX to units: DVR_ID, DVR_MODEL, DVR_KEY, DVR_DIR, DVT_ID, DVT_MODEL
#   r13_summary LINE        appends to OUT/summary.txt and prints

R13_HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
# shellcheck source=deluxe-ee-guard.sh
. "$R13_HERE/scripts/hw/deluxe-ee-guard.sh"
r13_fail=0

r13_log() { echo "$*"; [ -n "${OUT:-}" ] && [ "${DRY_RUN:-0}" != 1 ] && echo "$*" >> "$OUT/round13.log"; return 0; }
r13_summary() { echo "$*"; [ "${DRY_RUN:-0}" != 1 ] && echo "$*" >> "$OUT/summary.txt"; return 0; }
r13_die() { echo "round13: $*" >&2; exit 3; }

r13_init() {
    R13_ARGS=()
    while [ $# -gt 0 ]; do
        case "$1" in
            --dry-run) DRY_RUN=1; shift ;;
            --conf) R13_CONF="$2"; shift 2 ;;
            --out) OUT="$2"; shift 2 ;;
            *) R13_ARGS+=("$1"); shift ;;
        esac
    done
    if [ -n "${R13_CONF:-}" ]; then
        [ -f "$R13_CONF" ] || r13_die "no config file $R13_CONF"
        # shellcheck disable=SC1090
        . "$R13_CONF"
    fi
    PLAYOUT="${PLAYOUT:-deluxe}"
    CAPTURE="${CAPTURE:-500:composite}"
    STD="${STD:-pal}"
    OUT="${OUT:-$R13_HERE/build/hw-tests-round13}"
    DRY_RUN="${DRY_RUN:-0}"
    BUS_MAX_MBS="${BUS_MAX_MBS:-30}"
    TOOL="${TOOL:-${MARVIN_FPGA_TOOL:-$R13_HERE/build/macos-arm64/dist/MarvinFpgaTool}}"
    CLI="${CLI:-$R13_HERE/build/macos-arm64/dist/MarvinCaptureCLI}"
    ANACHECK="${ANACHECK:-$R13_HERE/build/macos-arm64/core/tests/anacheck}"
    IMG="${IMG:-$R13_HERE/fpga/acap/out}"
    APLAY_IMG="${APLAY_IMG:-$R13_HERE/fpga/aplay/out/aplay.rbf}"
    mkdir -p "$OUT"
}

# model name of a USB PID (pinnacle_model.c)
r13_model_of_pid() {
    case "$1" in
        0213) echo 500 ;; 0223) echo 510 ;; 0212) echo 700 ;; 0224) echo 710 ;; 0206) echo deluxe ;;
        *) echo "pid$1" ;;
    esac
}

# the device list: DEV_ID[i] DEV_MODEL[i] DEV_SERIAL[i] (label digits or ""), NDEV
r13_devices() {
    DEV_ID=(); DEV_MODEL=(); DEV_SERIAL=(); NDEV=0
    local lines
    if [ -x "$CLI" ]; then
        # Harmless to a unit another step left running (e.g. a 700 playing bars after a fw-script
        # exited with PA3 low): the listing reads a free unit's serial passively
        # (pinnacle_identify_guid: no SET_CONFIGURATION to a configured unit, so our firmware does
        # not raise PA3; only PROBE + INFO on EP1, or the vendor firmware's 80 03 08 read).
        # Before that fix (2026-12-19) this call stopped the running image.
        lines="$("$CLI" --list-devices 2>/dev/null | sed -n 's/^  \(usb:[^ ]*\) .* 2304:\([0-9a-f]*\) *\([^ ]*\) .*/\1 \2 \3/p')"
    fi
    if [ -z "${lines:-}" ] && [ "$DRY_RUN" = 1 ]; then
        # no units (or no CLI) in a dry run: stand-ins, so the flow can be read
        echo "(dry run: no units found: using stand-ins usb:1-1 deluxe, usb:2-1 500, usb:3-1 510, usb:4-1 700)"
        lines="usb:1-1 0206 ...00000001
usb:2-1 0213 ...61702907
usb:3-1 0223 ...00000510
usb:4-1 0212 ...00000700"
    fi
    while read -r id pid ser; do
        [ -n "$id" ] || continue
        DEV_ID[$NDEV]="$id"
        DEV_MODEL[$NDEV]="$(r13_model_of_pid "$pid")"
        case "$ser" in ...*) ser="${ser#...}"; ser="${ser%% *}" ;; *) ser="" ;; esac
        DEV_SERIAL[$NDEV]="$ser"
        NDEV=$((NDEV + 1))
    done <<EOF
$lines
EOF
}

# r13_pick SPEC -> R_ID R_MODEL R_SERIAL (SPEC = model[@selector])
r13_pick() {
    local spec="$1" model sel hits=0 i
    model="${spec%%@*}"; sel=""
    [ "$model" != "$spec" ] && sel="${spec#*@}"
    R_ID=""; R_MODEL="$model"; R_SERIAL=""
    for ((i = 0; i < NDEV; i++)); do
        [ "${DEV_MODEL[$i]}" = "$model" ] || continue
        if [ -n "$sel" ]; then
            local s="${sel#...}"
            if [ "${DEV_ID[$i]}" != "$sel" ] && { [ -z "${DEV_SERIAL[$i]}" ] || [ "${DEV_SERIAL[$i]%$s}" = "${DEV_SERIAL[$i]}" ]; }; then
                continue
            fi
        fi
        hits=$((hits + 1)); R_ID="${DEV_ID[$i]}"; R_SERIAL="${DEV_SERIAL[$i]}"
    done
    [ "$hits" -eq 0 ] && r13_die "no $spec unit found (see $CLI --list-devices)"
    [ "$hits" -gt 1 ] && r13_die "$hits $model units: pick one as $model@usb:BUS-PORT or $model@SERIAL"
    return 0
}

# per-box directory name: MODEL-SERIAL, or MODEL-usbBUS-PORTS when the serial is not known
r13_key() { if [ -n "$2" ]; then echo "$1-$2"; else echo "$1-$(echo "$3" | tr -c 'A-Za-z0-9.\n' '-' | sed 's/^usb-/usb/')"; fi; }

# r13_box_dir ID MODEL: OUT/MODEL-SERIAL of the unit with USB id ID (r13_devices must have run)
r13_box_dir() {
    local i serial=""
    for ((i = 0; i < ${#DEV_ID[@]}; i++)); do [ "${DEV_ID[$i]}" = "$1" ] && serial="${DEV_SERIAL[$i]}"; done
    echo "$OUT/$(r13_key "$2" "$serial" "$1")"
}

r13_bus_of() { local b="${1#usb:}"; echo "${b%%-*}"; }
r13_hubs_of() { local p="${1#*-}"; echo "$p" | awk -F. '{print NF - 1}'; }

r13_roles() {
    r13_devices
    P_ID=""; P_MODEL=""; P_SERIAL=""
    if [ "$PLAYOUT" != none ]; then
        r13_pick "$PLAYOUT"; P_ID="$R_ID"; P_MODEL="$R_MODEL"; P_SERIAL="$R_SERIAL"
        case "$P_MODEL" in deluxe|700|710) ;; *) r13_die "playout on a $P_MODEL: no video out (deluxe, 700, 710)" ;; esac
        P_KEY="$(r13_key "$P_MODEL" "$P_SERIAL" "$P_ID")"; P_DIR="$OUT/$P_KEY"; mkdir -p "$P_DIR"
    fi
    CAP_ID=(); CAP_MODEL=(); CAP_SERIAL=(); CAP_INPUT=(); CAP_DIR=(); CAP_KEY=(); NCAP=0
    local e j
    for e in $CAPTURE; do
        local spec="${e%:*}" input="${e##*:}"
        [ "$spec" != "$e" ] || input="composite"
        case "$input" in svideo|composite) ;; *) r13_die "capture $e: input svideo or composite" ;; esac
        r13_pick "$spec"
        case "$R_MODEL" in 500|510|700|710) ;; deluxe) echo "note: analog capture on the Deluxe is untested (same FPGA wiring as the 500, docs/board-schematic.md 8; no POWER op)" ;; *) r13_die "unknown capture model $R_MODEL" ;; esac
        [ "$R_ID" = "$P_ID" ] && r13_die "$R_ID is the playout box: one image at a time, it cannot capture too"
        for ((j = 0; j < NCAP; j++)); do [ "${CAP_ID[$j]}" = "$R_ID" ] && r13_die "$R_ID given twice"; done
        CAP_ID[$NCAP]="$R_ID"; CAP_MODEL[$NCAP]="$R_MODEL"; CAP_SERIAL[$NCAP]="$R_SERIAL"; CAP_INPUT[$NCAP]="$input"
        CAP_KEY[$NCAP]="$(r13_key "$R_MODEL" "$R_SERIAL" "$R_ID")"; CAP_DIR[$NCAP]="$OUT/${CAP_KEY[$NCAP]}"
        mkdir -p "${CAP_DIR[$NCAP]}"
        NCAP=$((NCAP + 1))
    done
    [ "$NCAP" -gt 0 ] || r13_die "no capture box (CAPTURE=\"500:composite ...\")"
    trap r13_deluxe_ee_end EXIT
}

# at the end of every script (EXIT trap set by r13_roles / r13_dv_roles): every Deluxe in a role gets
# its ID EEPROM dumped and compared once more (the "after" of the last step; a playout Deluxe too)
r13_deluxe_ee_end() {
    local rc=$? i
    [ -n "${P_ID:-}" ] && r13_deluxe_ee "$P_ID" "${P_MODEL:-}" "end"
    for ((i = 0; i < ${NCAP:-0}; i++)); do r13_deluxe_ee "${CAP_ID[$i]}" "${CAP_MODEL[$i]}" "end"; done
    [ -n "${DVR_ID:-}" ] && r13_deluxe_ee "$DVR_ID" "${DVR_MODEL:-}" "end"
    [ -n "${DVT_ID:-}" ] && r13_deluxe_ee "$DVT_ID" "${DVT_MODEL:-}" "end"
    exit $rc
}

r13_show() {
    [ -n "$P_ID" ] && r13_log "playout: $P_MODEL ${P_SERIAL:+...$P_SERIAL }$P_ID (bus $(r13_bus_of "$P_ID"), hubs $(r13_hubs_of "$P_ID"))"
    local i
    for ((i = 0; i < NCAP; i++)); do
        r13_log "capture $i: ${CAP_MODEL[$i]} ${CAP_SERIAL[$i]:+...${CAP_SERIAL[$i]} }${CAP_ID[$i]} on ${CAP_INPUT[$i]} (bus $(r13_bus_of "${CAP_ID[$i]}"), hubs $(r13_hubs_of "${CAP_ID[$i]}")) -> ${CAP_DIR[$i]}"
        if [ "${CAP_MODEL[$i]}" = 510 ]; then
            if [ -f "${CAP_DIR[$i]}/first510.ok" ]; then r13_log "  510: first contact passed (${CAP_DIR[$i]}/first510.ok)"
            else r13_log "  510: no first510.ok yet: run 'round13-analog.sh first510' first (R13_510_OK=1 overrides)"; fi
        fi
    done
}

r13_rate() { case "$1" in acap) echo 21.5 ;; araw) echo 11 ;; araw-raw) echo 27 ;; *) echo 21.5 ;; esac; }

r13_check_buses() {
    local mode="${1:-acap}" rate i j bad=0 bus sum n
    rate="$(r13_rate "$mode")"
    for ((i = 0; i < NCAP; i++)); do
        bus="$(r13_bus_of "${CAP_ID[$i]}")"; n=0
        for ((j = 0; j < NCAP; j++)); do [ "$(r13_bus_of "${CAP_ID[$j]}")" = "$bus" ] && n=$((n + 1)); done
        sum="$(echo "$rate * $n" | bc)"
        if [ "$(echo "$sum > $BUS_MAX_MBS" | bc)" = 1 ]; then
            r13_log "BUS: ${CAP_KEY[$i]} shares USB bus $bus with $((n - 1)) other capture(s): $sum MB/s of $mode > $BUS_MAX_MBS"
            bad=1
        fi
        [ "$(r13_hubs_of "${CAP_ID[$i]}")" -gt 0 ] && r13_log "note: ${CAP_KEY[$i]} is behind a hub (${CAP_ID[$i]}): nothing else busy on it, please"
    done
    if [ "$bad" = 1 ]; then
        if [ "${R13_FORCE_BUS:-0}" = 1 ]; then r13_log "R13_FORCE_BUS=1: going on (expect packet loss)"
        else r13_die "two captures on one USB bus: plug them into different controllers (R13_FORCE_BUS=1 to try anyway)"; fi
    fi
    return 0
}

# MB/s a capture's outputs take (--out): acap BASE.avi (720 x 576 x 2 x 25 or 720 x 480 x 2 x 29.97
# YUY2 = 20.7 MB/s) + BASE.wav (48 kHz stereo 16-bit, 0.19 MB/s); araw BASE.u8 (the raw samples as the
# uncoded stream, ~27 MB/s) + .wav + .txt
r13_out_rate() { case "$1" in araw|araw-raw) echo 27.2 ;; *) echo 21 ;; esac; }

r13_check_disk() {
    local mode="$1" secs="$2" need avail rate=0 what=""
    if [ "${R13_DUMP:-1}" != 0 ]; then rate="$(r13_rate "$mode")"; what="dumps"; fi
    if [ "${R13_AVI:-1}" != 0 ]; then
        rate="$(awk -v a="$rate" -v b="$(r13_out_rate "$mode")" 'BEGIN { print a + b }')"; what="${what:+$what + }outputs (AVI / WAV)"
    fi
    [ -n "$what" ] || return 0
    need="$(awk -v r="$rate" -v s="$secs" -v n="$NCAP" 'BEGIN { printf "%d", r * s * n * 1.1 }')"   # MB
    avail="$(df -m "$OUT" | awk 'NR==2 {print $4}')"
    r13_log "disk: ~$need MB of $what for $NCAP box(es), $avail MB free"
    [ "$DRY_RUN" = 1 ] && return 0
    [ "$avail" -gt "$need" ] || r13_die "not enough disk for the $what ($need MB needed): shorter runs, R13_AVI=0 / R13_DUMP=0, or another OUT"
}

r13_tool() {
    local id="$1"; shift
    if [ "$DRY_RUN" = 1 ]; then printf 'DRY-RUN: %q -d %q' "$TOOL" "$id"; printf ' %q' "$@"; echo; return 0; fi
    "$TOOL" -d "$id" "$@"
}

# r13_tool with the output in LOG (a dry run prints the command instead)
r13_tool_log() {
    local log="$1"; shift
    if [ "$DRY_RUN" = 1 ]; then r13_tool "$@"; else r13_tool "$@" > "$log" 2>&1; fi
}

# the I2C speed a box runs at between steps: 400 kHz on every box (firmware 0.7); the Deluxe's
# fallback DELUXE_I2C_KHZ=100 (its ID EEPROM is guarded either way: r13_deluxe_ee)
r13_i2c_default() { if [ "$1" = deluxe ] && [ "${DELUXE_I2C_KHZ:-400}" = 100 ]; then echo 100; else echo 400; fi; }

# r13_deluxe_ee ID MODEL WHEN: the Deluxe's 128 ID-EEPROM bytes dumped and compared with the baseline
# (deluxe-ee-guard.sh: exit 5 on a difference); nothing for other models
r13_deluxe_ee() {
    [ "$2" = deluxe ] || return 0
    DEE_TOOL="$TOOL" DEE_DIR="$OUT/deluxe-ee" dee_guard "$3" -d "$1" || true
}
r13_i2c_restore() { r13_tool "$1" fw-i2c-speed "$(r13_i2c_default "$2")" || r13_log "WARN: I2C speed not restored on $2 $1"; }

# our full firmware (skipped when it runs already), the box's default I2C speed (400 kHz; also undoes
# a speed an interrupted step left), the Deluxe's ID EEPROM checked against its baseline (before the
# step), then FPGA / analog power (not on the Deluxe)
r13_firmware() {
    local id="$1" model="$2" khz
    if [ "$DRY_RUN" = 1 ] || ! "$TOOL" -d "$id" fw-probe 2>/dev/null | grep -q "Firmware: ours"; then
        r13_tool "$id" fw-load --full --yes || { r13_log "FAIL: firmware load on $model $id"; return 1; }
    fi
    khz="$(r13_i2c_default "$model")"
    r13_tool "$id" fw-i2c-speed "$khz" || { r13_log "FAIL: I2C $khz kHz on $model $id"; return 1; }
    r13_deluxe_ee "$id" "$model" "before-${R13_STEP:-step}"
    [ "$model" = deluxe ] || r13_tool "$id" fw-power up
}

# r13_dev_flag IMAGE: "--dev-image" unless the image is listed by name in the core's hash manifest
# (scripts/images-manifest.py writes it); experiments load with it and need their passing .lint
r13_dev_flag() {
    grep -q "{ \"$(basename "$1" .rbf)\", PIN_IMAGE_FPGA" "$R13_HERE/src/core/pin_images_manifest.c" || echo "--dev-image"
}

# r13_gate_510 MODEL DIR: a 510 gets firmware / images only after first510 passed (DIR/first510.ok)
r13_gate_510() {
    [ "$1" = 510 ] || return 0
    [ "${R13_IN_FIRST510:-0}" = 1 ] && return 0
    [ -f "$2/first510.ok" ] && return 0
    if [ "${R13_510_OK:-0}" = 1 ]; then r13_log "R13_510_OK=1: loading onto the 510 without first510.ok"; return 0; fi
    r13_die "510 ($2): no first510.ok: run 'round13-analog.sh first510' first (R13_510_OK=1 to override)"
}

# r13_video_lines LOG: "lines with video" of a fw-acap-capture summary (araw: the raw records); empty
# when the log has no summary
r13_video_lines() {
    local n
    n="$(sed -n 's/^  lines with video \([0-9]*\) (flagged.*/\1/p' "$1" 2>/dev/null | tail -1)"
    [ -n "$n" ] || n="$(sed -n 's/^Raw: \([0-9]*\) records.*/\1/p' "$1" 2>/dev/null | tail -1)"
    echo "$n"
}

# r13_run_valid LOG [novideo]: RESULT OK and video lines > 0 (novideo: a summary is enough, for
# --video-off); prints the reason when not
r13_run_valid() {
    local v; v="$(r13_video_lines "$1")"
    [ -n "$v" ] || { echo "no capture summary"; return 1; }
    grep -q '^RESULT: OK' "$1" 2>/dev/null || { echo "RESULT not OK"; return 1; }
    [ "${2:-}" = novideo ] || [ "$v" -gt 0 ] || { echo "no lines with video"; return 1; }
    return 0
}

# r13_capture_all TAG SECS IMAGE [options]: load per box, then a common start
r13_capture_all() {
    local tag="$1" secs="$2" img="$3"; shift 3
    local i a pids=() dev i2c=""
    R13_SKIPPED=0
    dev="$(r13_dev_flag "$img")"
    for a in "$@"; do [ "$i2c" = next ] && i2c="$a"; [ "$a" = --i2c-speed ] && i2c=next; done
    if [ "$DRY_RUN" != 1 ] && [ ! -f "$img" ]; then r13_summary "$tag: SKIP (no $img)"; R13_SKIPPED=1; return 0; fi
    for ((i = 0; i < NCAP; i++)); do
        r13_gate_510 "${CAP_MODEL[$i]}" "${CAP_DIR[$i]}"
        r13_firmware "${CAP_ID[$i]}" "${CAP_MODEL[$i]}" || return 1
        r13_tool_log "${CAP_DIR[$i]}/$tag.load.log" "${CAP_ID[$i]}" fw-fpga-load "$img" $dev || {
            r13_log "FAIL: image load on ${CAP_KEY[$i]} (${CAP_DIR[$i]}/$tag.load.log)"; return 1; }
    done
    r13_log "== $tag: $(basename "$img"), $secs s, $NCAP box(es) start together $(date +%T)"
    for ((i = 0; i < NCAP; i++)); do
        local base="${CAP_DIR[$i]}/$tag" args=() dump=()
        [ "${R13_DUMP:-1}" != 0 ] && dump=(--raw "$base.raw")
        [ "${R13_AVI:-1}" != 0 ] && dump+=(--out "$base")
        for a in "$@"; do args+=("${a//\{BASE\}/$base}"); done   # {BASE} = this box's DIR/TAG
        if [ "$DRY_RUN" = 1 ]; then
            r13_tool "${CAP_ID[$i]}" fw-acap-capture --input "${CAP_INPUT[$i]}" --std "$STD" --secs "$secs" \
                ${dump[@]+"${dump[@]}"} ${args[@]+"${args[@]}"}
        else
            r13_tool "${CAP_ID[$i]}" fw-acap-capture --input "${CAP_INPUT[$i]}" --std "$STD" --secs "$secs" \
                ${dump[@]+"${dump[@]}"} ${args[@]+"${args[@]}"} > "$base.log" 2>&1 &
            pids[$i]=$!
        fi
    done
    if [ "$DRY_RUN" != 1 ]; then
        for ((i = 0; i < NCAP; i++)); do
            local rc=0
            wait "${pids[$i]}" || rc=$?
            r13_summary "$(printf '%-24s %-10s %-9s video lines %s, tool %s (exit %d)' "${CAP_KEY[$i]}" "$tag" \
                "${CAP_INPUT[$i]}" "$(r13_video_lines "${CAP_DIR[$i]}/$tag.log")" \
                "$(sed -n 's/^RESULT: //p' "${CAP_DIR[$i]}/$tag.log" | tail -1)" "$rc")"
        done
    fi
    # --i2c-speed stays set after the session: back to each box's default
    if [ -n "$i2c" ]; then
        for ((i = 0; i < NCAP; i++)); do r13_i2c_restore "${CAP_ID[$i]}" "${CAP_MODEL[$i]}"; done
    fi
    # a Deluxe among the capture boxes: its ID EEPROM right after the run
    for ((i = 0; i < NCAP; i++)); do r13_deluxe_ee "${CAP_ID[$i]}" "${CAP_MODEL[$i]}" "after-$tag"; done
    return 0
}

# r13_check_all TAG [anacheck options]: per box; returns 1 if any box fails its criteria
r13_check_all() {
    local tag="$1"; shift
    local i rc=0
    for ((i = 0; i < NCAP; i++)); do
        local base="${CAP_DIR[$i]}/$tag"
        if [ "$DRY_RUN" = 1 ]; then printf 'DRY-RUN: %q --std %q --kv' "$ANACHECK" "$STD"; printf ' %q' "$@" "$base.raw"; echo; continue; fi
        "$ANACHECK" --std "$STD" --kv "$@" "$base.raw" > "$base.check" 2>&1
        local r=$? key=lines n video
        [ "$r" -ne 0 ] && rc=1
        # video at all: acap lines with video, araw raw records (anacheck counts lines for acap only)
        grep -q '^Raw: ' "$base.log" 2>/dev/null && key=records
        n="$(sed -n "s/^0\.$key=//p" "$base.check" | tail -1)"   # %g: may read 1.2e+06
        video="$key ${n:-?}"
        if [ -z "$n" ] || ! awk -v x="$n" 'BEGIN { exit !(x + 0 > 0) }'; then rc=1; video="NO VIDEO ($key ${n:-?})"; fi
        r13_summary "$(printf '%-24s %-10s anacheck %s %s' "${CAP_KEY[$i]}" "$tag" "$video" \
            "$( { sed -n 's/^RESULT: //p' "$base.check"; sed -n 's/^0\.audio_spikes=\(.*\)/clicks \1/p; s/^0\.aclink_errors=\(.*\)/aclink \1/p' "$base.check"; grep 'A/V sync' "$base.check" | sed 's/.*A\/V sync: //'; } | tr '\n' ' ')")"
    done
    return $rc
}

# aplay on the playout box (docs/reference/fpga-aplay.md#registers, #device-set-up-sequence): SAA7113 VPO off (checked), ADV7179 reset
# and set up for S-Video AND composite at once (MR1 = 0x10 all DACs on, MR3 = 0x08: DAC A = Y,
# B = CVBS, C = C; on the 700 they go to ST18 S-Video and ST4 composite, docs/board-schematic.md 3.10; the
# Deluxe's jack wiring is not confirmed: check both outputs), the codec (AC-link) for the tone /
# beep, the source, PIXOE (the tool's interlock reads SAA 0x11 first), TR0 toggle.
r13_playout_setup() {
    r13_playout_load || return 1
    r13_playout_config "$1"
}

# the shipped aplay image (APLAY_IMG) on the playout box
r13_playout_load() {
    [ -n "$P_ID" ] || r13_die "no playout box (PLAYOUT=deluxe|700)"
    r13_firmware "$P_ID" "$P_MODEL" || return 1
    r13_tool_log "$P_DIR/aplay.load.log" "$P_ID" fw-fpga-load "$APLAY_IMG" $(r13_dev_flag "$APLAY_IMG") || {
        r13_log "FAIL: aplay load ($P_DIR/aplay.load.log)"; return 1; }
}

# r13_playout_config SOURCE: the device set-up after an aplay image (any variant) is loaded.
# ONE fw-script run (one process): every tool open raises FX2 PA3, and PA3 high clears aplay's register 20
# b0 RUN, b1 PIXOE and b4 AC-link (docs/reference/fpga-aplay.md, register 20). Round 13 (2026-12-19): the set-up was
# spread over ~30 tool runs and never took PA3 low, so the player sent black and silence while every write
# was acknowledged. The script takes PA3 low first and leaves it low at its end; the next open of the
# playout box (another tool run, the EEPROM guard) stops the player again, so nothing may open it while
# a capture runs.
r13_playout_config() {
    local src="$1" id="$P_ID" s21 mr0 mr4 fsc sc reg r20
    [ -n "$id" ] || r13_die "no playout box (PLAYOUT=deluxe|700)"
    # register 21 (docs/reference/fpga-aplay.md): b2:0 video (1 bars, 2 ramp, 3 counter + flash on mid-grey), b5:4 audio
    # (1 tone, 2 beep in flash frames, 3 silence); the silent ones for the audio-spike checks (docs/reference/fpga-acap.md#the-slip)
    case "$src" in bars) s21=11 ;; flash) s21=23 ;; ramp) s21=12 ;; host) s21=00 ;;
        grey) s21=33 ;; grey-tone) s21=13 ;; bars-silent) s21=31 ;; ramp-silent) s21=32 ;;
        *) r13_die "playout source bars | flash | ramp | host | grey | grey-tone | bars-silent | ramp-silent" ;; esac
    # register 20 b2: aplay's raster NTSC (525 lines; before 2026-12-20 the script left it PAL with the
    # encoder in NTSC: a 625-line raster at NTSC colour, which no decoder locks to)
    if [ "$STD" = ntsc ]; then mr0=00; mr4=10; fsc="1e 7c f0 21"; r20=16; else mr0=05; mr4=00; fsc="cb 8a 09 2a"; r20=12; fi
    r13_log "== playout: $P_MODEL $id, aplay, source $src (21 = $s21), S-Video + composite, $STD"
    sc="$P_DIR/playout-$src.fwscript"
    {
        echo "# r13_playout_config $src ($STD): one process, PA3 low"
        echo "expect-design aplay"       # refused unless aplay runs (2026-12-19: a dvout left loaded read as aplay)
        echo "line fpga-blk low"         # PA3 low: register 20 b0/b1/b4 may be set (the common interlock)
        echo "i2c-wr f0 04 00"           # streams off
        echo "i2c-wr f0 20 00"           # RUN / PIXOE / AC-link off
        echo "line saa-ce high"          # SAA7113 on (LLC runs: the raster clock)
        echo "i2c-wr 4a 11 04"           # SAA7113 VPO off (the PIXOE write below checks it)
        echo "i2c-rd 4a 1 11"
        echo "line enc-rst low"; echo "sleep 10"
        echo "line enc-rst high"; echo "sleep 50"
        # MR0 standard + luma filter, MR1 0x10 (all three DACs on), MR2 0, MR3 0x08 (Y / CVBS / C), MR4
        echo "i2c-wr 54 00 $mr0 10 00 08 $mr4"
        echo "i2c-wr 54 07 08"           # TR0: subordinate mode 0 (EAV / SAV), BLANK input off
        echo "i2c-wr 54 08 00"
        echo "i2c-wr 54 09 $fsc"         # subcarrier
        echo "i2c-rd 54 5 00"
        # codec: out of reset while the AC-link is off, then the AC-link on, VRA off (2a = 0), PCM out
        # unmuted (18 = 0808), master 0 dB (02 = 0000)
        echo "line codec-rst high"; echo "sleep 50"
        echo "i2c-wr f0 21 $s21"
        echo "i2c-wr f0 20 $r20"         # PIXOE + AC-link (+ NTSC)
        for reg in "2a 00 00" "18 08 08" "02 00 00"; do
            echo "i2c-wr f0 26 $reg"; echo "i2c-wr f0 25 04"; echo "sleep 10"
        done
        echo "i2c-wr 54 07 88"; echo "i2c-wr 54 07 08"   # TR07 toggle: the encoder takes the timing
        echo "i2c-rd f0 2 20"            # read back: 20 = 12 (NTSC 16), 21 = source
    } > "$sc"
    if [ "$DRY_RUN" = 1 ]; then r13_tool "$id" fw-script "$sc"; cat "$sc"; return 0; fi
    r13_tool "$id" fw-script "$sc" > "$P_DIR/playout-$src.txt" 2>&1 || {
        r13_log "FAIL: playout set-up script ($P_DIR/playout-$src.txt)"; return 1; }
    r13_log "playout registers 20-21 read back: $(grep 'I2C f0:' "$P_DIR/playout-$src.txt" | tail -1)"
    if [ "$src" = host ]; then r13_log "player set up: fw-aplay-out sends the picture (RUN)"
    else r13_log "playout running: check both outputs (S-Video and composite) on a monitor if possible"; fi
}

# MarvinFpgaTool -d ID ARGS with the output on stdout (r13_tool in a dry run prints the command only)
r13_tool_out() {
    local id="$1"; shift
    if [ "$DRY_RUN" = 1 ]; then printf 'DRY-RUN: %q -d %q' "$TOOL" "$id" >&2; printf ' %q' "$@" >&2; echo >&2; return 0; fi
    "$TOOL" -d "$id" "$@" 2>&1
}

# r13_load ID MODEL IMAGE LOG: the box's firmware, a power cycle (a clean FPGA, the IFCLK of the image;
# not the Deluxe, it has no POWER op), then fw-fpga-load. Images outside the manifest (A/B variants,
# diag) load with --dev-image: their .lint must pass.
r13_load() {
    local id="$1" model="$2" img="$3" log="$4" dev
    dev="$(r13_dev_flag "$img")"
    # the gate looks in the BOX's directory (OUT/510-SERIAL), not the step's (round 13: dvout step 1 was
    # refused although first510 had passed, because its log lives in OUT/dvout)
    r13_gate_510 "$model" "$(r13_box_dir "$id" "$model")"
    if [ "$DRY_RUN" != 1 ] && [ ! -f "$img" ]; then r13_log "SKIP: no $img"; return 1; fi
    r13_firmware "$id" "$model" || return 1
    [ "$model" = deluxe ] || r13_tool "$id" fw-power cycle >/dev/null || { r13_log "FAIL: fw-power cycle on $model $id"; return 1; }
    r13_tool_log "$log" "$id" fw-fpga-load "$img" $dev || { r13_log "FAIL: load $img on $model $id (see $log)"; return 1; }
}

# DV roles: DV_RX (the box running dv) and DV_TX (the sender), model[@selector] each
r13_dv_roles() {
    r13_devices
    DV_RX="${DV_RX:-500}"; DV_TX="${DV_TX:-deluxe}"
    r13_pick "$DV_RX"; DVR_ID="$R_ID"; DVR_MODEL="$R_MODEL"; DVR_SERIAL="$R_SERIAL"
    case "$DVR_MODEL" in 500|510|700|710|deluxe) ;; *) r13_die "DV_RX on a $DVR_MODEL" ;; esac
    DVR_KEY="$(r13_key "$DVR_MODEL" "$DVR_SERIAL" "$DVR_ID")"; DVR_DIR="$OUT/$DVR_KEY"; mkdir -p "$DVR_DIR"
    DVT_ID=""; DVT_MODEL="none"
    if [ "$DV_TX" != none ]; then
        r13_pick "$DV_TX"; DVT_ID="$R_ID"; DVT_MODEL="$R_MODEL"
        [ "$DVT_ID" = "$DVR_ID" ] && r13_die "DV_TX and DV_RX are the same unit $DVR_ID"
    fi
    r13_log "dv: receive $DVR_MODEL $DVR_ID -> $DVR_DIR; sender $DVT_MODEL ${DVT_ID:-(your own source)}"
    trap r13_deluxe_ee_end EXIT
}
