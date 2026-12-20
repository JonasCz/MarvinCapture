# shellcheck shell=bash
# Sourced by the round-13 scripts (round13-lib.sh, round13-app.sh, round13-i2c400.sh): the MovieBox
# Deluxe's ID EEPROM guard. Since firmware 0.7 the Deluxe's I2C bus runs at 400 kHz (its EEPROM is an
# ST M24C01-W, a 400 kHz part; the owner measured 3.3 V and 2.7 kOhm pull-ups; docs/reference/fx2-firmware.md#i2c-speed).
# The scripts dump all 128 EEPROM bytes before and after every Deluxe run and compare them
# with a baseline, so a changed byte is seen at once and the script stops (exit 5).
#
# The dump is `MarvinFpgaTool ee-dump FILE` (read-only: our full firmware's one-address-byte read of
# 0xa0, 8 x 16 bytes, read twice and compared, header + GUID checked; never overwrites a file). It needs
# our full firmware running on the Deluxe; without it the dump is skipped with a note (a blank Deluxe
# fresh from a replug: nothing can have changed since the last dump while nothing ran).
#
# Variables: DEE_TOOL (MarvinFpgaTool), DEE_DIR (output directory), DRY_RUN (1: print only),
# DELUXE_EE_REF (optional): a known dump of this unit (docs/datasheets/fx2-eeprom/deluxe-<serial>.bin);
# with it every dump is compared with that file, else with the first dump of this run.
#
#   dee_guard WHEN [-d ID]   dump + compare; returns 0 (same), 2 (skipped: our full firmware does not
#                            run); exits 5 on a difference or a failed / inconsistent dump

dee_n=0

dee_fail() {
    echo "" >&2
    echo "######## FAIL: MovieBox Deluxe ID EEPROM: $* ########" >&2
    echo "######## Stop all tests on this unit and tell the owner (do not replug before that). ########" >&2
    echo "" >&2
    [ -n "${OUT:-}" ] && [ -d "${OUT:-}" ] && echo "FAIL: Deluxe ID EEPROM: $*" >> "$OUT/summary.txt"
    exit 5
}

dee_guard() {
    local when="$1"; shift
    local key base f probe
    key="$(printf '%s' "${*:-default}" | tr -c 'A-Za-z0-9_-' '_')"
    mkdir -p "$DEE_DIR"
    base="$DEE_DIR/deluxe-ee-$key.baseline.bin"
    # the next free number: a second script run with the same OUT starts again at 1, and ee-dump never
    # overwrites (round 13: that was reported as a failed dump)
    while :; do
        dee_n=$((dee_n + 1))
        f="$DEE_DIR/deluxe-ee-$key-$(printf %03d "$dee_n")-$(printf '%s' "$when" | tr -c 'A-Za-z0-9_-' '_').bin"
        [ -e "$f" ] || break
    done
    if [ "${DRY_RUN:-0}" = 1 ]; then
        printf 'DRY-RUN: %q' "$DEE_TOOL"; printf ' %q' "$@" ee-dump "$f"; echo "   (+ compare with the baseline)"
        return 0
    fi
    probe="$("$DEE_TOOL" "$@" fw-probe 2>&1)"
    if ! printf '%s\n' "$probe" | grep -q "Firmware: ours.*, full, board Deluxe"; then
        echo "   note: Deluxe ID EEPROM dump ($when) skipped: our full firmware does not run on it"
        return 2
    fi
    if ! "$DEE_TOOL" "$@" ee-dump "$f" > "$f.log" 2>&1; then
        cat "$f.log" >&2
        dee_fail "the dump ($when) failed or was inconsistent (two reads differ / header / GUID): $f.log"
    fi
    if [ -n "${DELUXE_EE_REF:-}" ]; then
        [ -f "$DELUXE_EE_REF" ] || dee_fail "DELUXE_EE_REF=$DELUXE_EE_REF does not exist"
        base="$DELUXE_EE_REF"
    elif [ ! -f "$base" ]; then
        cp "$f" "$base"
        echo "   Deluxe ID EEPROM baseline ($when): $base ($(printf '%s\n' "$probe" | grep -o 'I2CTL [0-9a-f]* ([0-9]* kHz)'))"
        return 0
    fi
    if cmp -s "$base" "$f"; then
        echo "   ok: Deluxe ID EEPROM ($when) = baseline, all 128 bytes ($(printf '%s\n' "$probe" | grep -o '([0-9]* kHz)' | head -1))"
        return 0
    fi
    cmp -l "$base" "$f" >&2
    dee_fail "THE ID EEPROM CHANGED ($when): $f differs from $base (byte list above)"
}
