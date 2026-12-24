#!/bin/sh
# Build the pinned GameNetworkingSockets release as a static library and
# install it (plus its BSD-3 headers) into ../vendor/gns/.
#
# Consumers should normally fetch a CI artifact instead:
#
#   sh scripts/fetch-gns.sh --tag gns-v1.6.1-1
#
# This script is what CI runs, and the local fallback when no artifact
# exists for a platform. It has two dependency modes:
#
# - CI / static: set GNS_TOOLCHAIN_FILE to a vcpkg toolchain and
#   GNS_TRIPLET to the triplet (arm64-osx, x64-linux, x64-windows-static).
#   Protobuf, Abseil, and OpenSSL archives from that vcpkg tree are copied
#   beside GNS, so the packaged vendor/gns/ is the whole link.
# - Local macOS: no toolchain set. Homebrew cmake/protobuf/openssl@3 are
#   used as before; that archive may still pull Homebrew dylibs at game
#   link time, which is exactly why it is not the release path.
#
# Requirements (local macOS/Homebrew): cmake, protobuf, abseil, openssl@3
#   brew install cmake protobuf abseil openssl@3
set -eu

GNS_VERSION="v1.6.1" # interface SteamNetworkingSockets012 (LibV12)
PLUGIN_ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
WORK="$PLUGIN_ROOT/vendor/gns-work"
OUT="$PLUGIN_ROOT/vendor/gns"

if { [ -f "$OUT/lib/libGameNetworkingSockets_s.a" ] ||
     [ -f "$OUT/lib/GameNetworkingSockets_s.lib" ]; } &&
   [ "${FORCE:-0}" != "1" ]; then
  echo "GNS already built in $OUT/lib (FORCE=1 to rebuild)"
  exit 0
fi

if [ ! -d "$WORK/src/.git" ]; then
  mkdir -p "$WORK"
  git clone --depth 1 --branch "$GNS_VERSION" \
    https://github.com/ValveSoftware/GameNetworkingSockets.git "$WORK/src"
fi

# MSVC runtime is named too: vcpkg's static triplet is /MT and GNS
# otherwise defaults to /MD, a mismatch only the final game link sees.
# A toolchain changes every dependency path in the cache. CI starts fresh,
# but a developer switching between Homebrew and vcpkg locally should not
# get a configure error they have to decode.
if [ "${FORCE:-0}" = "1" ]; then
  rm -rf "$WORK/build"
fi

set -- -S "$WORK/src" -B "$WORK/build" \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIB=OFF -DBUILD_STATIC_LIB=ON \
  -DBUILD_EXAMPLES=OFF -DBUILD_TESTS=OFF -DBUILD_TOOLS=OFF \
  -DENABLE_ICE=OFF \
  -DProtobuf_USE_STATIC_LIBS=ON \
  -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded

if [ -n "${GNS_TOOLCHAIN_FILE:-}" ]; then
  set -- "$@" -DCMAKE_TOOLCHAIN_FILE="$GNS_TOOLCHAIN_FILE"
  if [ -n "${GNS_TRIPLET:-}" ]; then
    set -- "$@" -DVCPKG_TARGET_TRIPLET="$GNS_TRIPLET"
  fi
  # The pinned GNS tree has its own vcpkg.json (with ICE on by default).
  # Our deps are installed explicitly by CI; manifest mode would install a
  # second, different set into the build tree.
  set -- "$@" -DVCPKG_MANIFEST_MODE=OFF
else
  OPENSSL_ROOT="${OPENSSL_ROOT_DIR:-$(brew --prefix openssl@3 2>/dev/null || echo /opt/homebrew/opt/openssl@3)}"
  PROTOBUF_ROOT="${Protobuf_ROOT:-$(brew --prefix protobuf 2>/dev/null || echo /opt/homebrew/opt/protobuf)}"
  [ -d "$OPENSSL_ROOT" ] && set -- "$@" -DOPENSSL_ROOT_DIR="$OPENSSL_ROOT"
  [ -d "$PROTOBUF_ROOT" ] && set -- "$@" -DProtobuf_ROOT="$PROTOBUF_ROOT"
fi

# Visual Studio is multi-config and needs the architecture plus a config
# at build time; Make/Ninja took Release above and ignore --config.
case "$(uname -s 2>/dev/null || echo unknown)" in
  MINGW*|MSYS*|CYGWIN*) set -- "$@" -A x64 ;;
esac

cmake "$@"
cmake --build "$WORK/build" --config Release -j 8

LIB="$(find "$WORK/build" \( -name 'libGameNetworkingSockets_s.a' -o \
  -name 'GameNetworkingSockets_s.lib' \) | head -n 1)"
if [ -z "$LIB" ]; then
  echo "build-gns: no static GNS library under $WORK/build" >&2
  exit 1
fi

mkdir -p "$OUT/lib" "$OUT/include"
# Clear stale archives from a previous platform/mode: a packaged vendor/gns
# holding two platforms' protobuf is worse than no package.
rm -f "$OUT"/lib/*.a "$OUT"/lib/*.lib
cp "$LIB" "$OUT/lib/"
rm -rf "$OUT/include/steam"
cp -R "$WORK/src/include/steam" "$OUT/include/"
cp "$WORK/src/LICENSE" "$OUT/" 2>/dev/null || true

# Static dependencies, when a prefix is named. GNS_DEPS_LIB is the vcpkg
# installed/<triplet>/lib directory in CI. protoc is a build tool, not a
# game link dependency, and debug archives never ship.
if [ -n "${GNS_DEPS_LIB:-}" ]; then
  if [ ! -d "$GNS_DEPS_LIB" ]; then
    echo "build-gns: GNS_DEPS_LIB does not exist: $GNS_DEPS_LIB" >&2
    exit 1
  fi
  copied=0
  for archive in "$GNS_DEPS_LIB"/*.a "$GNS_DEPS_LIB"/*.lib; do
    [ -f "$archive" ] || continue
    case "$(basename "$archive")" in
      *protoc*|*protobuf-lite*) continue ;;
    esac
    cp "$archive" "$OUT/lib/"
    copied=$((copied + 1))
  done
  if [ "$copied" -eq 0 ]; then
    echo "build-gns: no static dependencies in $GNS_DEPS_LIB" >&2
    exit 1
  fi
  echo "Copied $copied static dependency archives"
  # Third-party license texts travel with the archives that need them.
  if [ -d "$GNS_DEPS_LIB/../share" ]; then
    mkdir -p "$OUT/licenses"
    for license in "$GNS_DEPS_LIB"/../share/*/copyright; do
      [ -f "$license" ] || continue
      name="$(basename "$(dirname "$license")")"
      cp "$license" "$OUT/licenses/$name.txt"
    done
  fi
fi

cat > "$OUT/VERSION" <<EOF
gns=$GNS_VERSION
interface=SteamNetworkingSockets012
accessor=SteamNetworkingSockets_LibV12
triplet=${GNS_TRIPLET:-local}
EOF
echo "GNS $GNS_VERSION installed to $OUT"
