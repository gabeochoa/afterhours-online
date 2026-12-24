// OG-16: a second listen on a held port is the library's refusal, on
// every platform. Links like online_gns_test.cpp.
//
// On POSIX the OS would refuse anyway, so this test cannot tell the
// registry from the kernel there; what it pins is the contract and the
// release paths. Windows is where the registry is the only thing
// between a game and two servers on one port.
#include "../src/online/gns.h"

#include <chrono>
#include <cstdio>
#include <thread>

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

static std::uint16_t listen_somewhere(GnsTransport &server,
                                      std::uint16_t first) {
  for (std::uint16_t port = first; port < first + 40; ++port) {
    if (server.listen(port))
      return port;
  }
  return 0;
}

// GNS closes a listen socket on its socket thread, so the OS port can
// outlive close() by a few milliseconds. The registry is released
// synchronously; this waits for the kernel, with a deadline.
static bool listen_eventually(GnsTransport &server, std::uint16_t port) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < deadline) {
    if (server.listen(port))
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

int main() {
  GnsTransport first;
  const std::uint16_t port = listen_somewhere(first, 28010);
  check(port != 0, "first server listens");

  GnsTransport second;
  check(!second.listen(port), "second listen on the held port is refused");
  check(!second.is_open(), "and leaves the endpoint closed");
  check(second.listen(static_cast<std::uint16_t>(port + 1)) ||
            listen_somewhere(second, static_cast<std::uint16_t>(port + 2)) != 0,
        "another port is still available to it");

  GnsTransport third;
  check(!third.listen(port), "a third endpoint is refused too");

  first.close();
  check(listen_eventually(third, port), "closing releases the port for somebody else");
  check(third.is_server() && third.local_peer_id() == kServerPeer,
        "who is a real server, not a registry entry");

  // Same endpoint, close and reopen: the matrix scenario, at this layer.
  third.close();
  check(listen_eventually(third, port), "and the same endpoint can reopen it");
  third.close();
  second.close();

  GnsTransport zero_peers(0);
  check(!zero_peers.listen(port), "a zero capacity still refuses first");
  GnsTransport after;
  check(listen_eventually(after, port),
        "a refused listen does not leave the port reserved");

  std::printf("online_gns_bound_port_test: %d/%d checks passed\n",
              checks - failures, checks);
  return failures > 0 ? 1 : 0;
}
