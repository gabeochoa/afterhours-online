#!/bin/sh
# Print the static link line for vendor/gns/, in an order a one-pass
# linker accepts.
#
#   clang++ ... src/online/gns.cpp $(sh scripts/gns-link-line.sh)
#
# GNS first, then protobuf and its Abseil archives, then OpenSSL. Linux
# gets --start-group around the dependency archives because Abseil's
# archives reference each other in cycles no single ordering satisfies.
# Paths are absolute; a checkout path containing spaces will not survive
# word-splitting this output, and neither will most game makefiles.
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
    # shellcheck disable=SC2086
    echo "$gns -Wl,--start-group$deps -Wl,--end-group -lpthread -ldl -lz"
    ;;
  Darwin)
    # OpenSSL's static archives want Security/CoreFoundation; zlib is the
    # system one and stays dynamic on purpose.
    # shellcheck disable=SC2086
    echo "$gns$deps -lz -framework Security -framework CoreFoundation"
    ;;
  *)
    # MSVC resolves archives in more than one pass, but the Windows socket
    # and crypto system libraries still have to be named.
    # shellcheck disable=SC2086
    echo "$gns$deps ws2_32.lib crypt32.lib bcrypt.lib advapi32.lib user32.lib"
    ;;
esac
