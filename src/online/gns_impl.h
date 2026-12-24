#pragma once

// GNS transport implementation. Included ONLY by gns.cpp (one TU per
// game that opts into GNS), never by game code.
//
// Start with docs/gns-internals.md for the guided tour. In short:
// detail:: owns the process-wide GNS lifetime and the two registries
// that route GNS's one global status callback back to the Impl that
// owns a handle. Impl is one endpoint (server XOR client); it turns
// GNS listen/poll-group/message APIs into portable Events queued in
// `pending`, and turns portable PeerIds back into native connection
// handles on send. Read listen/connect, then poll/drain_messages,
// then on_status_changed, then close/disconnect last (ordering bugs
// live in what gets unregistered before a native close).
//
// Acquisition is not here (OG-09): the backend translation unit
// defines the two functions in networking_bootstrap.h, so this file
// names no standalone init, accessor, or utils and a future steam.cpp
// shares everything below.
//
// Model follows Pharmasea's internal GNS server/client (listen socket +
// poll group on the server, single connection on the client, status
// callback routing), with its known quirks fixed: channels are honored
// on every send path, peer ids are allocated here on the server, and
// connection events become transport Events instead of game callbacks.

// Interface headers only. steamnetworkingsockets.h is the standalone
// library's own header, and including it here would make this file
// standalone-shaped no matter who bootstrapped it. The utils header
// is for the address ParseString/ToString inlines, which resolve to
// direct calls or through SteamNetworkingUtils() by the backend
// TU's macros.
#include <steam/isteamnetworkingsockets.h>
#include <steam/isteamnetworkingutils.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <string>

#include "gns.h"
#include "networking_bootstrap.h"

