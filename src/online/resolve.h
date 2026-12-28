#pragma once

// Synchronous; Windows needs ws2_32; literals never touch DNS.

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

}

[[nodiscard]] inline ResolveResult
resolve_host(std::string_view host_view, std::uint16_t port,
             AddressFamilyPolicy policy = AddressFamilyPolicy::PreferIPv4) {
  std::string host(host_view);
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
    host = host.substr(1, host.size() - 2);
  if (host.empty())
    return {{}, "empty host"};
  if (host.find('\0') != std::string::npos)
    return {{}, "host contains a NUL"};
  if (host.find('%') != std::string::npos)
    return {{}, "IPv6 zone ids are not supported: " + host};
  if (port == 0)
    return {{}, "port 0 is not an endpoint to connect to"};
#ifdef _WIN32
  detail::ensure_winsock();
#endif

  const bool want_v4 = policy != AddressFamilyPolicy::IPv6Only;
  const bool want_v6 = policy != AddressFamilyPolicy::IPv4Only;
  for (const int family : {AF_INET, AF_INET6}) {
    if (!detail::numeric_address(host, family))
      continue;
    const bool ipv6 = family == AF_INET6;
    if (ipv6 ? !want_v6 : !want_v4)
      return {{},
              host + (ipv6 ? " is IPv6 and the policy is IPv4 only"
                           : " is IPv4 and the policy is IPv6 only")};
    return {{{host, port, ipv6}}, {}};
  }

  addrinfo hints{};
  hints.ai_family = want_v4 && want_v6 ? AF_UNSPEC
                    : want_v4          ? AF_INET
                                       : AF_INET6;
  hints.ai_socktype = SOCK_DGRAM;
  hints.ai_protocol = IPPROTO_UDP;
  addrinfo *found = nullptr;
  const std::string service = std::to_string(port);
  const int status =
      ::getaddrinfo(host.c_str(), service.c_str(), &hints, &found);
  if (status != 0) {
#ifdef _WIN32
    return {{},
            "cannot resolve '" + host + "': getaddrinfo error " +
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
    if (at->ai_addr == nullptr) {
      continue;
    } else if (at->ai_family == AF_INET) {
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
    if (!std::ranges::contains(addresses, address))
      addresses.push_back(std::move(address));
  }
  ::freeaddrinfo(found);

  if (addresses.empty())
    return {{}, "cannot resolve '" + host + "': no UDP addresses"};
  std::ranges::stable_partition(addresses, [&](const ResolvedAddress &a) {
    return a.ipv6 == (policy == AddressFamilyPolicy::PreferIPv6);
  });
  return {std::move(addresses), {}};
}

}
