#!/bin/sh
# Static link line for vendor/gns/ (Linux: --start-group for Abseil cycles).
# Paths with spaces will not survive word-splitting.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
LIB="$ROOT/vendor/gns/lib"
[ -d "$LIB" ] || { echo "gns-link-line: $LIB missing" >&2; exit 1; }

gns=""
deps=""
for archive in "$LIB"/*.a "$LIB"/*.lib; do
  [ -f "$archive" ] || continue
  case "$(basename "$archive")" in
    *GameNetworkingSockets_s*) gns="$archive" ;;
    *) deps="$deps $archive" ;;
  esac
done
[ -n "$gns" ] || { echo "gns-link-line: no GNS archive in $LIB" >&2; exit 1; }

case "$(uname -s 2>/dev/null || echo unknown)" in
  Linux)
    echo "$gns -Wl,--start-group$deps -Wl,--end-group -lpthread -ldl -lz"
    ;;
  Darwin)
    echo "$gns$deps -lz -framework Security -framework CoreFoundation"
    ;;
  *)
    echo "$gns$deps ws2_32.lib crypt32.lib bcrypt.lib advapi32.lib user32.lib"
    ;;
esac