namespace afterhours::online::detail {

// One lock for the whole backend (mig-M14).
//
// Not one per endpoint, deliberately. RunCallbacks() can dispatch a
// callback for any endpoint from whichever thread called it, the
// registries and refcount are process-wide, and a callback has to move
// a connection between a registry and an endpoint's maps in one
// breath. Per-endpoint locks would need a lock order across all of
// that, plus reentrancy through a C callback, to buy parallelism a
// four-to-sixteen-peer game cannot spend: GNS calls here are queue
// operations, and the socket thread is Valve's.
//
// Recursive because poll() holds it while RunCallbacks() calls back
// into an endpoint, and because a game admission policy may ask the
// transport a question on the same thread. Intentionally leaked, like
// the registries: a transport destroyed from a static destructor still
// needs it.
inline std::recursive_mutex &gns_mutex() {
  static auto *mutex = new std::recursive_mutex();
  return *mutex;
}

// Process-wide GNS state lives here, before the per-endpoint Impl below.
// Everything in detail:: assumes gns_mutex() is held; the Impl methods
// and the C callback are the doors that take it.
// One process-wide GNS lifetime, refcounted across transports so a
// loopback test can run a server and a client in the same process.
inline int &gns_refcount() {
  static int count = 0;
  return count;
}
inline ISteamNetworkingSockets *&gns_iface() {
  static ISteamNetworkingSockets *iface = nullptr;
  return iface;
}

inline bool gns_acquire() {
  if (gns_refcount()++ > 0)
    return gns_iface() != nullptr;
  gns_iface() = bootstrap_acquire();
  if (gns_iface() == nullptr) {
    gns_refcount() = 0;
    return false;
  }
  return true;
}

inline void gns_release() {
  if (--gns_refcount() <= 0) {
    gns_refcount() = 0;
    gns_iface() = nullptr;
    bootstrap_release();
  }
}
inline int gns_send_flags(Channel channel) {
  switch (channel) {
  case Channel::Reliable:
    return k_nSteamNetworkingSend_Reliable;
  case Channel::Unreliable:
    return k_nSteamNetworkingSend_Unreliable;
  case Channel::UnreliableNoDelay:
    return k_nSteamNetworkingSend_UnreliableNoDelay;
  }
  return k_nSteamNetworkingSend_Unreliable;
}

// App-range (1000-1999) end reason this backend sends when it rejects
// a connection for capacity, so the client can tell "server full"
// apart from an ordinary application close.
inline constexpr int kEndReasonCapacity = 1001;
// And for a pre-accept policy refusal, so a client can tell "not you,
// not now" from both capacity and an ordinary close.
inline constexpr int kEndReasonAdmission = 1002;

inline DisconnectReason map_end_reason(int code, bool problem_locally) {
  if (code == kEndReasonCapacity || code == kEndReasonAdmission)
    return DisconnectReason::Rejected;
  if (code == k_ESteamNetConnectionEnd_Remote_Timeout ||
      code == k_ESteamNetConnectionEnd_Misc_Timeout)
    return DisconnectReason::Unreachable;
  if (code >= k_ESteamNetConnectionEnd_App_Min &&
      code <= k_ESteamNetConnectionEnd_AppException_Max)
    return DisconnectReason::ClosedByPeer;
  if (code >= k_ESteamNetConnectionEnd_Local_Min &&
      code <= k_ESteamNetConnectionEnd_Local_Max)
    return DisconnectReason::LocalProblem;
  if (code >= k_ESteamNetConnectionEnd_Remote_Min &&
      code <= k_ESteamNetConnectionEnd_Remote_Max)
    return DisconnectReason::ClosedByPeer;
  return problem_locally ? DisconnectReason::LocalProblem
                         : DisconnectReason::Unknown;
}

struct GnsImplBase {
  virtual ~GnsImplBase() = default;
  virtual void
  on_status_changed(SteamNetConnectionStatusChangedCallback_t *info) = 0;
};

// Intentionally leaked: a transport may be destroyed from another
// TU's static destructor at process exit, after function-local statics
// here would already be gone. The maps must outlive every Impl.
inline std::map<HSteamListenSocket, GnsImplBase *> &gns_listen_registry() {
  static auto *registry = new std::map<HSteamListenSocket, GnsImplBase *>();
  return *registry;
}
inline std::map<HSteamNetConnection, GnsImplBase *> &gns_conn_registry() {
  static auto *registry = new std::map<HSteamNetConnection, GnsImplBase *>();
  return *registry;
}

// Ports this process already listens on (OG-16).
//
// Windows lets a second UDP socket bind a port another socket in the
// process already holds, so CreateListenSocketIP succeeds twice and
// which server a client reaches is the operating system's choice.
// POSIX refuses, which is why this only ever showed up as a Windows
// XFAIL. The registry makes the answer the library's on every
// platform: a second listen() on a held port is false, before GNS is
// asked. It is process-wide because the sockets are; another process
// holding the port is still the OS's refusal to give.
//
// Port 0 is not registered. The OS chooses, this backend cannot read
// the choice back, and claiming to hold "0" would refuse every other
// ephemeral listen in the process.
inline std::map<std::uint16_t, GnsImplBase *> &gns_bound_ports() {
  static auto *ports = new std::map<std::uint16_t, GnsImplBase *>();
  return *ports;
}
inline bool gns_reserve_port(std::uint16_t port, GnsImplBase *owner) {
  if (port == 0)
    return true;
  return gns_bound_ports().emplace(port, owner).second;
}
inline void gns_release_port(std::uint16_t port, GnsImplBase *owner) {
  if (port == 0)
    return;
  const auto it = gns_bound_ports().find(port);
  if (it != gns_bound_ports().end() && it->second == owner)
    gns_bound_ports().erase(it);
}

// GNS reports lifecycle through this one C callback. A known connection
// routes directly to its owner; a brand-new inbound connection has no
// PeerId or connection-registry entry yet, so it falls back to the Impl
// that owns its listen socket.
inline void
gns_status_callback(SteamNetConnectionStatusChangedCallback_t *info) {
  std::lock_guard lock(gns_mutex());
  if (auto it = gns_conn_registry().find(info->m_hConn);
      it != gns_conn_registry().end()) {
    it->second->on_status_changed(info);
    return;
  }
  const HSteamListenSocket listen = info->m_info.m_hListenSocket;
  if (listen != k_HSteamListenSocket_Invalid) {
    if (auto it = gns_listen_registry().find(listen);
        it != gns_listen_registry().end())
      it->second->on_status_changed(info);
  }
}

} // namespace afterhours::online::detail

namespace afterhours::online {

// One endpoint. Whichever of listen()/connect() succeeds fixes its role;
// the unused role's native handles stay invalid.
struct GnsTransport::Impl final : detail::GnsImplBase {
  explicit Impl(std::size_t max_peers = kDefaultMaxPeers)
      : max_peers(max_peers) {}

  std::size_t max_peers;

  ISteamNetworkingSockets *iface = nullptr;
  bool acquired = false;
  bool open = false;
  bool server = false;
  PeerId local_id = kInvalidPeer;

