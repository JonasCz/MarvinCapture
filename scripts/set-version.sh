#!/usr/bin/env bash
# scripts/set-version.sh VERSION
#
# Rewrites "version" in the top-level VERSION file in this checkout (not committed), so a
# build or release can carry a version other than the one in the repository. The CI
# workflow (.github/workflows/build.yml) runs it in every job when "Version" is filled in.
set -euo pipefail
die() { echo "set-version.sh: $*" >&2; exit 1; }
[[ $# -eq 1 ]] || die "usage: set-version.sh VERSION"
[[ "$1" =~ ^[0-9]+(\.[0-9]+){0,3}$ ]] || die "version must look like 1.2 or 1.2.3 (got '$1')"
F="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/VERSION"
grep -q '"version"[[:space:]]*:' "$F" || die "VERSION has no \"version\" key"
sed -E "s/(\"version\"[[:space:]]*:[[:space:]]*\")[^\"]*(\")/\1$1\2/" "$F" > "$F.tmp"
mv "$F.tmp" "$F"
echo "VERSION is now $1"
