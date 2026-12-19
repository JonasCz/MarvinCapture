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
#   DV_RX="500"                         DV tests only: the box running the dv image (model[@SELECTOR])
#   DV_TX="deluxe"                      DV tests only: the box sending DV over the FireWire cable (model[@SELECTOR]
#                                       or none = a camera / deck / other source of yours). The tool does not
#                                       drive it (the Deluxe plays through the vendor MarvinPlayoutDV); DV_TX_CMD
#                                       (a shell command) is started in the background for each run if set.
#   R13_FORCE_BUS=1                     go on although two captures share a USB bus (they will lose data)
#   BUS_MAX_MBS=30                      what one USB 2.0 bus is allowed to carry (MB/s, with margin)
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
#   r13_check_disk MODE SECS  refuses when the dumps will not fit
#   r13_tool ID ARGS...     MarvinFpgaTool -d ID ARGS (dry run: printed)
#   r13_firmware ID MODEL   our full firmware on the unit (skipped when it already runs) + power up
#   r13_capture_all TAG SECS IMAGE [fw-acap-capture options; {BASE} = the box's DIR/TAG]
#                           every capture box: image loaded first (one by one), then the captures start
#                           together (background, common start) and are waited for; per box
#                           DIR/TAG.raw (the transfer dump), DIR/TAG.log, DIR/TAG.* outputs
#   r13_check_all TAG [anacheck options]   anacheck per box -> DIR/TAG.check, a summary line per box
#   r13_playout_setup SOURCE  aplay on the playout box: bars | flash (counter + flash every 50 frames +
#                           beep) | ramp; S-Video and composite at once (ADV7179 MR3 = 0x08)
#   r13_load ID MODEL IMAGE LOG   power cycle (not the Deluxe), fw-fpga-load IMAGE (--dev-image when not a
#                           shipped one: its .lint must pass); output to LOG; returns 1 on failure
#   r13_tool_out ID ARGS... MarvinFpgaTool -d ID ARGS, output to stdout (dry run: the command, to stderr)
#   r13_dv_roles            DV_RX / DV_TX to units: DVR_ID, DVR_MODEL, DVR_KEY, DVR_DIR, DVT_ID, DVT_MODEL
#   r13_summary LINE        appends to OUT/summary.txt and prints

R13_HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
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
        case "$R_MODEL" in 500|510|700|710) ;; deluxe) echo "note: analog capture on the Deluxe is untested (same FPGA wiring as the 500, board-unknowns.md; no POWER op)" ;; *) r13_die "unknown capture model $R_MODEL" ;; esac
        [ "$R_ID" = "$P_ID" ] && r13_die "$R_ID is the playout box: one image at a time, it cannot capture too"
        for ((j = 0; j < NCAP; j++)); do [ "${CAP_ID[$j]}" = "$R_ID" ] && r13_die "$R_ID given twice"; done
        CAP_ID[$NCAP]="$R_ID"; CAP_MODEL[$NCAP]="$R_MODEL"; CAP_SERIAL[$NCAP]="$R_SERIAL"; CAP_INPUT[$NCAP]="$input"
        CAP_KEY[$NCAP]="$(r13_key "$R_MODEL" "$R_SERIAL" "$R_ID")"; CAP_DIR[$NCAP]="$OUT/${CAP_KEY[$NCAP]}"
        mkdir -p "${CAP_DIR[$NCAP]}"
        NCAP=$((NCAP + 1))
    done
    [ "$NCAP" -gt 0 ] || r13_die "no capture box (CAPTURE=\"500:composite ...\")"
}

