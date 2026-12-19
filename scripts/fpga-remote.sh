#!/bin/bash
# The one entry point for FPGA (Quartus II 11.0) builds: runs a Quartus job on the Linux build host
# (native x86, default jonas@192.168.0.103, Quartus in ~/altera/11.0/quartus there) and brings the
# outputs back into fpga/<design>/out/. The fpga/*/build.sh and seed_search.sh scripts call it; it is
# not normally called by hand except for list / log / clean / check. docs/building.md "FPGA images".
#
#   scripts/fpga-remote.sh run IMAGE DESIGN_DIR SCRIPT
#       Ships fpga/ (without out/ and sim/, but with out/*.drive.qsf), the classifier
#       (scripts/re/solve_coded.py, rbf_parse.py) and its database (docs/handoff/fpga-re-data/dbx.json)
#       to a fresh job directory ~/fpga-jobs/<IMAGE>-<time>-<random> on the host, runs SCRIPT there with
#       bash -e and these variables set:
#         Q    the Quartus bin dir (quartus_map, _fit, _asm, _sta, _sh, _cdb, _cpf); every call takes one
#              of the host's slots (one per core, flock), so any number of jobs can be started: the rest queue
#         H    the copy of DESIGN_DIR (its out/ holds only the *.drive.qsf files)
#         R    the copy of the repo root (fpga/, scripts/re/, docs/handoff/fpga-re-data/)
#         DBX  the classifier database ($R/docs/handoff/fpga-re-data/dbx.json)
#         W    an empty work dir (the job's own: no shared /tmp names)
#         OUT  where SCRIPT puts its outputs
#       then copies OUT back into ${FPGA_OUT:-DESIGN_DIR/out}: first to .incoming-<job>/, then one rename
#       per file (the .rbf last). Blocks until done; exits 0, or 1 on any failure. On success the remote job
#       dir is removed, on failure it is kept (see "log" / "clean"). A per-image lock on the Mac
#       (OUTDIR/.lock-IMAGE, held from "run" until "finish") makes a second build of the same image name
#       wait (FPGA_LOCK_WAIT=0: refuse instead). A job that returns no .rbf (seed search) releases it itself.
#   scripts/fpga-remote.sh finish IMAGE OUTDIR [LINT COMMAND...]
#       Runs the lint command (if any), releases the lock and prints the final line:
#         fpga-build: PASS acap crc=1a2b3c4d setup_slack=5.795 hold_slack=0.822 les=2345/2910 lint=PASS
#       Exits with the lint's status.
#   scripts/fpga-remote.sh list                jobs on the host (kept failures, running ones)
#   scripts/fpga-remote.sh log JOB             the kept job's log
#   scripts/fpga-remote.sh clean JOB|--all     removes kept job dirs (not running ones)
#   scripts/fpga-remote.sh check               Quartus version on the host, slots, numpy
#
# Environment:
#   FPGA_HOST          ssh target (default jonas@192.168.0.103)
#   FPGA_QUARTUS       Quartus root on the host (default ~/altera/11.0/quartus; must have no spaces)
#   FPGA_SLOTS         parallel Quartus processes on the host (default: its core count)
#   FPGA_OUT           output dir for "run" (default DESIGN_DIR/out)
#   FPGA_LOCK_WAIT     1 (default): wait for another build of the same image; 0: refuse
# There is no VM fallback: the OrbStack VM "re" (fpga/tools/quartus, FEX-Emu) is retired for builds
# (owner, 2026-12-19: Quartus runs on the Linux box only, OrbStack stays off).
set -u
repo="$(cd "$(dirname "$0")/.." && pwd)"
HOST="${FPGA_HOST:-jonas@192.168.0.103}"
RQ="${FPGA_QUARTUS:-\$HOME/altera/11.0/quartus}"
RROOT='$HOME/fpga-jobs'
# Windows (Git Bash / MSYS): OpenSSH there has no working ControlMaster, and tar is GNU tar (no bsdtar -s)
case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) ON_WIN=1 ;; *) ON_WIN=0 ;; esac
if [ $ON_WIN = 1 ]; then SSH=(ssh -o BatchMode=yes)
else SSH=(ssh -o BatchMode=yes -o ControlMaster=auto -o "ControlPath=$HOME/.ssh/cm-fpga-%C" -o ControlPersist=120); fi

