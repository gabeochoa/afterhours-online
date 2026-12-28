# Distribution: static GNS artifacts

Only for the opt-in GNS backend; the header-only core needs nothing.

## Fetch

```sh
sh scripts/fetch-gns.sh --tag gns-v1.6.1-1
```

Selects the platform, verifies SHA256, refuses paths outside `gns/`, and
installs `vendor/gns/` (headers, GNS + static protobuf/Abseil/utf8/OpenSSL,
licenses, `VERSION`). No tag has been pushed yet: until then use a CI
artifact with `--from-file`, or build locally.

Link with `sh scripts/gns-link-line.sh`, then check the shipped binary:

```sh
sh scripts/check-dynamic-deps.sh path/to/game
```

System libraries stay dynamic; protobuf, Abseil, OpenSSL, and GNS must not
appear.

## Build

`scripts/build-gns.sh` builds pinned GNS `v1.6.1`, ICE off. With
`GNS_TOOLCHAIN_FILE`, `GNS_TRIPLET`, and `GNS_DEPS_LIB` it copies vcpkg's
static dependencies beside GNS (the release path; Homebrew Abseil is dylibs
only). Without them, local macOS/Homebrew, dylib caveat included.

CI packages every platform per PR; on main and tags a fresh-clone job
with no vcpkg or protobuf fetches via `--from-file`, runs real-UDP
loopback, and checks dynamic deps. A `gns-v*` tag publishes artifacts that passed, plus
`SHA256SUMS`.

## Compatibility

| afterhours-online | Afterhours | GNS | Platform | Compiler |
|---|---|---|---|---|
| `3cc3f00` + OG-08 | `b0697883` (no link dependency) | `v1.6.1`, LibV12 | macOS arm64 | Apple clang, C++23 |
| same | same | same | Linux x64 | GCC, C++23 |
| same | same | same | Windows x64, `/MT` | MSVC, C++ latest |

Evidence is the CI build + fresh-clone loopback for each row. Not built:
macOS x64, Linux arm64, Windows arm64, console/mobile. Fetch says so.

## Updating GNS

1. Bump `GNS_VERSION`; check the interface/accessor.
2. PR CI passes all platforms and fresh-clone.
3. Add a compatibility row; keep the old one.
4. Tag `gns-<version>-<n>` — a repackage is a new tag, never a moved one.