r13_show() {
    [ -n "$P_ID" ] && r13_log "playout: $P_MODEL ${P_SERIAL:+...$P_SERIAL }$P_ID (bus $(r13_bus_of "$P_ID"), hubs $(r13_hubs_of "$P_ID"))"
    local i
    for ((i = 0; i < NCAP; i++)); do
        r13_log "capture $i: ${CAP_MODEL[$i]} ${CAP_SERIAL[$i]:+...${CAP_SERIAL[$i]} }${CAP_ID[$i]} on ${CAP_INPUT[$i]} (bus $(r13_bus_of "${CAP_ID[$i]}"), hubs $(r13_hubs_of "${CAP_ID[$i]}")) -> ${CAP_DIR[$i]}"
        [ "${CAP_MODEL[$i]}" = 510 ] && r13_log "  510: untested with our firmware and images (run the first510 step of round13-analog.sh first)"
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

r13_check_disk() {
    local mode="$1" secs="$2" need avail
    [ "${R13_DUMP:-1}" = 0 ] && return 0
    need="$(echo "$(r13_rate "$mode") * $secs * $NCAP * 1.1 / 1" | bc)"   # MB
    avail="$(df -m "$OUT" | awk 'NR==2 {print $4}')"
    r13_log "disk: ~$need MB of dumps for $NCAP box(es), $avail MB free"
    [ "$DRY_RUN" = 1 ] && return 0
    [ "$avail" -gt "$need" ] || r13_die "not enough disk for the dumps ($need MB needed): shorter runs or another OUT"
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

# our full firmware (skipped when it runs already), then FPGA / analog power (not on the Deluxe)
r13_firmware() {
    local id="$1" model="$2"
    if [ "$DRY_RUN" = 1 ] || ! "$TOOL" -d "$id" fw-probe 2>/dev/null | grep -q "Firmware: ours"; then
        r13_tool "$id" fw-load --full --yes || { r13_log "FAIL: firmware load on $model $id"; return 1; }
    fi
    [ "$model" = deluxe ] || r13_tool "$id" fw-power up
}

# r13_capture_all TAG SECS IMAGE [options]: load per box, then a common start
r13_capture_all() {
    local tag="$1" secs="$2" img="$3"; shift 3
    local i a pids=() dev=""
    # images outside the manifest (drive / diag variants) load with --dev-image: their .lint must pass
    case "$(basename "$img")" in acap.rbf|acap30.rbf|acap_pll.rbf|araw.rbf|araw_pll.rbf) ;; *) dev="--dev-image" ;; esac
    if [ "$DRY_RUN" != 1 ] && [ ! -f "$img" ]; then r13_summary "$tag: SKIP (no $img)"; return 0; fi
    for ((i = 0; i < NCAP; i++)); do
        r13_firmware "${CAP_ID[$i]}" "${CAP_MODEL[$i]}" || return 1
        r13_tool_log "${CAP_DIR[$i]}/$tag.load.log" "${CAP_ID[$i]}" fw-fpga-load "$img" $dev || {
            r13_log "FAIL: image load on ${CAP_KEY[$i]} (${CAP_DIR[$i]}/$tag.load.log)"; return 1; }
    done
    r13_log "== $tag: $(basename "$img"), $secs s, $NCAP box(es) start together $(date +%T)"
    for ((i = 0; i < NCAP; i++)); do
        local base="${CAP_DIR[$i]}/$tag" args=() dump=()
        [ "${R13_DUMP:-1}" != 0 ] && dump=(--raw "$base.raw")
        for a in "$@"; do args+=("${a//\{BASE\}/$base}"); done   # {BASE} = this box's DIR/TAG
        if [ "$DRY_RUN" = 1 ]; then
            r13_tool "${CAP_ID[$i]}" fw-acap-capture --input "${CAP_INPUT[$i]}" --std "$STD" --secs "$secs" \
                --out "$base" ${dump[@]+"${dump[@]}"} ${args[@]+"${args[@]}"}
        else
            r13_tool "${CAP_ID[$i]}" fw-acap-capture --input "${CAP_INPUT[$i]}" --std "$STD" --secs "$secs" \
                --out "$base" ${dump[@]+"${dump[@]}"} ${args[@]+"${args[@]}"} > "$base.log" 2>&1 &
            pids[$i]=$!
        fi
    done
    [ "$DRY_RUN" = 1 ] && return 0
    for ((i = 0; i < NCAP; i++)); do
        local rc=0
        wait "${pids[$i]}" || rc=$?
        r13_summary "$(printf '%-24s %-10s %-9s tool %s (exit %d)' "${CAP_KEY[$i]}" "$tag" "${CAP_INPUT[$i]}" \
            "$(sed -n 's/^RESULT: //p' "${CAP_DIR[$i]}/$tag.log" | tail -1)" "$rc")"
    done
}

# r13_check_all TAG [anacheck options]: per box; returns 1 if any box fails its criteria
r13_check_all() {
    local tag="$1"; shift
    local i rc=0
    for ((i = 0; i < NCAP; i++)); do
        local base="${CAP_DIR[$i]}/$tag"
        if [ "$DRY_RUN" = 1 ]; then printf 'DRY-RUN: %q --std %q' "$ANACHECK" "$STD"; printf ' %q' "$@" "$base.raw"; echo; continue; fi
        "$ANACHECK" --std "$STD" "$@" "$base.raw" > "$base.check" 2>&1
        local r=$?
        [ "$r" -ne 0 ] && rc=1
        r13_summary "$(printf '%-24s %-10s anacheck %s' "${CAP_KEY[$i]}" "$tag" \
            "$( { sed -n 's/^RESULT: //p' "$base.check"; grep 'A/V sync' "$base.check" | sed 's/.*A\/V sync: //'; } | tr '\n' ' ')")"
    done
    return $rc
}

