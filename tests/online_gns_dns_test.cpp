// OG-06 over real UDP: connect("localhost") plays, and a name that does
// not exist says so before GNS is initialised. Links like
// online_gns_test.cpp (gns.cpp plus vendor/gns).
#include "../src/online/gns.h"

#include <chrono>
#include <cstdio>
#include <thread>
#include <variant>
#include <vector>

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

int main() {
  {
    GnsTransport lost;
    check(!lost.connect("no-such-host.afterhours.invalid", 7777),
          "a name that does not exist does not start a connect");
    std::printf("  error: %s\n", lost.last_connect_error().c_str());
    check(lost.last_connect_error().find("no-such-host") != std::string::npos,
          "and the menu can say which name");
    check(!lost.is_open(), "with nothing left open");
  }

  GnsTransport server;
  std::uint16_t port = 0;
  for (std::uint16_t candidate = 27931; candidate < 27960; ++candidate) {
    if (server.listen(candidate)) {
      port = candidate;
      break;
    }
  }
  check(port != 0, "server listens");

  GnsTransport client;
  check(client.connect("localhost", port),
        "localhost resolves and connects, not a bad address");
  check(client.last_connect_error().empty(), "with no error to show");

  bool server_saw = false;
  bool client_saw = false;
  bool packet_saw = false;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (std::chrono::steady_clock::now() < deadline && !packet_saw) {
    while (auto event = server.poll()) {
      if (std::holds_alternative<Connected>(*event))
        server_saw = true;
      if (const auto *packet = std::get_if<Packet>(&*event))
        packet_saw = view_bytes(packet->payload) == "by name";
    }
    while (auto event = client.poll()) {
      if (std::holds_alternative<Connected>(*event)) {
        client_saw = true;
        client.send(kServerPeer, bytes_from("by name"), Channel::Reliable);
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  check(server_saw && client_saw, "both ends connected by name");
  check(packet_saw, "and a packet crossed");

  std::printf("online_gns_dns_test: %d/%d checks passed\n", checks - failures,
              checks);
  return failures > 0 ? 1 : 0;
}