  HSteamListenSocket listen_sock = k_HSteamListenSocket_Invalid;
  std::uint16_t bound_port = 0;
  HSteamNetPollGroup poll_group = k_HSteamNetPollGroup_Invalid;
  HSteamNetConnection client_conn = k_HSteamNetConnection_Invalid;
  bool client_connected = false;

  // Server-only translation in both directions: inbound callbacks and
  // messages resolve a native handle to PeerId; outbound calls resolve
  // the PeerId a game supplied back to the native handle.
  std::map<HSteamNetConnection, PeerId> conn_to_peer;
  std::map<PeerId, HSteamNetConnection> peer_to_conn;
  PeerId next_peer = kFirstRemotePeer;
  std::deque<Event> pending;
  AdmissionPolicy admission_policy;
  // Unaccepted connections and the request they arrived with. They are
  // in the connection registry, so a parked peer who gives up routes
  // back here and is forgotten, but they have no PeerId and no poll
  // group: nothing can send to them and nothing they send is read.
  struct Parked {
    AdmissionRequest request;
    std::any user_data;
  };
  std::map<HSteamNetConnection, Parked> parked;
  std::map<PeerId, std::any> user_data; // by connected peer, server only

  SteamNetworkingConfigValue_t callback_opt() {
    SteamNetworkingConfigValue_t opt;
    opt.SetPtr(k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged,
               (void *)detail::gns_status_callback);
    return opt;
  }

  bool listen(std::uint16_t port) {
    std::lock_guard lock(detail::gns_mutex());
    if (open || max_peers == 0)
      return false;
    if (!detail::gns_reserve_port(port, this))
      return false;
    // Set before anything can fail, so every close() below releases it.
    bound_port = port;
    if (!detail::gns_acquire()) {
      close();
      return false;
    }
    acquired = true;
    iface = detail::gns_iface();

    SteamNetworkingIPAddr addr;
    addr.Clear();
    addr.m_port = port;
    SteamNetworkingConfigValue_t opt = callback_opt();
    listen_sock = iface->CreateListenSocketIP(addr, 1, &opt);
    if (listen_sock == k_HSteamListenSocket_Invalid) {
      close();
      return false;
    }
    poll_group = iface->CreatePollGroup();
    if (poll_group == k_HSteamNetPollGroup_Invalid) {
      close();
      return false;
    }
    detail::gns_listen_registry()[listen_sock] = this;
    server = true;
    local_id = kServerPeer;
    open = true;
    return true;
  }

  bool connect(std::string_view host, std::uint16_t port) {
    std::lock_guard lock(detail::gns_mutex());
    if (open || !detail::gns_acquire())
      return false;
    acquired = true;
    iface = detail::gns_iface();

    std::string target(host);
    target += ':';
    target += std::to_string(port);
    SteamNetworkingIPAddr addr;
    if (!addr.ParseString(target.c_str())) {
      close();
      return false;
    }
    SteamNetworkingConfigValue_t opt = callback_opt();
    client_conn = iface->ConnectByIPAddress(addr, 1, &opt);
    if (client_conn == k_HSteamNetConnection_Invalid) {
      close();
      return false;
    }
    detail::gns_conn_registry()[client_conn] = this;
    server = false;
    local_id = kInvalidPeer;
    open = true;
    return true;
  }

  void close() {
    std::lock_guard lock(detail::gns_mutex());
    if (!open && !acquired && bound_port == 0)
      return;
    detail::gns_release_port(bound_port, this);
    bound_port = 0;
    open = false;
    client_connected = false;
    if (iface != nullptr) {
      for (auto &[conn, peer] : conn_to_peer) {
        detail::gns_conn_registry().erase(conn);
        iface->CloseConnection(conn, 0, "transport closed", false);
        (void)peer;
      }
      for (auto &[conn, waiting] : parked) {
        detail::gns_conn_registry().erase(conn);
        iface->CloseConnection(conn, 0, "transport closed", false);
        (void)waiting;
      }
      if (client_conn != k_HSteamNetConnection_Invalid) {
        detail::gns_conn_registry().erase(client_conn);
        iface->CloseConnection(client_conn, 0, "transport closed", false);
        client_conn = k_HSteamNetConnection_Invalid;
      }
      if (listen_sock != k_HSteamListenSocket_Invalid) {
        detail::gns_listen_registry().erase(listen_sock);
        iface->CloseListenSocket(listen_sock);
        listen_sock = k_HSteamListenSocket_Invalid;
      }
      if (poll_group != k_HSteamNetPollGroup_Invalid) {
        iface->DestroyPollGroup(poll_group);
        poll_group = k_HSteamNetPollGroup_Invalid;
      }
    }
    conn_to_peer.clear();
    peer_to_conn.clear();
    parked.clear();
    user_data.clear();
    pending.clear();
    local_id = kInvalidPeer;
    server = false;
    iface = nullptr;
    if (acquired) {
      acquired = false;
      detail::gns_release();
    }
  }

