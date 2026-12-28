#pragma once

// Header-only, transport-agnostic multiplayer primitives for afterhours
// games. This file intentionally has no ECS, socket, Steam, or GNS
// dependency: a game can include it without changing how it links.

#include <any>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace afterhours::online {

inline constexpr std::uint32_t kProtocolVersion = 1;

using PeerId = std::int32_t;
inline constexpr PeerId kInvalidPeer = -1;
inline constexpr PeerId kServerPeer = 0;
inline constexpr PeerId kFirstRemotePeer = 10000;

enum class Channel : std::uint8_t {
  Reliable,
  Unreliable,
  UnreliableNoDelay,
};

struct Connected {
  PeerId peer;
  // Server only; always empty on a client.
  std::any user_data{};
};

// Why a connection ended, in portable terms. Backends map their native
// codes onto these; anything unrecognized stays Unknown rather than
// leaking a backend error number into game code.
enum class DisconnectReason : std::uint8_t {
  Unknown,
  ClosedByPeer,  // the other end closed (or its app dropped us)
  Unreachable,   // timed out before or while connected
  Rejected,      // refused by the peer's admission policy
  LocalProblem,  // this host's network stack reported a problem
  LocalClose,    // this endpoint initiated the close
  ServerFull,    // capacity, which is not a policy saying no
};

struct Disconnected {
  PeerId peer;
  DisconnectReason reason = DisconnectReason::Unknown;
};

// A snapshot of one connection's health. Values a backend cannot
// measure stay at their "unknown" defaults (-1). Jitter is a
// high-water mark since the previous query on backends that track it.
struct ConnectionStats {
  int ping_ms = -1;
  float quality_local = -1.f;  // 0..1 delivered, locally observed
  float quality_remote = -1.f; // 0..1 delivered, peer observed
  float out_packets_per_sec = 0.f;
  float out_bytes_per_sec = 0.f;
  float in_packets_per_sec = 0.f;
  float in_bytes_per_sec = 0.f;
  int send_rate_bytes_per_sec = 0;
  std::int64_t pending_unreliable = 0;
  std::int64_t pending_reliable = 0;
  std::int64_t sent_unacked_reliable = 0;
  std::int64_t queue_time_us = 0;
  int jitter_us = -1;
};

struct Packet {
  PeerId from = kInvalidPeer;
  std::vector<std::byte> payload;
  Channel channel = Channel::Unreliable;
};

using Event = std::variant<Connected, Disconnected, Packet>;

struct AdmissionRequest {
  std::string remote_address; // numeric; empty in-process
  std::uint16_t remote_port = 0;
  std::uint16_t listen_port = 0;
  std::size_t connected_peers = 0;
  std::size_t parked_peers = 0; // so a policy can bound its own queue
  std::size_t max_peers = 0; // 0 means the backend has no cap
  bool in_process = false;
};

struct AdmissionDecision {
  enum class Kind { Accept, Reject, Park };

  Kind kind = Kind::Accept;
  // Reject: the GNS close debug string. It is not in the portable
  // Event, so a menu gets the reason enum, not this text; words for a
  // person belong in the handshake's Bye.
  std::string reason;
  // Parked data is kept; a retry accept's own data replaces it.
  std::any user_data;

  static AdmissionDecision accept(std::any user_data = {}) {
    return {Kind::Accept, {}, std::move(user_data)};
  }
  static AdmissionDecision reject(std::string reason) {
    return {Kind::Reject, std::move(reason), {}};
  }
  static AdmissionDecision park(std::string reason = {},
                                std::any user_data = {}) {
    return {Kind::Park, std::move(reason), std::move(user_data)};
  }
};

using AdmissionPolicy =
    std::function<AdmissionDecision(const AdmissionRequest &)>;

namespace detail {
// A throwing policy rejects; it must not unwind through a C callback.
inline AdmissionDecision evaluate_admission(const AdmissionPolicy &policy,
                                            const AdmissionRequest &request) {
  if (!policy)
    return AdmissionDecision::accept();
  try {
    return policy(request);
  } catch (...) {
    return AdmissionDecision::reject("admission policy failed");
  }
}
}

class Transport {
public:
  Transport() = default;
  Transport(const Transport &) = delete;
  Transport &operator=(const Transport &) = delete;
  virtual ~Transport() = default;

  // Put this endpoint in authoritative-host mode. Local transports ignore
  // the port; socket transports bind to it.
  virtual bool listen(std::uint16_t port) = 0;

  // Connect as a client. Local transports ignore host/port and attach to
  // their in-process hub; socket transports interpret them normally.
  virtual bool connect(std::string_view host, std::uint16_t port) = 0;

  // Close this endpoint and notify connected peers where the backend can.
  virtual void close() = 0;

  // Drop one peer (server rejecting a join, client leaving). Backends that
  // cannot drop individual peers return false. The dropped peer observes a
  // Disconnected event on its own endpoint where the backend can deliver it.
  virtual bool disconnect(PeerId) { return false; }

  virtual bool send(PeerId to, std::span<const std::byte> payload,
                    Channel channel) = 0;
  virtual bool broadcast(std::span<const std::byte> payload,
                         Channel channel) = 0;
  virtual std::optional<Event> poll() = 0;

  // Client endpoints learn their server-assigned id from the game
  // handshake (the transport cannot know it at connect time). Backends
  // that assign ids locally ignore this.
  virtual void set_local_peer_id(PeerId) {}

  [[nodiscard]] virtual PeerId local_peer_id() const = 0;
  [[nodiscard]] virtual bool is_server() const = 0;
  [[nodiscard]] virtual bool is_open() const = 0;

  // Parked: no PeerId/packets until retry_parked_admissions().
  virtual void set_admission_policy(AdmissionPolicy policy) {
    admission_policy = std::move(policy);
  }
  [[nodiscard]] virtual std::size_t parked_admissions() const { return 0; }
  virtual void retry_parked_admissions() {}

  // A copy, erased on disconnect; use a shared_ptr for shared state.
  [[nodiscard]] virtual std::any peer_user_data(PeerId) const { return {}; }
  virtual bool set_peer_user_data(PeerId, std::any) { return false; }

  // Connection health for one peer, when the backend can measure it.
  // Backends without a native source return std::nullopt (the default).
  [[nodiscard]] virtual std::optional<ConnectionStats>
  connection_stats(PeerId) const {
    return std::nullopt;
  }

protected:
  AdmissionPolicy admission_policy;
};

inline std::vector<std::byte> bytes_from(std::string_view text) {
  std::vector<std::byte> out;
  out.reserve(text.size());
  for (char c : text)
    out.push_back(static_cast<std::byte>(c));
  return out;
}

inline std::string_view view_bytes(std::span<const std::byte> bytes) {
  return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
}

// Small stable hash for a protocol label. It is a compatibility guard, not
// a security mechanism.
inline consteval std::uint32_t protocol_hash(std::string_view label) {
  std::uint32_t hash = 2166136261u;
  for (char c : label) {
    hash ^= static_cast<unsigned char>(c);
    hash *= 16777619u;
  }
  return hash;
}

} // namespace afterhours::online
