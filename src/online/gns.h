#pragma once

// Standalone GameNetworkingSockets backend (direct IP / LAN).
//
// Opt-in, like every non-header backend: a game that wants GNS adds
// `src/online/gns.cpp` to its build and links the static library from
// `scripts/build-gns.sh` (`-lGameNetworkingSockets_s` plus its
// protobuf/OpenSSL deps). This header is safe to include anywhere: it
// pulls in no GNS/Steam headers and no link dependency by itself.
//
// Semantics match LocalTransport where the wire allows it:
// - listen() puts the endpoint in server mode (local id kServerPeer);
//   accepted clients get server-allocated ids from kFirstRemotePeer,
//   up to the endpoint's max_peers (default 4).
// - connect() makes a client whose local id stays kInvalidPeer until
//   the game protocol learns its assigned id and calls
//   set_local_peer_id() (see the Hello/Welcome handshake in the game).
// - Channel maps 1:1 to the GNS send flags; nothing is silently
//   upgraded to reliable.
//
// Thread safety (mig-M14): every method may be called from any thread,
// including a server thread polling while the main thread runs a
// client, which is the topology that asked. One backend-wide recursive
// lock serialises endpoints, registries, and callbacks; see gns_impl.h
// for why it is not one lock per endpoint. Two things it does not do:
// keep a transport alive (destroying one another thread is using is
// still the caller's bug), and order events between two threads
// polling the same endpoint. An admission policy runs under the lock,
// so keep it fast and do not wait in it for a thread that needs the
// transport.

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

#include "core.h"

namespace afterhours::online {

class GnsTransport final : public Transport {
public:
  // Remote peers a server endpoint accepts. Four was a hardcoded
  // constant in the implementation, which made a two-player game's cap
  // and a sixteen-player game's ceiling the library's decision
  // (mig-M15). It is a constructor argument because capacity is a
  // property of the endpoint a game builds, not of one listen() call
  // among several; 0 is refused at listen() rather than silently
  // becoming something else.
  static constexpr std::size_t kDefaultMaxPeers = 4;

  GnsTransport();
  explicit GnsTransport(std::size_t max_peers);
  ~GnsTransport() override;

  bool listen(std::uint16_t port) override;
  bool connect(std::string_view host, std::uint16_t port) override;
  void close() override;
  bool disconnect(PeerId peer) override;
  bool send(PeerId to, std::span<const std::byte> payload,
            Channel channel) override;
  bool broadcast(std::span<const std::byte> payload, Channel channel) override;
  std::optional<Event> poll() override;

  [[nodiscard]] PeerId local_peer_id() const override;
  [[nodiscard]] bool is_server() const override;
  [[nodiscard]] bool is_open() const override;
  [[nodiscard]] std::optional<ConnectionStats>
  connection_stats(PeerId peer) const override;

  // Client only: record the server-assigned id from the game handshake.
  void set_local_peer_id(PeerId peer) override;

  // Connected peers (server: accepted clients; client: {kServerPeer}
  // once connected). Useful for session bookkeeping and tests.
  [[nodiscard]] std::vector<PeerId> peers() const;
  [[nodiscard]] std::size_t max_peers() const;

  void set_admission_policy(AdmissionPolicy policy) override;
  [[nodiscard]] std::size_t parked_admissions() const override;
  void retry_parked_admissions() override;
  [[nodiscard]] std::any peer_user_data(PeerId peer) const override;
  bool set_peer_user_data(PeerId peer, std::any data) override;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// True when this binary was linked with gns.cpp. The weak fallback in
// core consumers is simply not calling GnsTransport; this helper lets a
// game compiled with the backend report it at runtime (menus, --help).
[[nodiscard]] bool gns_backend_linked();

} // namespace afterhours::online
