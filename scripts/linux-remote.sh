#!/bin/bash
# Drive the Linux host (default jonas@192.168.0.103, tree in ~/marvin-main, the same tree the
# linux-host-device skill uses) from the Mac in one command: sync the working tree, build, run a
# command, fetch results. Never uses sudo. .claude/skills/linux-host-device/SKILL.md.
#
#   scripts/linux-remote.sh sync [--data FILE]...
#       rsync of the working tree: every tracked or untracked-not-ignored file (git ls-files -co
#       --exclude-standard, so no build/, .git/, decode/captures, third_party products), plus the
#       git-ignored files the tools need at run time: fpga/*/out/*.rbf and *.rbf.lint, the EEPROM dumps
#       docs/datasheets/fx2-eeprom/*.bin (only that folder), tests/data/*, and each --data FILE (a path
#       relative to the repo root or absolute inside it; goes to the same relative path). Files
#       deleted locally under src tests scripts fx2fw are removed on the remote; nothing else is. Nothing is ever written into docs/datasheets on the Mac.
#   scripts/linux-remote.sh build
#       On the host: bash scripts/build.sh --skip-gui --skip-tests (core, MarvinCaptureCLI,
#       MarvinFpgaTool; incremental via the build system; ninja). Prints the dist dir and the time.
#   scripts/linux-remote.sh run COMMAND [ARGS...]
#       Runs COMMAND in the repo root on the host, output streamed, exit code returned. If the command
#       fails and the Pinnacle USB node is not accessible, prints a udev/access check.
#       e.g. scripts/linux-remote.sh run build/linux-x86_64/dist/MarvinFpgaTool -d 700 fw-probe
#   scripts/linux-remote.sh fetch REMOTE_PATH [LOCAL_DIR]
#       Copies a remote file or dir (relative to the remote repo root, or absolute) to LOCAL_DIR
#       (default build/linux-remote/).
#   scripts/linux-remote.sh all [--data FILE]... COMMAND [ARGS...]     sync + build + run
#   scripts/linux-remote.sh usb                                         the USB access check alone
#
# Environment: LINUX_HOST (default jonas@192.168.0.103), LINUX_DIR (default marvin-main, relative to
# the remote home), LINUX_DIST (default build/linux-x86_64/dist).
set -euo pipefail
repo="$(cd "$(dirname "$0")/.." && pwd)"
HOST="${LINUX_HOST:-jonas@192.168.0.103}"
RDIR="${LINUX_DIR:-marvin-main}"
DIST="${LINUX_DIST:-build/linux-x86_64/dist}"
case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) ON_WIN=1 ;; *) ON_WIN=0 ;; esac
# Windows (Git Bash): OpenSSH there has no working ControlMaster and there is no rsync: tar over ssh instead
if [ $ON_WIN = 1 ]; then SSHO=(-o BatchMode=yes)
else SSHO=(-o BatchMode=yes -o ControlMaster=auto -o "ControlPath=$HOME/.ssh/cm-linux-%C" -o ControlPersist=300); fi
rs() { rsync -a -e "ssh ${SSHO[*]}" "$@"; }
have_rsync() { command -v rsync >/dev/null 2>&1; }
rsh() { ssh "${SSHO[@]}" "$HOST" "$@"; }
die() { echo "linux-remote: $*" >&2; exit 2; }
quote() { printf '%q ' "$@"; }

