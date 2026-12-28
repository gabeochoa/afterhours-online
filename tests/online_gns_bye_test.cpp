// A Bye the client never polled for must still beat the disconnect.
#include "../src/online/gns.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <variant>
#include <vector>

using namespace afterhours::online;
using namespace std::chrono_literals;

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
  GnsTransport server;
  std::uint16_t port = 0;
  for (std::uint16_t candidate = 27901; candidate < 27930; ++candidate) {
    if (server.listen(candidate)) {
      port = candidate;
      break;
    }
  }
  check(port != 0, "server listens");
  GnsTransport client;
  check(client.connect("127.0.0.1", port), "client starts");

  PeerId peer = kInvalidPeer;
  bool client_connected = false;
  const auto deadline = std::chrono::steady_clock::now() + 8s;
  while (std::chrono::steady_clock::now() < deadline &&
         (peer == kInvalidPeer || !client_connected)) {
    while (auto event = server.poll())
      if (const auto *connected = std::get_if<Connected>(&*event))
        peer = connected->peer;
    while (auto event = client.poll())
      client_connected =
          client_connected || std::holds_alternative<Connected>(*event);
    std::this_thread::sleep_for(2ms);
  }
  check(peer != kInvalidPeer && client_connected, "both ends connected");

  // The client stops polling here. Everything below is already over
  // by the time it looks again, which is when the Bye used to vanish.
  check(server.send(peer, bytes_from("bye: version mismatch"),
                    Channel::Reliable),
        "the bye is sent reliably");
  check(server.disconnect(peer), "then the peer is dropped");
  std::this_thread::sleep_for(700ms);

  std::vector<std::string> order;
  const auto end = std::chrono::steady_clock::now() + 8s;
  while (std::chrono::steady_clock::now() < end &&
         (order.empty() || order.back() != "disconnected")) {
    while (auto event = client.poll()) {
      if (const auto *packet = std::get_if<Packet>(&*event))
        order.emplace_back(view_bytes(packet->payload));
      if (std::holds_alternative<Disconnected>(*event))
        order.emplace_back("disconnected");
    }
    std::this_thread::sleep_for(2ms);
  }
  check(order.size() == 2 && order[0] == "bye: version mismatch" &&
            order[1] == "disconnected",
        "the person is told why, before being told it ended");

  std::printf("online_gns_bye_test: %d/%d checks passed\n", checks - failures,
              checks);
  return failures > 0 ? 1 : 0;
}
