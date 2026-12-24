# Distribution: static GNS artifacts

The header-only core needs no artifact. This is only for the opt-in
GameNetworkingSockets backend (`src/online/gns.cpp`).

## Fetching (the normal path)

```sh
sh scripts/fetch-gns.sh --tag gns-v1.6.1-1
```

That selects this machine's platform, downloads
`afterhours-gns-<platform>.tar.gz` and `SHA256SUMS` from the GitHub
release, refuses the archive unless its SHA256 matches, refuses paths
outside `gns/`, and installs `vendor/gns/`:

- `include/steam/` — the pinned BSD-3 GNS headers
- `lib/` — `libGameNetworkingSockets_s` **and** the static protobuf,
  Abseil, utf8, and OpenSSL archives it was built against
- `LICENSE`, `licenses/` — GNS and dependency license texts
- `VERSION` — GNS version, interface, accessor, and triplet

Link a game with the archives in the order
`sh scripts/gns-link-line.sh` prints. Then prove the shipped binary is
not quietly loading the build machine's dylibs:

```sh
sh scripts/check-dynamic-deps.sh path/to/game
```

System libraries stay dynamic on purpose (libSystem, libc, ws2_32, the
system zlib). Protobuf, Abseil, OpenSSL, and GNS itself must not appear.

## Building (what CI does, and the local fallback)

`scripts/build-gns.sh` builds the pinned GNS `v1.6.1` with ICE off. With
`GNS_TOOLCHAIN_FILE`, `GNS_TRIPLET`, and `GNS_DEPS_LIB` set it uses a
vcpkg tree and copies the static dependency archives beside GNS; that
is the release path, because vcpkg is the one dependency source that
ships static protobuf/Abseil/OpenSSL on macOS, Linux, and Windows
(Homebrew Abseil is dylibs only). Without a toolchain it keeps the old
local macOS/Homebrew behaviour, dylib caveat included.

`scripts/package-gns.sh` makes the tarball and its `.sha256` line.
CI (`.github/workflows/ci.yml`) builds and packages every platform on
each PR, then a **fresh-clone job** with no vcpkg and no protobuf
fetches the artifact through `fetch-gns.sh --from-file` — the same
checksum and extraction path as a release — compiles the core and the
real-UDP GNS smoke test, runs loopback, and runs the dynamic-dep check.
Pushing a `gns-v*` tag publishes the artifacts that passed that job,
plus `SHA256SUMS`, as a GitHub release.

No tag has been pushed yet, so `--tag` above names the intended first
release, not one that exists today. Until it does, a consumer either
uses a CI workflow artifact with `--from-file` or builds locally.

## Compatibility

| afterhours-online | Afterhours | GNS | Platform | Compiler | Evidence |
|---|---|---|---|---|---|
| `3cc3f00` + this distribution change | `b0697883` (no link dependency: the core is ECS-free; listed because that is the tree consumers vendored beside it) | `v1.6.1`, `SteamNetworkingSockets012` / `SteamNetworkingSockets_LibV12()` | macOS arm64 (`arm64-osx`) | Apple clang, C++23 | CI build + fresh-clone loopback |
| same | same | same | Linux x64 (`x64-linux`) | GCC, C++23 | CI build + fresh-clone loopback |
| same | same | same | Windows x64 (`x64-windows-static`, `/MT`) | MSVC, C++ latest | CI build + fresh-clone loopback |

Not built, and `fetch-gns.sh` says so rather than guessing: macOS x64,
Linux arm64, Windows arm64, and any console/mobile target. A game on
one of those runs `build-gns.sh` with its own triplet and files the
result here.

## Updating GNS

1. Bump `GNS_VERSION` in `scripts/build-gns.sh` and check whether the
   interface/accessor in `gns_impl.h` changed with it.
2. Let PR CI build all three platforms and pass fresh-clone.
3. Add a compatibility row; do not edit the old one away.
4. Tag `gns-<version>-<n>`. The `-n` is ours: a repackaged artifact of
   the same GNS is a new tag, never a moved one.