do_sync() {
    local data=() f
    while [ $# -gt 0 ]; do
        case "$1" in
            --data) [ $# -ge 2 ] || die "--data needs a file"; data+=("$2"); shift 2 ;;
            *) die "sync: unknown argument $1" ;;
        esac
    done
    cd "$repo"
    local list; list="$(mktemp)"; trap 'rm -f "$list"' RETURN
    { git ls-files -co --exclude-standard -z
      for f in fpga/*/out/*.rbf fpga/*/out/*.rbf.lint docs/datasheets/fx2-eeprom/*.bin tests/data/*; do
          [ -f "$f" ] && printf '%s\0' "$f"
      done
      for f in ${data[@]+"${data[@]}"}; do
          f="${f#"$repo"/}"
          [ -f "$f" ] || die "--data: $f not found (relative to the repo root)"
          case "$f" in docs/datasheets/*) die "--data inside docs/datasheets is not allowed" ;; esac
          printf '%s\0' "$f"
      done
    } | sort -zu > "$list"
    # never ship the rest of docs/datasheets, even if something tracked or listed pointed there
    local clean; clean="$(mktemp)"
    while IFS= read -r -d '' f; do
        case "$f" in docs/datasheets/fx2-eeprom/*.bin) ;; docs/datasheets/*) continue ;; esac
        [ -e "$f" ] && printf '%s\0' "$f"
    done < "$list" > "$clean"
    mv "$clean" "$list"
    rsh "mkdir -p $RDIR"
    echo "linux-remote: sync -> $HOST:~/$RDIR ($(tr -cd '\0' < "$list" | wc -c | tr -d ' ') files)"
    if have_rsync; then
        rs --from0 --files-from="$list" --itemize-changes ./ "$HOST:$RDIR/" | grep -v '^\.' | sed 's/^/  /' | tail -20 || true
    else
        # no rsync (Windows): ship each file whose size or mtime differs from the last successful sync; unpacked
        # with the arrival time (tar -m), so a file with an old mtime is never older than its build output
        # (a state file per host + tree: "path<TAB>mtime<TAB>size"); a missing remote tree ships everything
        local state="$repo/build/.linux-remote-state-$(printf '%s_%s' "$HOST" "$RDIR" | tr -c 'A-Za-z0-9_.-' '_')"
        local sel cur; sel="$(mktemp)"; cur="$(mktemp)"
        tr '\0' '\n' < "$list" | while IFS= read -r f; do printf '%s\t%s\n' "$f" "$(stat -c '%Y\t%s' -- "$f")"; done \
            | LC_ALL=C sort > "$cur"
        if [ -f "$state" ] && rsh "test -d $RDIR/src"; then
            LC_ALL=C comm -23 "$cur" "$state" | cut -f1 | tr '\n' '\0' > "$sel"
        else tr '\n' '\0' < <(cut -f1 "$cur") > "$sel"; fi
        mkdir -p "$repo/build"
        echo "linux-remote: tar upload of $(tr -cd '\0' < "$sel" | wc -c | tr -d ' ') changed files"
        if [ -s "$sel" ]; then tar --null -czf - -T "$sel" | rsh "tar -xzmf - -C $RDIR" && cp "$cur" "$state"
        else cp "$cur" "$state"; fi
        rm -f "$sel" "$cur"
    fi
    # remove files deleted or renamed locally in the source dirs (a stale src/*.c is globbed by CMake)
    local sd=(src tests scripts fx2fw) stale
    stale="$(rsh "cd $RDIR && find ${sd[*]} -type f 2>/dev/null | LC_ALL=C sort" \
        | LC_ALL=C comm -23 - <(tr '\0' '\n' < "$list" | grep -E '^(src|tests|scripts|fx2fw)/' | LC_ALL=C sort) || true)"
    if [ -n "$stale" ]; then
        echo "linux-remote: removing $(echo "$stale" | wc -l | tr -d ' ') stale remote source files"
        echo "$stale" | rsh "cd $RDIR && xargs rm -f --"
    fi
}

do_build() {
    echo "linux-remote: build in ~/$RDIR"
    local t0=$SECONDS
    rsh "cd $RDIR && bash scripts/build.sh --skip-gui --skip-tests" 2>&1 | tail -25
    echo "linux-remote: built in $((SECONDS - t0)) s; dist: $HOST:~/$RDIR/$DIST"
    rsh "ls $RDIR/$DIST"
}

usb_check() {
    echo "linux-remote: USB access check on $HOST"
    rsh 'lsusb | grep -i "2304:" || echo "no Pinnacle (2304:xxxx) device on the USB bus";
         for d in $(lsusb | sed -n "s/^Bus \([0-9]*\) Device \([0-9]*\): ID 2304:.*/\1\/\2/p"); do ls -l /dev/bus/usb/$d; done;
         ls -l /etc/udev/rules.d/99-pinnacle.rules 2>&1; cat /etc/udev/rules.d/99-pinnacle.rules 2>/dev/null;
         echo "(needs SUBSYSTEM==\"usb\", ATTR{idVendor}==\"2304\", MODE=\"0666\"; no sudo is used by this script. Replug the device after changing the rule.)"' || true
}

do_run() {
    [ $# -ge 1 ] || die "run: command missing"
    local rc=0
    rsh "cd $RDIR && $(quote "$@")" || rc=$?
    if [ $rc -ne 0 ]; then
        echo "linux-remote: command exited $rc" >&2
        # USB problem = no Pinnacle node, or one this user cannot read and write
        if rsh 'n=0; for d in $(lsusb | sed -n "s/^Bus \([0-9]*\) Device \([0-9]*\): ID 2304:.*/\1\/\2/p"); do n=1; [ -r /dev/bus/usb/$d ] && [ -w /dev/bus/usb/$d ] || exit 0; done; [ $n = 0 ]'; then usb_check >&2; fi
    fi
    return $rc
}

do_fetch() {
    [ $# -ge 1 ] || die "fetch: REMOTE_PATH missing"
    local dst="${2:-$repo/build/linux-remote}"; mkdir -p "$dst"
    case "$1" in /*) src="$1" ;; *) src="$RDIR/$1" ;; esac
    if have_rsync; then rs "$HOST:$src" "$dst/"
    else rsh "tar -czf - -C \"\$(dirname $src)\" \"\$(basename $src)\"" | tar -xzf - -C "$dst"; fi
    echo "linux-remote: fetched $src -> $dst"
}

cmd="${1:-}"; [ $# -gt 0 ] && shift
case "$cmd" in
    sync)  do_sync "$@" ;;
    build) do_build ;;
    run)   do_run "$@" ;;
    fetch) do_fetch "$@" ;;
    usb)   usb_check ;;
    all)   sync_args=(); while [ "${1:-}" = --data ]; do sync_args+=("$1" "${2:-}"); shift 2; done
           do_sync ${sync_args[@]+"${sync_args[@]}"}; do_build; do_run "$@" ;;
    *)     sed -n '2,32p' "$0"; exit 2 ;;
esac
