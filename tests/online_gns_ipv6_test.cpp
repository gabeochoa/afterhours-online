// Links like online_gns_test.cpp. Skips if ::1 cannot bind.
#include "../src/online/gns.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <thread>
#include <variant>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

using namespace afterhours::online;

static int checks = 0;
static int failures = 0;
static void check(bool cond, const char *what) {
  ++checks;
  if (!cond) {
    ++failures;
    std::printf("  FAIL: %s\n", what);
  }
}

static bool ipv6_loopback_usable() {
#ifdef _WIN32
  WSADATA data;
  if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
    return false;
  const SOCKET s = ::socket(AF_INET6, SOCK_DGRAM, 0);
  if (s == INVALID_SOCKET)
    return false;
#else
  const int s = ::socket(AF_INET6, SOCK_DGRAM, 0);
  if (s < 0)
    return false;
#endif
  sockaddr_in6 addr{};
  addr.sin6_family = AF_INET6;
  ::inet_pton(AF_INET6, "::1", &addr.sin6_addr);
  const bool ok =
      ::bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0;
#ifdef _WIN32
  ::closesocket(s);
#else
  ::close(s);
#endif
  return ok;
}

namespace {

struct Seen {
  bool connected = false;
  std::vector<std::string> packets;
};

void pump(GnsTransport &transport, Seen &seen) {
  while (auto event = transport.poll()) {
    if (std::holds_alternative<Connected>(*event))
      seen.connected = true;
    if (const auto *packet = std::get_if<Packet>(&*event))
      seen.packets.emplace_back(view_bytes(packet->payload));
  }
}

bool arrived(const Seen &seen, const char *text) {
  return std::ranges::contains(seen.packets, text);
}

template <typename Done>
bool run_until(GnsTransport &server, Seen &server_seen,
               std::vector<std::pair<GnsTransport *, Seen *>> clients,
               Done done) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(8);
  auto pump_all = [&] {
    pump(server, server_seen);
    for (auto &[transport, seen] : clients)
      pump(*transport, *seen);
  };
  while (std::chrono::steady_clock::now() < deadline && !done()) {
    pump_all();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  pump_all();
  return done();
}

} // namespace

int main() {
  if (!ipv6_loopback_usable()) {
    std::printf("online_gns_ipv6_test: SKIP, this host cannot bind ::1\n");
    return 0;
  }

  GnsTransport server;
  std::uint16_t port = 0;
  for (std::uint16_t candidate = 27961; candidate < 27990; ++candidate) {
    if (server.listen(candidate)) {
      port = candidate;
      break;
    }
  }
  check(port != 0, "server listens");
  Seen server_seen;

  GnsTransport v6;
  Seen v6_seen;
  check(v6.connect("[::1]", port), "[::1] starts a connect");
  check(v6.last_connect_error().empty(), "with no error to show");
  check(run_until(server, server_seen, {{&v6, &v6_seen}},
                  [&] { return v6_seen.connected && server_seen.connected; }),
        "both ends connected over IPv6");
  check(v6.send(kServerPeer, bytes_from("over v6"), Channel::Reliable),
        "the IPv6 client can send");
  check(run_until(server, server_seen, {{&v6, &v6_seen}},
                  [&] { return arrived(server_seen, "over v6"); }),
        "and the packet crossed");

  GnsTransport v4;
  Seen v4_seen;
  check(v4.connect("127.0.0.1", port), "127.0.0.1 starts a connect too");
  check(run_until(server, server_seen, {{&v6, &v6_seen}, {&v4, &v4_seen}},
                  [&] { return v4_seen.connected; }),
        "the IPv4 client joins the same listen socket");
  check(v4.send(kServerPeer, bytes_from("over v4"), Channel::Reliable),
        "the IPv4 client can send");
  check(server.broadcast(bytes_from("both families"), Channel::Reliable),
        "the server can broadcast");
  check(run_until(server, server_seen, {{&v6, &v6_seen}, {&v4, &v4_seen}},
                  [&] {
                    return arrived(server_seen, "over v4") &&
                           arrived(v6_seen, "both families") &&
                           arrived(v4_seen, "both families");
                  }),
        "one broadcast reaches both families");

  GnsTransport named;
  Seen named_seen;
  named.set_address_family_policy(AddressFamilyPolicy::IPv6Only);
  check(named.connect("localhost", port),
        "localhost under IPv6-only starts a connect");
  check(run_until(server, server_seen,
                  {{&v6, &v6_seen}, {&v4, &v4_seen}, {&named, &named_seen}},
                  [&] { return named_seen.connected; }),
        "and connects over the family the policy named");

  std::printf("online_gns_ipv6_test: %d/%d checks passed\n", checks - failures,
              checks);
  return failures > 0 ? 1 : 0;
}