  bool disconnect(PeerId peer) {
    std::lock_guard lock(detail::gns_mutex());
    if (!open || iface == nullptr)
      return false;
    if (!server) {
      if (peer != kServerPeer ||
          client_conn == k_HSteamNetConnection_Invalid)
        return false;
      detail::gns_conn_registry().erase(client_conn);
      iface->CloseConnection(client_conn, 0, "left", true);
      client_conn = k_HSteamNetConnection_Invalid;
      client_connected = false;
      pending.emplace_back(
          Disconnected{kServerPeer, DisconnectReason::LocalClose});
      return true;
    }
    auto it = peer_to_conn.find(peer);
    if (it == peer_to_conn.end())
      return false;
    const HSteamNetConnection conn = it->second;
    peer_to_conn.erase(it);
    conn_to_peer.erase(conn);
    user_data.erase(peer);
    detail::gns_conn_registry().erase(conn);
    iface->CloseConnection(conn, 0, "disconnected by server", true);
    pending.emplace_back(Disconnected{peer, DisconnectReason::LocalClose});
    return true;
  }

  bool send(PeerId to, std::span<const std::byte> payload, Channel channel) {
    std::lock_guard lock(detail::gns_mutex());
    if (!open || iface == nullptr)
      return false;
    HSteamNetConnection conn = k_HSteamNetConnection_Invalid;
    if (server) {
      auto it = peer_to_conn.find(to);
      if (it == peer_to_conn.end())
        return false;
      conn = it->second;
    } else {
      if (client_conn == k_HSteamNetConnection_Invalid)
        return false;
      conn = client_conn;
    }
    const EResult result = iface->SendMessageToConnection(
        conn, payload.data(), static_cast<std::uint32_t>(payload.size()),
        detail::gns_send_flags(channel), nullptr);
    return result == k_EResultOK;
  }

  bool broadcast(std::span<const std::byte> payload, Channel channel) {
    std::lock_guard lock(detail::gns_mutex());
    if (!server)
      return send(kServerPeer, payload, channel);
    bool sent = false;
    // Copy peer list first: send() does not mutate maps today, but keep
    // this robust if a future send path drops dead peers inline.
    std::vector<PeerId> targets;
    for (const auto &[peer, conn] : peer_to_conn) {
      targets.push_back(peer);
      (void)conn;
    }
    for (PeerId peer : targets)
      sent = send(peer, payload, channel) || sent;
    return sent;
  }

  std::optional<ConnectionStats> connection_stats(PeerId peer) const {
    std::lock_guard lock(detail::gns_mutex());
    if (!open || iface == nullptr)
      return std::nullopt;
    HSteamNetConnection conn = k_HSteamNetConnection_Invalid;
    if (server) {
      const auto it = peer_to_conn.find(peer);
      if (it == peer_to_conn.end())
        return std::nullopt;
      conn = it->second;
    } else {
      if (peer != kServerPeer ||
          client_conn == k_HSteamNetConnection_Invalid)
        return std::nullopt;
      conn = client_conn;
    }
    SteamNetConnectionRealTimeStatus_t raw{};
    if (iface->GetConnectionRealTimeStatus(conn, &raw, 0, nullptr) !=
        k_EResultOK)
      return std::nullopt;
    ConnectionStats stats;
    stats.ping_ms = raw.m_nPing;
    stats.quality_local = raw.m_flConnectionQualityLocal;
    stats.quality_remote = raw.m_flConnectionQualityRemote;
    stats.out_packets_per_sec = raw.m_flOutPacketsPerSec;
    stats.out_bytes_per_sec = raw.m_flOutBytesPerSec;
    stats.in_packets_per_sec = raw.m_flInPacketsPerSec;
    stats.in_bytes_per_sec = raw.m_flInBytesPerSec;
    stats.send_rate_bytes_per_sec = raw.m_nSendRateBytesPerSecond;
    stats.pending_unreliable = raw.m_cbPendingUnreliable;
    stats.pending_reliable = raw.m_cbPendingReliable;
    stats.sent_unacked_reliable = raw.m_cbSentUnackedReliable;
    stats.queue_time_us = static_cast<std::int64_t>(raw.m_usecQueueTime);
    stats.jitter_us = raw.m_usecMaxJitter;
    return stats;
  }

