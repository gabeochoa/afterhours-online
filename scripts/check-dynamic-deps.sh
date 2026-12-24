#!/bin/sh
# Fail if a shipped binary still loads GNS's dependency chain dynamically.
#
#   sh scripts/check-dynamic-deps.sh path/to/game
#
# A static libGameNetworkingSockets_s.a proves nothing on its own: the
# Homebrew build linked protobuf/Abseil/OpenSSL dylibs that only existed
# on the build machine. System libraries (libSystem, libc, ws2_32, the
# system zlib) are fine and are not what this looks for.
set -eu

BIN="${1:?usage: check-dynamic-deps.sh <binary>}"
[ -f "$BIN" ] || { echo "check-dynamic-deps: no such file: $BIN" >&2; exit 1; }

case "$(uname -s 2>/dev/null || echo unknown)" in
  Darwin) DEPS="$(otool -L "$BIN")" ;;
  Linux) DEPS="$(ldd "$BIN")" ;;
  MINGW*|MSYS*|CYGWIN*)
    if command -v dumpbin >/dev/null 2>&1; then
      DEPS="$(dumpbin -dependents "$BIN")"
    elif command -v objdump >/dev/null 2>&1; then
      DEPS="$(objdump -p "$BIN" | grep -i 'DLL Name' || true)"
    else
      echo "check-dynamic-deps: need dumpbin or objdump on Windows" >&2
      exit 1
    fi
    ;;
  *)
    echo "check-dynamic-deps: unsupported platform" >&2
    exit 1
    ;;
esac

echo "$DEPS"
BAD="$(printf '%s\n' "$DEPS" | grep -iE 'protobuf|absl|gamenetworkingsockets|libssl|libcrypto|openssl|homebrew|vcpkg' || true)"
if [ -n "$BAD" ]; then
  echo "check-dynamic-deps: $BIN loads non-system network dependencies:" >&2
  echo "$BAD" >&2
  exit 1
fi
echo "check-dynamic-deps: $BIN has no dynamic GNS dependency chain"