die() { echo "fpga-remote: $*" >&2; exit 2; }

# ---- per-image lock on the Mac ------------------------------------------------------------------
lock_take() {   # OUTDIR IMAGE OWNERPID
    local l="$1/.lock-$2" said=0
    mkdir -p "$1"
    while ! mkdir "$l" 2>/dev/null; do
        local p; p=$(cat "$l/pid" 2>/dev/null || true)
        if [ -n "$p" ] && ! kill -0 "$p" 2>/dev/null; then
            echo "fpga-remote: removing stale lock of $2 (pid $p gone)"; rm -rf "$l"; continue
        fi
        [ -z "$p" ] && { sleep 1; p=$(cat "$l/pid" 2>/dev/null || true); [ -z "$p" ] && { rm -rf "$l"; continue; }; }
        [ "${FPGA_LOCK_WAIT:-1}" = 0 ] && { echo "fpga-build: FAIL $2: another build of $2 is running (pid $p, lock $l)"; exit 3; }
        [ $said = 1 ] || { echo "fpga-remote: another build of $2 is running (pid $p); waiting"; said=1; }
        sleep 5
    done
    echo "$3" > "$l/pid"
}
lock_drop() { local l="$1/.lock-$2"; [ -d "$l" ] && [ "$(cat "$l/pid" 2>/dev/null)" = "$3" ] && rm -rf "$l"; return 0; }

