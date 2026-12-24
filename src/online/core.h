#pragma once

// Header-only, transport-agnostic multiplayer primitives for afterhours
// games. This file intentionally has no ECS, socket, Steam, or GNS
// dependency: a game can include it without changing how it links.

#include <any>
#include <cstddef>
#include <functional>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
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
  // Whatever the admission policy attached to this connection, on the
  // server end only. Admission is the one moment a game knows something
  // about a connection before it has a PeerId -- which address, which
  // slot it was saving, why it was let in -- and without a way to carry
  // that across, the Connected event arrives anonymous and the game
  // re-derives it or keys a side table by address. Empty when no policy
  // attached anything, and always empty on a client: the server's notes
  // are not the client's.
  std::any user_data{};
};

// Why a connection ended, in portable terms. Backends map their native
// codes onto these; anything unrecognized stays Unknown rather than
// leaking a backend error number into game code.
enum class DisconnectReason : std::uint8_t {
  Unknown,
  ClosedByPeer,  // the other end closed (or its app dropped us)
  Unreachable,   // timed out before or while connected
  Rejected,      // refused by the peer (e.g. server at capacity)
  LocalProblem,  // this host's network stack reported a problem
  LocalClose,    // this endpoint initiated the close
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

// What a server may know before it accepts a connection (gaps item 9).
// Transport facts only: there is no name, password, or version here,
// because the game has not spoken yet. Those are the handshake's job,
// after admission; this door exists for "not from that address", "not
// while the match is loading", and "not a fifth spectator".
struct AdmissionRequest {
  std::string remote_address; // numeric; empty in-process
  std::uint16_t remote_port = 0;
  std::uint16_t listen_port = 0;
  std::size_t connected_peers = 0;
  std::size_t max_peers = 0; // 0 means the backend has no cap
  bool in_process = false;
};

struct AdmissionDecision {
  enum class Kind { Accept, Reject, Park };

  Kind kind = Kind::Accept;
  // For Reject, words the other end may be shown. For Park, a log line
  // for the server; the client is told nothing yet, because nothing
  // has been decided.
  std::string reason;
  // Carried to the server's Connected event and kept queryable by
  // PeerId while the peer is connected. A parked connection keeps its
  // data; an accept on retry that attaches its own replaces it.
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
// A policy that throws has not accepted anybody. Catching here keeps a
// game callback from unwinding through a C network callback.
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
} // namespace detail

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

  // Pre-accept policy for a server endpoint. No policy accepts, which
  // is what every existing game does today. Park holds the connection
  // unaccepted until retry_parked_admissions() asks the policy again --
  // explicitly, because a policy re-run every poll is a callback whose
  // frequency nobody chose. A parked peer has no PeerId and receives
  // no packets; its own connect deadline may still give up.
  virtual void set_admission_policy(AdmissionPolicy policy) {
    admission_policy = std::move(policy);
  }
  [[nodiscard]] virtual std::size_t parked_admissions() const { return 0; }
  virtual void retry_parked_admissions() {}

  // Per-connection user data on a server endpoint: what admission
  // attached, or what the game attached later with
  // set_peer_user_data(). A copy, because a socket backend's map lives
  // under a lock other threads hold; put a shared_ptr in it when the
  // game wants shared mutable state. Erased when the peer disconnects,
  // which is why Connected carries it too -- a game that needs it at
  // disconnect time already has its own copy.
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
