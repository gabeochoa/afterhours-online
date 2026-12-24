#!/bin/sh
# Fetch a CI-built static GNS artifact into vendor/gns/, checksum first.
#
#   sh scripts/fetch-gns.sh --tag gns-v1.6.1-1
#   sh scripts/fetch-gns.sh --from-file dist/afterhours-gns-macos-arm64.tar.gz \
#       --sums dist/SHA256SUMS
#
# --from-file is the same verification and extraction path CI's
# fresh-clone job runs against a workflow artifact, so the release path
# is exercised before any release exists. There is no unverified mode:
# an archive without a matching SHA256 line is refused.
set -eu

ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
TAG=""
FROM_FILE=""
SUMS=""
PLATFORM="${GNS_PLATFORM:-}"
REPO="${GNS_REPO:-gabeochoa/afterhours-online}"

while [ $# -gt 0 ]; do
  case "$1" in
    --tag) TAG="$2"; shift 2 ;;
    --from-file) FROM_FILE="$2"; shift 2 ;;
    --sums) SUMS="$2"; shift 2 ;;
    --platform) PLATFORM="$2"; shift 2 ;;
    --repo) REPO="$2"; shift 2 ;;
    *)
      echo "fetch-gns: unknown option $1" >&2
      exit 2
      ;;
  esac
done

[ -n "$PLATFORM" ] || PLATFORM="$(sh "$ROOT/scripts/gns-platform.sh")"
NAME="afterhours-gns-$PLATFORM.tar.gz"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT INT TERM

if [ -n "$FROM_FILE" ]; then
  [ -f "$FROM_FILE" ] || { echo "fetch-gns: no such file: $FROM_FILE" >&2; exit 1; }
  cp "$FROM_FILE" "$TMP/$NAME"
  if [ -z "$SUMS" ]; then
    # package-gns.sh writes <archive>.sha256 beside the archive.
    if [ -f "$FROM_FILE.sha256" ]; then
      SUMS="$FROM_FILE.sha256"
    else
      echo "fetch-gns: --sums is required (no $FROM_FILE.sha256)" >&2
      exit 1
    fi
  fi
  cp "$SUMS" "$TMP/SHA256SUMS"
elif [ -n "$TAG" ]; then
  BASE="https://github.com/$REPO/releases/download/$TAG"
  echo "Fetching $BASE/$NAME"
  if ! curl -fL --retry 3 -o "$TMP/$NAME" "$BASE/$NAME"; then
    echo "fetch-gns: no $PLATFORM artifact in release $TAG of $REPO." >&2
    echo "Build it instead: sh scripts/build-gns.sh" >&2
    exit 1
  fi
  curl -fL --retry 3 -o "$TMP/SHA256SUMS" "$BASE/SHA256SUMS"
else
  echo "usage: fetch-gns.sh --tag <release-tag> | --from-file <archive> [--sums <file>]" >&2
  exit 2
fi

EXPECTED="$(awk -v name="$NAME" '$2 == name || $2 == "*" name {print $1}' "$TMP/SHA256SUMS" | head -n 1)"
if [ -z "$EXPECTED" ]; then
  echo "fetch-gns: SHA256SUMS has no line for $NAME" >&2
  exit 1
fi
if command -v sha256sum >/dev/null 2>&1; then
  ACTUAL="$(sha256sum "$TMP/$NAME" | awk '{print $1}')"
else
  ACTUAL="$(shasum -a 256 "$TMP/$NAME" | awk '{print $1}')"
fi
if [ "$ACTUAL" != "$EXPECTED" ]; then
  echo "fetch-gns: SHA256 mismatch for $NAME" >&2
  echo "  expected $EXPECTED" >&2
  echo "  actual   $ACTUAL" >&2
  exit 1
fi

# Refuse an archive that is not exactly gns/ at the top, before extracting.
if tar -tzf "$TMP/$NAME" | grep -qv '^gns\(/\|$\)'; then
  echo "fetch-gns: archive contains paths outside gns/" >&2
  exit 1
fi
if tar -tzf "$TMP/$NAME" | grep -q '\.\.'; then
  echo "fetch-gns: archive contains .. paths" >&2
  exit 1
fi

mkdir -p "$ROOT/vendor"
rm -rf "$ROOT/vendor/gns"
tar -C "$ROOT/vendor" -xzf "$TMP/$NAME"
echo "Installed $PLATFORM GNS artifact to $ROOT/vendor/gns"
cat "$ROOT/vendor/gns/VERSION"
