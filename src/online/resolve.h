#pragma once

// Name to numeric addresses, through the operating system (OG-06).
//
// This is the one header in the core that includes socket headers, and
// only a socket backend's translation unit (or a game that wants to
// show what a name became) should include it. core.h and endpoint.h
// stay clean; the policy and result types live in endpoint.h so a
// public header can name them without dragging in getaddrinfo.
//
// Resolution is synchronous, because connect() is. A name the OS has
// to go and ask about can take seconds, so a game with a menu should
// resolve when the person confirms the address, not per frame, and
// should expect the error string to be worth displaying.
//
// On Windows this needs ws2_32, which a GNS game already links.

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "endpoint.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/types.h>
#endif

namespace afterhours::online {

struct ResolveResult {
  // In policy order, deduplicated. Empty exactly when error is not.
  std::vector<ResolvedAddress> addresses;
  std::string error;
  [[nodiscard]] bool ok() const { return !addresses.empty(); }
};

namespace detail {

inline bool numeric_address(const std::string &host, int family) {
  unsigned char buffer[16]{};
  return ::inet_pton(family, host.c_str(), buffer) == 1;
}

#ifdef _WIN32
inline void ensure_winsock() {
  static const bool started = [] {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  (void)started;
}
#endif

} // namespace detail

// Resolve a host (IP literal, bracketed IPv6, or DNS name) and port.
//
// Literals never touch DNS, so a LAN address still works on a machine
// whose resolver is broken, and a literal of the wrong family under an
// Only policy is an error rather than a quiet substitution.
[[nodiscard]] inline ResolveResult
resolve_host(std::string_view host_view, std::uint16_t port,
             AddressFamilyPolicy policy = AddressFamilyPolicy::PreferIPv4) {
  std::string host(host_view);
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
    host = host.substr(1, host.size() - 2);
  if (host.empty())
    return {{}, "empty host"};
  if (port == 0)
    return {{}, "port 0 is not an endpoint to connect to"};
#ifdef _WIN32
  detail::ensure_winsock();
#endif

  const bool want_v4 = policy != AddressFamilyPolicy::IPv6Only;
  const bool want_v6 = policy != AddressFamilyPolicy::IPv4Only;
  if (detail::numeric_address(host, AF_INET)) {
    if (!want_v4)
      return {{}, host + " is IPv4 and the policy is IPv6 only"};
    return {{{host, port, false}}, {}};
  }
  if (detail::numeric_address(host, AF_INET6)) {
    if (!want_v6)
      return {{}, host + " is IPv6 and the policy is IPv4 only"};
    return {{{host, port, true}}, {}};
  }

  addrinfo hints{};
  hints.ai_family = want_v4 && want_v6 ? AF_UNSPEC
                    : want_v4          ? AF_INET
                                       : AF_INET6;
  hints.ai_socktype = SOCK_DGRAM;
  hints.ai_protocol = IPPROTO_UDP;
  addrinfo *found = nullptr;
  const std::string service = std::to_string(port);
  const int status = ::getaddrinfo(host.c_str(), service.c_str(), &hints, &found);
  if (status != 0) {
#ifdef _WIN32
    return {{}, "cannot resolve '" + host + "': getaddrinfo error " +
                    std::to_string(status)};
#else
    return {{}, "cannot resolve '" + host + "': " + ::gai_strerror(status)};
#endif
  }

  std::vector<ResolvedAddress> addresses;
  for (const addrinfo *at = found; at != nullptr; at = at->ai_next) {
    char text[INET6_ADDRSTRLEN]{};
    const void *raw = nullptr;
    bool ipv6 = false;
    if (at->ai_family == AF_INET) {
      raw = &reinterpret_cast<const sockaddr_in *>(at->ai_addr)->sin_addr;
    } else if (at->ai_family == AF_INET6) {
      raw = &reinterpret_cast<const sockaddr_in6 *>(at->ai_addr)->sin6_addr;
      ipv6 = true;
    } else {
      continue;
    }
    if (::inet_ntop(at->ai_family, raw, text, sizeof(text)) == nullptr)
      continue;
    ResolvedAddress address{text, port, ipv6};
    const bool seen = std::any_of(
        addresses.begin(), addresses.end(), [&](const ResolvedAddress &other) {
          return other.address == address.address && other.ipv6 == address.ipv6;
        });
    if (!seen)
      addresses.push_back(std::move(address));
  }
  ::freeaddrinfo(found);

  if (addresses.empty())
    return {{}, "cannot resolve '" + host + "': no UDP addresses"};
  // Stable, so the OS's own ordering survives inside each family.
  const bool v6_first = policy == AddressFamilyPolicy::PreferIPv6;
  std::stable_partition(addresses.begin(), addresses.end(),
                        [&](const ResolvedAddress &address) {
                          return address.ipv6 == v6_first;
                        });
  return {std::move(addresses), {}};
}

[[nodiscard]] inline ResolveResult
resolve_endpoint(const Endpoint &endpoint,
                 AddressFamilyPolicy policy = AddressFamilyPolicy::PreferIPv4) {
  return resolve_host(endpoint.host, endpoint.port, policy);
}

} // namespace afterhours::online