  // Order matters: callbacks first (lifecycle), messages second, then
  // return just the oldest queued Event. Callers loop until empty.
  std::optional<Event> poll() {
    std::lock_guard lock(detail::gns_mutex());
    if (!open || iface == nullptr)
      return std::nullopt;
    iface->RunCallbacks();
    drain_messages();
    if (pending.empty())
      return std::nullopt;
    Event event = std::move(pending.front());
    pending.pop_front();
    return event;
  }

  void drain_messages() {
    std::array<SteamNetworkingMessage_t *, 16> msgs{};
    for (int batch = 0; batch < 8; ++batch) {
      int count = 0;
      if (server) {
        if (poll_group == k_HSteamNetPollGroup_Invalid)
          return;
        count = iface->ReceiveMessagesOnPollGroup(
            poll_group, msgs.data(), static_cast<int>(msgs.size()));
      } else {
        if (client_conn == k_HSteamNetConnection_Invalid)
          return;
        count = iface->ReceiveMessagesOnConnection(
            client_conn, msgs.data(), static_cast<int>(msgs.size()));
      }
      if (count <= 0)
        return;
      for (int i = 0; i < count; ++i) {
        SteamNetworkingMessage_t *msg = msgs[static_cast<std::size_t>(i)];
        Packet packet;
        packet.channel =
            (msg->m_nFlags & k_nSteamNetworkingSend_Reliable)
                ? Channel::Reliable
                : Channel::Unreliable;
        if (server) {
          auto it = conn_to_peer.find(msg->m_conn);
          if (it == conn_to_peer.end()) {
            msg->Release();
            continue;
          }
          packet.from = it->second;
        } else {
          packet.from = kServerPeer;
        }
        const auto *begin = static_cast<const std::byte *>(msg->m_pData);
        packet.payload.assign(begin, begin + msg->m_cbSize);
        msg->Release();
        pending.emplace_back(std::move(packet));
      }
    }
  }

  bool accept_connection(HSteamNetConnection conn, std::any data = {}) {
    if (iface->AcceptConnection(conn) != k_EResultOK ||
        !iface->SetConnectionPollGroup(conn, poll_group)) {
      detail::gns_conn_registry().erase(conn);
      iface->CloseConnection(conn, 0, nullptr, false);
      return false;
    }
    const PeerId peer = next_peer++;
    conn_to_peer[conn] = peer;
    peer_to_conn[peer] = conn;
    if (data.has_value())
      user_data[peer] = std::move(data);
    detail::gns_conn_registry()[conn] = this;
    return true;
  }

  std::any peer_user_data(PeerId peer) const {
    std::lock_guard lock(detail::gns_mutex());
    if (!server)
      return {};
    const auto it = user_data.find(peer);
    return it == user_data.end() ? std::any{} : it->second;
  }

  bool set_peer_user_data(PeerId peer, std::any data) {
    std::lock_guard lock(detail::gns_mutex());
    if (!server || !open || !peer_to_conn.contains(peer))
      return false;
    if (data.has_value())
      user_data[peer] = std::move(data);
    else
      user_data.erase(peer);
    return true;
  }

  void refuse_connection(HSteamNetConnection conn, int end_reason,
                         std::string_view reason) {
    detail::gns_conn_registry().erase(conn);
    const std::string text(reason.substr(0, 127));
    iface->CloseConnection(conn, end_reason,
                           text.empty() ? "connection refused" : text.c_str(),
                           false);
  }