# ---- move staged outputs into place ---------------------------------------------------------------
publish() {     # STAGE OUTDIR
    local f
    for f in "$1"/* "$1"/.[!.]*; do
        [ -e "$f" ] || continue
        case "$f" in *.rbf) continue ;; esac
        mv -f "$f" "$2/"
    done
    for f in "$1"/*.rbf; do [ -e "$f" ] && mv -f "$f" "$2/"; done
    rmdir "$1" 2>/dev/null || true
}

# the job runner on the host (written into the job dir): slots, wrappers, environment
runner_text() {
cat <<'EOF'
#!/bin/bash
JOB=$(cd "$(dirname "$0")" && pwd)
QR="$1"; DESIGN_REL="$2"; NSLOTS="$3"
[ -n "$NSLOTS" ] || NSLOTS=$(nproc)
SLOTS="$HOME/fpga-jobs/.slots"
mkdir -p "$JOB/qbin" "$JOB/work" "$JOB/out" "$SLOTS"
echo $$ > "$JOB/pid"
for t in quartus_map quartus_fit quartus_asm quartus_sta quartus_sh quartus_cdb quartus_cpf; do
cat > "$JOB/qbin/$t" <<W
#!/bin/bash
# one host slot per Quartus process (flock on \$HOME/fpga-jobs/.slots/N, N < $NSLOTS); queue otherwise
while :; do
  for i in \$(seq 0 $((NSLOTS-1))); do
    exec 9>"$SLOTS/\$i"
    if flock -n 9; then exec "$QR/bin/$t" "\$@"; fi
    exec 9>&-
  done
  sleep 2
done
W
chmod +x "$JOB/qbin/$t"
done
export Q="$JOB/qbin" R="$JOB/src" H="$JOB/src/$DESIGN_REL" W="$JOB/work" OUT="$JOB/out"
export DBX="$R/docs/handoff/fpga-re-data/dbx.json"
cd "$W"
bash -e "$JOB/job.sh" 2>&1 | tee "$JOB/job.log"
st=${PIPESTATUS[0]}
echo "$st" > "$JOB/status"
exit "$st"
EOF
}

cmd_run() {
    [ $# = 3 ] || die "usage: run IMAGE DESIGN_DIR SCRIPT"
    local img="$1" design script="$3"
    design="$(cd "$2" && pwd)" || die "no such dir: $2"
    case "$design/" in "$repo"/*) ;; *) die "$design is not inside $repo" ;; esac
    local rel="${design#"$repo"/}"
    local outdir="${FPGA_OUT:-$design/out}"
    local owner=$PPID
    local job; job="$img-$(date +%Y%m%d-%H%M%S)-$(LC_ALL=C tr -dc a-z0-9 </dev/urandom | head -c 6)"
    lock_take "$outdir" "$img" "$owner"
    local stage="$outdir/.incoming-$job"
    mkdir -p "$stage"
    fail() { echo "fpga-build: FAIL $img $*"; lock_drop "$outdir" "$img" "$owner"; rm -rf "$stage"; exit 1; }

    local tmp; tmp="$(mktemp -d "${TMPDIR:-/tmp}/fpga-remote.XXXXXX")"
    printf '%s\n' "$script" > "$tmp/job.sh"
    runner_text > "$tmp/runner.sh"
    # sources: fpga/ without out/ and sim/ (plus the generated *.drive.qsf), the classifier + database
    # bsdtar: "-C" + dir on their own lines in the -T list change directory
    ( printf -- '-C\n%s\njob.sh\nrunner.sh\n-C\n%s\n' "$tmp" "$repo"
      cd "$repo" && {
        find fpga -path fpga/sim -prune -o -path 'fpga/*/out' -prune -o -type f ! -name '.DS_Store' -print
        find fpga -path fpga/sim -prune -o -path 'fpga/*/out/*.drive.qsf' ! -path '*/.incoming-*' -type f -print
        ls scripts/re/solve_coded.py scripts/re/rbf_parse.py docs/handoff/fpga-re-data/dbx.json
      }; ) > "$tmp/files"
    local rjob="$RROOT/$job"
    trap 'echo "fpga-remote: interrupted, stopping job $job"; "${SSH[@]}" "$HOST" "p=\$(cat $rjob/pid 2>/dev/null) && kill -TERM -- -\$p" 2>/dev/null; rm -rf "$tmp"; fail "(interrupted; job kept: $HOST:fpga-jobs/$job)"' INT TERM
    echo "fpga-remote: job $job on $HOST"
    if tar --version 2>/dev/null | grep -q 'GNU tar'; then
        # GNU tar: no "-C" lines in -T, --transform instead of -s; job.sh / runner.sh go up separately
        { sed -n '7,$p' "$tmp/files" | (cd "$repo" && tar --transform 's,^fpga/,src/fpga/,;s,^scripts/,src/scripts/,;s,^docs/,src/docs/,' \
              -czf - -T -) | "${SSH[@]}" "$HOST" "mkdir -p $rjob && tar -xzf - -C $rjob" \
          && (cd "$tmp" && tar -czf - job.sh runner.sh) | "${SSH[@]}" "$HOST" "tar -xzf - -C $rjob"; } \
            || { rm -rf "$tmp"; fail "(upload to $HOST)"; }
    else
    COPYFILE_DISABLE=1 tar --no-xattrs --no-mac-metadata -s ',^fpga/,src/fpga/,' -s ',^scripts/,src/scripts/,' \
        -s ',^docs/,src/docs/,' -czf - -T "$tmp/files" \
        | "${SSH[@]}" "$HOST" "mkdir -p $rjob && tar -xzf - -C $rjob" || { rm -rf "$tmp"; fail "(upload to $HOST)"; }
    fi
    rm -rf "$tmp"
    if ! "${SSH[@]}" "$HOST" "setsid -w bash $rjob/runner.sh $RQ '$rel' '${FPGA_SLOTS:-}'"; then
        fail "(quartus; job kept: $HOST:fpga-jobs/$job; scripts/fpga-remote.sh log $job / clean $job)"
    fi
    "${SSH[@]}" "$HOST" "tar -czf - -C $rjob/out ." | tar -xzf - -C "$stage" \
        || fail "(download from $HOST; job kept: $HOST:fpga-jobs/$job)"
    local got_rbf=0; ls "$stage"/*.rbf >/dev/null 2>&1 && got_rbf=1
    publish "$stage" "$outdir"
    # the lock covers the .rbf until "finish" has linted it; a job without an .rbf (seed search) ends here
    [ $got_rbf = 1 ] || lock_drop "$outdir" "$img" "$owner"
    "${SSH[@]}" "$HOST" "rm -rf $rjob"
    trap - INT TERM
    echo "fpga-remote: $img done on $HOST"
}

cmd_finish() {
    [ $# -ge 2 ] || die "usage: finish IMAGE OUTDIR [LINT COMMAND...]"
    local img="$1" outdir="$2"; shift 2
    local st=0 lint=none
    if [ $# -gt 0 ]; then "$@"; st=$?; [ $st = 0 ] && lint=PASS || lint=FAIL; fi
    lock_drop "$outdir" "$img" "$PPID"
    local rbf="$outdir/$img.rbf" crc=- ss=- hs=- les=-
    [ -f "$rbf" ] && crc=$(python3 -c 'import sys,zlib; print("%08x" % (zlib.crc32(open(sys.argv[1],"rb").read()) & 0xffffffff))' "$rbf")
    if [ -f "$outdir/$img.sta.rpt" ]; then
        ss=$(grep -m1 'Worst-case setup slack is' "$outdir/$img.sta.rpt" | awk '{print $NF}')
        hs=$(grep -m1 'Worst-case hold slack is' "$outdir/$img.sta.rpt" | awk '{print $NF}')
    fi
    [ -f "$outdir/$img.fit.rpt" ] && les=$(grep -m1 '; Total logic elements' "$outdir/$img.fit.rpt" | awk -F';' '{gsub(/ /,"",$3); print $3}')
    local verdict=PASS; [ $st = 0 ] && [ -f "$rbf" ] || verdict=FAIL
    echo "fpga-build: $verdict $img crc=$crc setup_slack=${ss:--} hold_slack=${hs:--} les=${les:--} lint=$lint"
    [ $verdict = PASS ] || exit $(( st ? st : 1 ))
}

cmd_list() { "${SSH[@]}" "$HOST" 'cd ~/fpga-jobs 2>/dev/null || exit 0; for d in */; do d=${d%/}; [ -d "$d" ] || continue
    s=running; [ -f $d/status ] && s="exit $(cat $d/status)"; p=$(cat $d/pid 2>/dev/null)
    [ "$s" = running ] && ! kill -0 "$p" 2>/dev/null && s=dead; echo "$d  $s"; done'; }
