// The GNS half of OG-12: a server here, a client pointed at a UDP
// fault proxy, and reliable messages that must all arrive anyway.
// Run through tests/run_udp_proxy_e2e.py, which owns the proxy and
// checks its stats; links like online_gns_test.cpp.
#include "../src/online/gns.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <thread>
#include <variant>

using namespace afterhours::online;
using namespace std::chrono_literals;

int main(int argc, char *argv[]) {
  std::uint16_t server_port = 0;
  std::uint16_t proxy_port = 0;
  int messages = 40;
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string key = argv[i];
    if (key == "--server-port")
      server_port = static_cast<std::uint16_t>(std::atoi(argv[i + 1]));
    else if (key == "--proxy-port")
      proxy_port = static_cast<std::uint16_t>(std::atoi(argv[i + 1]));
    else if (key == "--messages")
      messages = std::atoi(argv[i + 1]);
  }
  if (server_port == 0 || proxy_port == 0) {
    std::fprintf(stderr, "usage: --server-port N --proxy-port N [--messages N]\n");
    return 2;
  }

  GnsTransport server;
  if (!server.listen(server_port)) {
    std::fprintf(stderr, "server could not listen on %u\n", server_port);
    return 1;
  }
  GnsTransport client;
  if (!client.connect("127.0.0.1", proxy_port)) {
    std::fprintf(stderr, "client could not start\n");
    return 1;
  }

  std::set<std::string> echoed_back;
  bool connected = false;
  int sent = 0;
  int server_packets = 0;
  const auto deadline = std::chrono::steady_clock::now() + 30s;
  while (std::chrono::steady_clock::now() < deadline &&
         (int)echoed_back.size() < messages) {
    while (auto event = server.poll()) {
      if (const auto *packet = std::get_if<Packet>(&*event)) {
        server_packets++;
        server.send(packet->from, packet->payload, Channel::Reliable);
      }
    }
    while (auto event = client.poll()) {
      if (std::holds_alternative<Connected>(*event))
        connected = true;
      if (const auto *packet = std::get_if<Packet>(&*event))
        echoed_back.emplace(view_bytes(packet->payload));
    }
    if (connected && sent < messages) {
      if (client.send(kServerPeer,
                      bytes_from("m" + std::to_string(sent)),
                      Channel::Reliable))
        sent++;
    }
    std::this_thread::sleep_for(1ms);
  }

  std::printf("gns through proxy: connected=%d sent=%d server_packets=%d "
              "echoed=%d/%d\n",
              connected ? 1 : 0, sent, server_packets,
              (int)echoed_back.size(), messages);
  return connected && (int)echoed_back.size() == messages ? 0 : 1;
}