  // Ask the policy again about everybody parked. Explicit, never from
  // poll(): a game knows when its match finished loading, and a
  // callback re-run per frame is a frequency nobody chose.
  void retry_parked_admissions() {
    std::lock_guard lock(detail::gns_mutex());
    if (!open || !server || iface == nullptr)
      return;
    std::vector<HSteamNetConnection> waiting;
    for (const auto &[conn, held] : parked) {
      waiting.push_back(conn);
      (void)held;
    }
    for (const HSteamNetConnection conn : waiting) {
      const auto it = parked.find(conn);
      if (it == parked.end())
        continue;
      AdmissionRequest request = it->second.request;
      std::any held_data = it->second.user_data;
      request.connected_peers = conn_to_peer.size();
      AdmissionDecision decision =
          detail::evaluate_admission(admission_policy, request);
      if (decision.kind == AdmissionDecision::Kind::Park)
        continue;
      parked.erase(it);
      if (decision.kind == AdmissionDecision::Kind::Reject) {
        refuse_connection(conn, detail::kEndReasonAdmission, decision.reason);
      } else if (conn_to_peer.size() >= max_peers) {
        // The policy cannot overfill the server, however welcome
        // somebody is.
        refuse_connection(conn, detail::kEndReasonCapacity, "server full");
      } else {
        if (!decision.user_data.has_value())
          decision.user_data = held_data;
        (void)accept_connection(conn, decision.user_data);
      }
    }
  }

  // Translate one GNS lifecycle change into portable state/events. This
  // is also the only place a server allocates a new PeerId.
  void
  on_status_changed(SteamNetConnectionStatusChangedCallback_t *info) override {
    if (iface == nullptr)
      return;
    switch (info->m_info.m_eState) {
    case k_ESteamNetworkingConnectionState_Connecting: {
      if (!server)
        break;
      if (conn_to_peer.size() >= max_peers) {
        refuse_connection(info->m_hConn, detail::kEndReasonCapacity,
                          "server full");
        break;
      }
      AdmissionRequest request;
      char address[SteamNetworkingIPAddr::k_cchMaxString]{};
      info->m_info.m_addrRemote.ToString(address, sizeof(address), false);
      request.remote_address = address;
      request.remote_port = info->m_info.m_addrRemote.m_port;
      request.listen_port = bound_port;
      request.connected_peers = conn_to_peer.size();
      request.max_peers = max_peers;
      const AdmissionDecision decision =
          detail::evaluate_admission(admission_policy, request);
      if (decision.kind == AdmissionDecision::Kind::Reject) {
        refuse_connection(info->m_hConn, detail::kEndReasonAdmission,
                          decision.reason);
      } else if (decision.kind == AdmissionDecision::Kind::Park) {
        parked[info->m_hConn] = Parked{std::move(request), decision.user_data};
        detail::gns_conn_registry()[info->m_hConn] = this;
      } else {
        (void)accept_connection(info->m_hConn, decision.user_data);
      }
      break;
    }
    case k_ESteamNetworkingConnectionState_Connected: {
      if (server) {
        if (auto it = conn_to_peer.find(info->m_hConn);
            it != conn_to_peer.end()) {
          const auto data = user_data.find(it->second);
          pending.emplace_back(Connected{
              it->second, data == user_data.end() ? std::any{} : data->second});
        }
      } else {
        client_connected = true;
        pending.emplace_back(Connected{kServerPeer});
      }
      break;
    }
    case k_ESteamNetworkingConnectionState_ClosedByPeer:
    case k_ESteamNetworkingConnectionState_ProblemDetectedLocally: {
      std::fprintf(stderr, "[gns] connection ended: reason %d: %s\n",
                   info->m_info.m_eEndReason, info->m_info.m_szEndDebug);
      detail::gns_conn_registry().erase(info->m_hConn);
      parked.erase(info->m_hConn);
      const DisconnectReason reason = detail::map_end_reason(
          info->m_info.m_eEndReason,
          info->m_info.m_eState ==
              k_ESteamNetworkingConnectionState_ProblemDetectedLocally);
      if (server) {
        if (auto it = conn_to_peer.find(info->m_hConn);
            it != conn_to_peer.end()) {
          pending.emplace_back(Disconnected{it->second, reason});
          peer_to_conn.erase(it->second);
          user_data.erase(it->second);
          conn_to_peer.erase(it);
        }
      } else if (info->m_hConn == client_conn) {
        // A connection attempt can end before Connected is delivered.
        // That is still terminal for the caller; without this event it
        // has no way to distinguish failure from a slow connection.
        pending.emplace_back(Disconnected{kServerPeer, reason});
        client_connected = false;
        client_conn = k_HSteamNetConnection_Invalid;
      }
      iface->CloseConnection(info->m_hConn, 0, nullptr, false);
      break;
    }
    default:
      break;
    }
  }
};

} // namespace afterhours::online
