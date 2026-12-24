#!/bin/sh
# Print the release-artifact platform id for this machine, or fail loudly.
# One spelling, used by package, fetch, and CI, so an artifact cannot be
# built under one name and fetched under another.
set -eu

os="$(uname -s 2>/dev/null || echo unknown)"
arch="$(uname -m 2>/dev/null || echo unknown)"
case "$os/$arch" in
  Darwin/arm64) echo "macos-arm64" ;;
  Darwin/x86_64) echo "macos-x64" ;;
  Linux/x86_64|Linux/amd64) echo "linux-x64" ;;
  Linux/aarch64|Linux/arm64) echo "linux-arm64" ;;
  MINGW*/x86_64|MSYS*/x86_64|CYGWIN*/x86_64) echo "windows-x64" ;;
  *)
    echo "gns-platform: no GNS artifact platform for $os/$arch" >&2
    exit 1
    ;;
esac
