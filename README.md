# afterhours-online

Drop-in multiplayer plumbing for afterhours games.

The core is **header-only**: add this folder to a game's include path and
include only what the game uses. The core does not add a `.cpp` file, a link
flag, Steamworks, or GNS to a build.

| Header | What it provides |
| --- | --- |
| `src/online/core.h` | `Transport`, peer IDs, channels, packets, events |
| `src/online/serialize.h` | Tiny explicit little-endian packet `Writer` / `Reader` |
| `src/online/zpp_serialize.h` | One include point for vendored zpp::bits: little-endian `WireOut` / `WireIn` archives for struct-level wire messages |
| `src/online/local.h` | In-process server/client transport for single-player and tests |
| `src/online/online.h` | Convenience include for all of the above |
| `src/online/testing.h` | Optional test support: event pump/matchers, sequence envelope, fault-injecting transport decorator |
| `src/online/snapshot.h` | `SnapshotBuffer<T>` interpolation buffer (stale/duplicate accounting, no extrapolation) and wall-clock `RateGate` send pacing, `AdaptiveInterpolationDelay` from arrival jitter |
| `src/online/input_ack.h` | `InputHistory<T>` redundant unacked input tail and `InputReceiver` apply-once ack bookkeeping |
| `src/online/rollback.h` | `RollbackSession<State, Input>`: input delay, prediction, bounded resimulation, checksums, and a lockstep mode. No consumer yet; determinism is the game's promise |
| `src/online/codec.h` | Typed-packet codec over zpp::bits: type byte first, validated on decode, exact exhaustion required |
| `src/online/endpoint.h` | `parse_endpoint`/`format_endpoint` (syntax; `resolve.h` resolves names in the backend, with an address-family policy), `ConnectAttempt` deadline/status UX, per-peer `RttTracker`, `EdgeLatch` for unreliable inputs |
| `src/online/session.h` | Session adapter seam: `PeerBook<Side>` assignment bookkeeping and `SessionDriver` event pump (ECS-free) |
| `src/online/handshake.h` | `HandshakeServer<Side, Hello>`: validate/assign/Welcome or Bye-then-drop, over the session PeerBook |
| `src/online/ecs.h` | Optional Afterhours plugin on that seam: peers as entities, inbox/outbox, poll/send/reap systems. The only header here that includes Afterhours |

Backends that need a real library (standalone GNS first, Steamworks later)
are intentionally **opt-in**: a game that wants one adds that backend's one
`.cpp` file and one link flag to its own build. Games that do not want it
never compile or link it.

## GNS backend (direct IP)

- `src/online/gns.h` — public `GnsTransport` (no GNS headers leak through).
- `src/online/gns_impl.h` — implementation, included by `gns.cpp` only.
- `src/online/gns.cpp` — the one TU a game adds, plus the static library.
- `scripts/fetch-gns.sh` — fetches a CI-built static artifact (GNS
  v1.6.1 plus static protobuf/Abseil/OpenSSL) into `vendor/gns/`,
  SHA256-verified. See `docs/distribution.md`.
- `scripts/build-gns.sh` — what CI runs, and the local fallback: builds
  pinned GNS v1.6.1 (interface `SteamNetworkingSockets012` /
  `SteamNetworkingSockets_LibV12()`) into `vendor/gns/`.
- `tests/online_gns_test.cpp` — server+client loopback over real UDP:
  connect, reliable/unreliable delivery, peer ids, channel mapping, drop.

Server allocates peer ids (`kServerPeer`, then `kFirstRemotePeer` up, cap
4 or `GnsTransport(max_peers)`); a client's local id stays invalid until
the game handshake calls
`set_local_peer_id`. Channels map 1:1 to GNS send flags. For how the
backend works inside (callback routing, poll order, close paths), see
`docs/gns-internals.md`. The CI artifacts carry the whole static dependency chain;
`scripts/check-dynamic-deps.sh <binary>` proves a shipped game is not
loading protobuf/Abseil/OpenSSL from the build machine. A local
Homebrew build still has the old dylib caveat (see the script header).

`pumpkin-beachball` (Slime Volleyball) is the first consumer. This is its
own repository, vendored into that game as a submodule; keeping it
self-contained preserves the same public header surface either way.

## Testing

- `tests/online_core_test.cpp` — codec, local transport, and test-support
  units. No dependencies.
- `tests/online_gns_test.cpp` — small real-UDP smoke test.
- `tests/online_gns_ipv6_test.cpp` — IPv6 and IPv4 on one GNS socket.
- `tests/online_e2e_test.cpp` — configurable end-to-end contract matrix:
  27 scenarios (lifecycle, routing, channels, payload boundaries,
  disconnects, capacity, simultaneous joins, flood, reconnect/restart, and
  fault injection) run against `LocalTransport` and, when compiled with
  `-DONLINE_E2E_WITH_GNS`, `GnsTransport`. Run it with `--help`; backend
  differences are explicit capability flags and known gaps report as
  `XFAIL` instead of being hidden.

See `docs/e2e-testing.md` for the full layered strategy, every runner
option, the setup/failure-mode playbook, and suggested CI tiers.

Wire compatibility is `docs/wire-evolution.md`.

## Tests, one command

```sh
python3 scripts/run-tests.py          # core + local e2e matrix
python3 scripts/run-tests.py --gns    # plus every real-UDP GNS test
```

## Known gaps

`docs/gaps.md` is the maintained list of library-level gaps, release
work, test-evidence limits, and future scope. Update it in the same
change whenever behavior closes or changes one of its entries.