# aplay on the playout box (aplay-image.md sections 4-6): SAA7113 VPO off (checked), ADV7179 reset
# and set up for S-Video AND composite at once (MR1 = 0x10 all DACs on, MR3 = 0x08: DAC A = Y,
# B = CVBS, C = C; on the 700 they go to ST18 S-Video and ST4 composite, board-unknowns.md; the
# Deluxe's jack wiring is not confirmed: check both outputs), the codec (AC-link) for the tone /
# beep, the source, PIXOE (the tool's interlock reads SAA 0x11 first), TR0 toggle.
r13_playout_setup() {
    local src="$1" id="$P_ID" s21 mr0 mr4 fsc
    [ -n "$id" ] || r13_die "no playout box (PLAYOUT=deluxe|700)"
    case "$src" in bars) s21=11 ;; flash) s21=23 ;; ramp) s21=12 ;; *) r13_die "playout source bars | flash | ramp" ;; esac
    if [ "$STD" = ntsc ]; then mr0=00; mr4=10; fsc="1e 7c f0 21"; else mr0=05; mr4=00; fsc="cb 8a 09 2a"; fi
    r13_log "== playout: $P_MODEL $id, aplay, source $src (21 = $s21), S-Video + composite, $STD"
    r13_firmware "$id" "$P_MODEL" || return 1
    r13_tool_log "$P_DIR/aplay.load.log" "$id" fw-fpga-load "$APLAY_IMG" || { r13_log "FAIL: aplay load ($P_DIR/aplay.load.log)"; return 1; }
    r13_tool "$id" fw-i2c-wr f0 04 00          # streams off
    r13_tool "$id" fw-i2c-wr f0 20 00          # RUN / PIXOE / AC-link off
    r13_tool "$id" fw-line saa-ce high         # SAA7113 on (LLC runs: the raster clock)  (guess: CE active high)
    r13_tool "$id" fw-i2c-wr 4a 11 04          # SAA7113 VPO off
    if [ "$DRY_RUN" != 1 ]; then
        r13_log "SAA7113 0x11 read back (bit 3 must be 0; the PIXOE write below is refused otherwise): $("$TOOL" -d "$id" fw-i2c-rd 4a 1 11 2>&1 | tail -1)"
    fi
    r13_tool "$id" fw-line enc-rst low; sleep 0.01
    r13_tool "$id" fw-line enc-rst high; sleep 0.05
    # MR0 standard + luma filter, MR1 0x10 (all three DACs on), MR2 0, MR3 0x08 (Y / CVBS / C), MR4
    r13_tool "$id" fw-i2c-wr 54 00 "$mr0" 10 00 08 "$mr4"
    r13_tool "$id" fw-i2c-wr 54 07 08          # TR0: subordinate mode 0 (EAV / SAV), BLANK input off
    r13_tool "$id" fw-i2c-wr 54 08 00
    r13_tool "$id" fw-i2c-wr 54 09 $fsc        # subcarrier
    r13_tool "$id" fw-i2c-rd 54 5 00 | tee "$P_DIR/adv7179.txt"
    # codec: out of reset while the AC-link is off (20 b4 = 0: the tool's guard), then the AC-link on,
    # VRA off (2a = 0), PCM out unmuted (18 = 0808), master 0 dB (02 = 0000)
    r13_tool "$id" fw-line codec-rst high; sleep 0.05
    r13_tool "$id" fw-i2c-wr f0 21 "$s21"
    r13_tool "$id" fw-i2c-wr f0 20 12          # PIXOE + AC-link (the interlock checks SAA 0x11)
    local reg
    for reg in "2a 00 00" "18 08 08" "02 00 00"; do
        r13_tool "$id" fw-i2c-wr f0 26 $reg; r13_tool "$id" fw-i2c-wr f0 25 04; sleep 0.01
    done
    r13_tool "$id" fw-i2c-wr 54 07 88; r13_tool "$id" fw-i2c-wr 54 07 08   # TR07 toggle: the encoder takes the timing
    r13_log "playout running: check both outputs (S-Video and composite) on a monitor if possible"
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
    local id="$1" model="$2" img="$3" log="$4" dev=""
    # shipped = listed by name in the core's hash manifest (scripts/images-manifest.py writes it);
    # anything else is an experiment and needs --dev-image (and its passing .lint)
    if ! grep -q "{ \"$(basename "$img" .rbf)\", PIN_IMAGE_FPGA" "$R13_HERE/src/core/pin_images_manifest.c"; then
        dev="--dev-image"
    fi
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
}
