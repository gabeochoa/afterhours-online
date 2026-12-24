#pragma once

// parse_endpoint validates syntax only; resolve.h resolves names in
// the backend.

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "core.h"

namespace afterhours::online {

struct Endpoint {
  std::string host; // brackets stripped
  std::uint16_t port = 0;
  bool ipv6_literal = false;
};

// Which addresses a name may become, and in what order. PreferIPv4 is
// the default because direct-IP games live on LANs where the listen
// socket, the port forward, and the address a person reads aloud are
// all IPv4; a game with real IPv6 hosting says PreferIPv6. The Only
// forms are for a caller who knows, and for tests.
enum class AddressFamilyPolicy {
  PreferIPv4,
  PreferIPv6,
  IPv4Only,
  IPv6Only,
};

struct ResolvedAddress {
  std::string address; // numeric, no brackets, no port
  std::uint16_t port = 0;
  bool ipv6 = false;
};

namespace detail {
inline std::string_view trim(std::string_view v) {
  const auto first = v.find_first_not_of(" \t");
  return first == std::string_view::npos
             ? ""
             : v.substr(first, v.find_last_not_of(" \t") - first + 1);
}
inline std::optional<std::uint16_t> parse_port(std::string_view text) {
  int port = 0;
  const auto [end, ec] =
      std::from_chars(text.data(), text.data() + text.size(), port);
  if (ec != std::errc{} || end != text.data() + text.size() || port < 1 ||
      port > 65535)
    return std::nullopt;
  return static_cast<std::uint16_t>(port);
}
inline bool host_char_ok(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
         (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_';
}
inline bool ipv6_char_ok(char c) {
  return (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') ||
         (c >= '0' && c <= '9') || c == ':' || c == '.' || c == '%';
}
} // namespace detail

// "host", "host:port", "[ipv6]", or "[ipv6]:port".
[[nodiscard]] inline std::optional<Endpoint>
parse_endpoint(std::string_view text, std::uint16_t default_port) {
  text = detail::trim(text);
  if (text.empty())
    return std::nullopt;
  Endpoint out;
  out.port = default_port;
  std::string_view host = text;
  std::optional<std::string_view> port_text;
  if (text.front() == '[') {
    const auto close = text.find(']');
    if (close == std::string_view::npos)
      return std::nullopt;
    host = text.substr(1, close - 1);
    out.ipv6_literal = true;
    const auto rest = detail::trim(text.substr(close + 1));
    if (!rest.empty()) {
      if (rest.front() != ':')
        return std::nullopt;
      port_text = rest.substr(1);
    }
  } else if (const auto colon = text.rfind(':');
             colon != std::string_view::npos) {
    if (text.find(':') != colon)
      return std::nullopt; // unbracketed IPv6: reject, don't guess
    host = detail::trim(text.substr(0, colon));
    port_text = text.substr(colon + 1);
  }
  if (port_text) {
    const auto port = detail::parse_port(detail::trim(*port_text));
    if (!port)
      return std::nullopt;
    out.port = *port;
  }
  if (host.empty() ||
      !std::ranges::all_of(host, out.ipv6_literal ? detail::ipv6_char_ok
                                                  : detail::host_char_ok))
    return std::nullopt;
  out.host = std::string(host);
  return out;
}

[[nodiscard]] inline std::string format_endpoint(const Endpoint &endpoint) {
  return (endpoint.ipv6_literal ? "[" + endpoint.host + "]" : endpoint.host) +
         ":" + std::to_string(endpoint.port);
}

[[nodiscard]] inline std::string_view
connect_failure_status(DisconnectReason reason, bool hello_sent) {
  switch (reason) {
  case DisconnectReason::Rejected:
    return "Connect failed: server full";
  case DisconnectReason::Unreachable:
    return "Connect failed: server unreachable";
  case DisconnectReason::LocalProblem:
    return "Connect failed: local network problem";
  case DisconnectReason::ClosedByPeer:
    return hello_sent ? "Connect failed: server closed connection"
                      : "Connect failed: server unreachable";
  case DisconnectReason::LocalClose:
    return "Connect failed: connection closed";
  case DisconnectReason::Unknown:
    return "Connect failed";
  }
  return "Connect failed";
}

class ConnectAttempt {
public:
  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;
  static constexpr std::chrono::seconds DEFAULT_DEADLINE{12};

  explicit ConnectAttempt(std::chrono::nanoseconds deadline = DEFAULT_DEADLINE)
      : deadline(deadline) {}

  void begin(TimePoint now) {
    in_progress = true;
    hello_dispatched = welcome_received = false;
    started = now;
  }
  void reset() { in_progress = hello_dispatched = welcome_received = false; }
  void note_hello_sent() { hello_dispatched = true; }
  void note_welcomed() { welcome_received = true; }
  [[nodiscard]] bool active() const { return in_progress; }
  [[nodiscard]] bool hello_sent() const { return hello_dispatched; }
  [[nodiscard]] bool welcomed() const { return welcome_received; }

  // nullopt once welcomed: that disconnect is mid-session, not a failure.
  [[nodiscard]] std::optional<std::string_view>
  note_disconnected(DisconnectReason reason) {
    if (!in_progress || welcome_received)
      return std::nullopt;
    in_progress = false;
    return connect_failure_status(reason, hello_dispatched);
  }

  [[nodiscard]] std::optional<std::string_view> poll(TimePoint now) {
    if (!in_progress || welcome_received || now - started < deadline)
      return std::nullopt;
    in_progress = false;
    return hello_dispatched ? "Connect failed: no welcome from server"
                            : "Connect failed: server unreachable";
  }

private:
  std::chrono::nanoseconds deadline;
  TimePoint started{};
  bool in_progress = false;
  bool hello_dispatched = false;
  bool welcome_received = false;
};

// RTT is 75/25 smoothed; the first Pong for a sequence wins.
class RttTracker {
public:
  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;
  static constexpr std::chrono::seconds DEFAULT_STALE_AFTER{4};

  void note_ping(PeerId peer, std::uint32_t seq, TimePoint now) {
    auto &outstanding = peers[peer].pending;
    outstanding[seq] = now;
    while (outstanding.size() > 8)
      outstanding.erase(outstanding.begin());
  }

  [[nodiscard]] std::optional<float> note_pong(PeerId peer, std::uint32_t seq,
                                               TimePoint now) {
    const auto pit = peers.find(peer);
    if (pit == peers.end())
      return std::nullopt;
    PeerState &state = pit->second;
    const auto sit = state.pending.find(seq);
    if (sit == state.pending.end())
      return std::nullopt;
    const float sample =
        std::chrono::duration<float, std::milli>(now - sit->second).count();
    state.pending.erase(sit);
    state.rtt_ms =
        state.rtt_ms <= 0.f ? sample : 0.75f * state.rtt_ms + 0.25f * sample;
    state.last_sample = now;
    return sample;
  }

  [[nodiscard]] std::optional<float>
  rtt_ms(PeerId peer, TimePoint now,
         std::chrono::nanoseconds stale_after = DEFAULT_STALE_AFTER) const {
    const auto it = peers.find(peer);
    if (it == peers.end() || !it->second.last_sample ||
        now - *it->second.last_sample > stale_after)
      return std::nullopt;
    return it->second.rtt_ms;
  }

  void forget_peer(PeerId peer) { peers.erase(peer); }
  void clear() { peers.clear(); }

private:
  struct PeerState {
    std::map<std::uint32_t, TimePoint> pending;
    float rtt_ms = 0.f;
    std::optional<TimePoint> last_sample;
  };
  std::map<PeerId, PeerState> peers;
};

// A press stays latched until a tick consumes it.
class EdgeLatch {
public:
  void latch(bool pressed) { latched = latched || pressed; }
  [[nodiscard]] bool peek() const { return latched; }
  [[nodiscard]] bool consume() { return std::exchange(latched, false); }

private:
  bool latched = false;
};

} // namespace afterhours::online