cmd_log() { [ $# = 1 ] || die "usage: log JOB"; "${SSH[@]}" "$HOST" "cat ~/fpga-jobs/$1/job.log"; }
cmd_clean() {
    [ $# = 1 ] || die "usage: clean JOB|--all"
    local sel="$1"; [ "$sel" = --all ] && sel='*'
    case "$sel" in */*|.*) die "bad job name" ;; esac
    "${SSH[@]}" "$HOST" "cd ~/fpga-jobs 2>/dev/null || exit 0; for d in $sel; do [ -d \"\$d\" ] || continue
        p=\$(cat \$d/pid 2>/dev/null); if [ ! -f \$d/status ] && [ -n \"\$p\" ] && kill -0 \$p 2>/dev/null; then echo \"\$d: running, kept\"; continue; fi
        rm -rf \"\$d\" && echo \"\$d: removed\"; done"
}
cmd_check() {
    "${SSH[@]}" "$HOST" "$RQ/bin/quartus_map --version | head -3; echo slots: \${FPGA_SLOTS:-\$(nproc)}; python3 -c 'import numpy; print(\"numpy\", numpy.__version__)'"
}

c="${1:-}"; [ $# -gt 0 ] && shift
case "$c" in
run) cmd_run "$@" ;;
finish) cmd_finish "$@" ;;
list) cmd_list ;;
log) cmd_log "$@" ;;
clean) cmd_clean "$@" ;;
check) cmd_check ;;
*) sed -n '2,40p' "$0"; exit 2 ;;
esac
