// Firewalls, as far as loopback can spell them (gaps test limits:
// NAT and firewall behaviour). OG-12's proxy drops a fraction of
// datagrams and reliable traffic survives; this is the other end,
// where nothing survives and the question is what the game is told.
//
// Four clients against one server, concurrently, because GNS's
// timeouts are ten seconds and serialising them would make a
// forty-second test of a ten-second fact:
//
// - blocked both ways
// - blocked up only (the server never hears of it)
// - blocked down only (the server accepts a client that never learns)
// - clean, then blocked mid-connection
//
// Every client must end with a terminal Disconnected/Unreachable --
// not a hang, not a silent close, not a connection that looks open
// forever. Run through tests/run_blocked_udp_e2e.py, which owns the
// proxies and checks their stats; links like online_gns_test.cpp.
#include "../src/online/gns.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <thread>
#include <variant>
#include <vector>

using namespace afterhours::online;
using namespace std::chrono_literals;

namespace {

struct Client {
  const char *name = "";
  GnsTransport transport;
  bool connected = false;
  std::optional<DisconnectReason> ended;
  bool echoed = false;
  double ended_after = -1;
};

} // namespace

int main(int argc, char *argv[]) {
  std::uint16_t server_port = 0;
  std::vector<std::pair<std::string, std::uint16_t>> ports;
  for (int i = 1; i + 1 < argc; i += 2) {
    if (std::string(argv[i]) == "--server-port")
      server_port = static_cast<std::uint16_t>(std::atoi(argv[i + 1]));
    else
      ports.emplace_back(argv[i],
                         static_cast<std::uint16_t>(std::atoi(argv[i + 1])));
  }
  if (server_port == 0 || ports.size() != 4) {
    std::fprintf(stderr,
                 "usage: --server-port N --blocked N --up N --down N "
                 "--mid N\n");
    return 2;
  }

  GnsTransport server;
  if (!server.listen(server_port)) {
    std::fprintf(stderr, "server could not listen on %u\n", server_port);
    return 1;
  }

  std::array<Client, 4> clients;
  for (std::size_t i = 0; i < ports.size(); ++i) {
    const auto &[name, port] = ports[i];
    clients[i].name = name.c_str();
    if (!clients[i].transport.connect("127.0.0.1", port)) {
      std::fprintf(stderr, "%s could not start a connect\n", name.c_str());
      return 1;
    }
  }
  Client &mid = clients.back();

  const auto started = std::chrono::steady_clock::now();
  const auto deadline = started + 30s;
  bool mid_sent = false;
  auto all_ended = [&] {
    for (const auto &client : clients)
      if (!client.ended)
        return false;
    return true;
  };
  while (std::chrono::steady_clock::now() < deadline && !all_ended()) {
    while (auto event = server.poll()) {
      if (const auto *packet = std::get_if<Packet>(&*event))
        server.send(packet->from, packet->payload, Channel::Reliable);
    }
    for (auto &client : clients) {
      while (auto event = client.transport.poll()) {
        if (std::holds_alternative<Connected>(*event))
          client.connected = true;
        if (const auto *packet = std::get_if<Packet>(&*event))
          client.echoed = view_bytes(packet->payload) == "before the wall";
        if (const auto *gone = std::get_if<Disconnected>(&*event)) {
          client.ended = gone->reason;
          client.ended_after =
              std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                            started)
                  .count();
        }
      }
    }
    if (mid.connected && !mid_sent) {
      mid_sent = mid.transport.send(kServerPeer, bytes_from("before the wall"),
                                    Channel::Reliable);
    }
    std::this_thread::sleep_for(2ms);
  }

  int failures = 0;
  auto check = [&](bool cond, const std::string &what) {
    if (!cond) {
      ++failures;
      std::printf("  FAIL: %s\n", what.c_str());
    }
  };
  for (std::size_t i = 0; i < clients.size(); ++i) {
    const Client &client = clients[i];
    std::printf("  %s: connected=%d echoed=%d ended=%d after=%.1fs\n",
                client.name, client.connected ? 1 : 0,
                client.echoed ? 1 : 0,
                client.ended ? static_cast<int>(*client.ended) : -1,
                client.ended_after);
    check(client.ended.has_value(),
          std::string(client.name) + " got a terminal event, not a hang");
    check(client.ended == DisconnectReason::Unreachable,
          std::string(client.name) + " was told unreachable, in words a "
                                     "menu can use");
    if (i < 3)
      check(!client.connected,
            std::string(client.name) + " never reported connected");
  }
  check(mid.connected && mid.echoed,
        "the mid-connection client really played before the wall");

  std::printf("online_gns_blocked_test: %s\n",
              failures == 0 ? "every firewall shape ended unreachable"
                            : "FAILURES");
  return failures == 0 ? 0 : 1;
}
