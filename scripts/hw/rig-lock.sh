#!/bin/bash
# Exclusive lock on the Linux hardware rig (default jonas@192.168.0.103): one agent / person drives the boxes
# at a time. The lock is the directory ~/rig.lock on the host (mkdir is atomic); ~/rig.lock/owner says who and when.
#
#   scripts/hw/rig-lock.sh take NAME [MAX_MIN]   wait until the lock is free, take it for NAME, exit 0.
#                                                The waiting happens on the host in one ssh session (a check every
#                                                5 s, no output): run it in the background and get notified when it
#                                                exits, instead of sleeping and polling. MAX_MIN (default 240): give
#                                                up after that many minutes, exit 3. Exit 0 also if NAME holds it.
#   scripts/hw/rig-lock.sh try NAME              take it if free (exit 0), else print the owner and exit 1.
#   scripts/hw/rig-lock.sh release NAME          release it if NAME holds it (exit 0), else exit 1.
#   scripts/hw/rig-lock.sh who                   print the owner, or "free".
# Never steal the lock: if an owner looks stale, ask the lead.
set -u
HOST="${RIG_HOST:-jonas@192.168.0.103}"
cmd="${1:-}"; name="${2:-}"
r() { ssh -o BatchMode=yes -o ServerAliveInterval=30 "$HOST" "$@"; }
case "$cmd" in
    take)
        [ -n "$name" ] || { echo "usage: $0 take NAME [MAX_MIN]" >&2; exit 2; }
        max=$(( ${3:-240} * 60 ))
        r "n=$(printf %q "$name"); t=0
           while :; do
               if mkdir ~/rig.lock 2>/dev/null; then echo \"\$n \$(date)\" > ~/rig.lock/owner; echo \"rig-lock: taken by \$n\"; exit 0; fi
               case \"\$(cat ~/rig.lock/owner 2>/dev/null)\" in \"\$n \"*) echo \"rig-lock: already held by \$n\"; exit 0 ;; esac
               [ \$t -ge $max ] && { echo \"rig-lock: still held by \$(cat ~/rig.lock/owner 2>/dev/null) after $max s\"; exit 3; }
               sleep 5; t=\$((t + 5))
           done" ;;
    try)
        [ -n "$name" ] || { echo "usage: $0 try NAME" >&2; exit 2; }
        r "n=$(printf %q "$name")
           if mkdir ~/rig.lock 2>/dev/null; then echo \"\$n \$(date)\" > ~/rig.lock/owner; echo \"rig-lock: taken by \$n\"; exit 0; fi
           case \"\$(cat ~/rig.lock/owner 2>/dev/null)\" in \"\$n \"*) echo \"rig-lock: already held by \$n\"; exit 0 ;; esac
           echo \"rig-lock: held by \$(cat ~/rig.lock/owner 2>/dev/null)\"; exit 1" ;;
    release)
        [ -n "$name" ] || { echo "usage: $0 release NAME" >&2; exit 2; }
        r "n=$(printf %q "$name")
           case \"\$(cat ~/rig.lock/owner 2>/dev/null)\" in \"\$n \"*) rm -rf ~/rig.lock; echo \"rig-lock: released by \$n\"; exit 0 ;; esac
           echo \"rig-lock: not held by \$n (owner: \$(cat ~/rig.lock/owner 2>/dev/null || echo none))\"; exit 1" ;;
    who)
        r 'cat ~/rig.lock/owner 2>/dev/null || echo free' ;;
    *)
        sed -n '2,13p' "$0"; exit 2 ;;
esac
