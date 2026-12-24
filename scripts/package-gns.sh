#!/bin/sh
# Package vendor/gns/ as a release artifact plus its SHA256 line.
#
#   sh scripts/package-gns.sh [output-dir]
#
# Prints "<archive> <sha256>" on the last line, which is what CI collects
# into SHA256SUMS. The archive holds gns/ at its top level, never a
# developer's absolute vendor path.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
OUT_DIR="${1:-$ROOT/dist}"
PLATFORM="${GNS_PLATFORM:-$(sh "$ROOT/scripts/gns-platform.sh")}"
NAME="afterhours-gns-$PLATFORM.tar.gz"

if [ ! -f "$ROOT/vendor/gns/VERSION" ]; then
  echo "package-gns: vendor/gns/VERSION missing; run scripts/build-gns.sh" >&2
  exit 1
fi
if ! ls "$ROOT"/vendor/gns/lib/*GameNetworkingSockets_s.* >/dev/null 2>&1; then
  echo "package-gns: no GNS static library in vendor/gns/lib" >&2
  exit 1
fi

mkdir -p "$OUT_DIR"
tar -C "$ROOT/vendor" -czf "$OUT_DIR/$NAME" gns

if command -v sha256sum >/dev/null 2>&1; then
  SUM="$(sha256sum "$OUT_DIR/$NAME" | awk '{print $1}')"
else
  SUM="$(shasum -a 256 "$OUT_DIR/$NAME" | awk '{print $1}')"
fi
printf '%s  %s\n' "$SUM" "$NAME" > "$OUT_DIR/$NAME.sha256"
echo "$OUT_DIR/$NAME $SUM"
