// Pharmasea mig-M14: the listen-server shape. A server endpoint lives on
// its own thread while the main thread runs a client, a third thread sends,
// and a fourth reads stats -- over real UDP, because the race was in
// RunCallbacks dispatching every endpoint in the process.

#include "../src/online/gns.h"
#include "../src/online/online.h"

#include <atomic>
#include <chrono>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <variant>
#include <vector>

using namespace afterhours::online;

static int failures = 0;
static void expect(bool condition, const char *message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
    failures++;
  }
}

static std::uint16_t listen_scanning(GnsTransport &transport,
                                     std::uint16_t base) {
  for (std::uint16_t port = base; port < base + 40; ++port)
    if (transport.listen(port))
      return port;
  return 0;
}

int main() {
  // Process lifetime first: concurrent acquire/release, registries, and
  // listen sockets. One anchor endpoint keeps GNS initialized through the
  // rounds -- rapid Kill/Init cycles trip an assertion inside GNS itself,
  // and the zero transition is covered by closing the anchor before the
  // server below re-acquires.
  std::atomic<int> lifecycle_failures{0};
  {
    GnsTransport anchor;
    expect(listen_scanning(anchor, 28200) != 0, "anchor listens");
    std::vector<std::thread> threads;
    for (int t = 0; t < 6; ++t)
      threads.emplace_back([&, t] {
        for (int round = 0; round < 8; ++round) {
          GnsTransport transport;
          const auto base =
              static_cast<std::uint16_t>(28300 + t * 50 + round);
          if (!listen_scanning(transport, base))
            lifecycle_failures++;
          (void)transport.poll();
          transport.close();
        }
      });
    for (auto &thread : threads) thread.join();
    anchor.close();
  }
  expect(lifecycle_failures == 0, "concurrent listen/close rounds");

  GnsTransport server;
  const std::uint16_t port = listen_scanning(server, 28700);
  expect(port != 0, "server listens");
  if (!port) return 1;

  std::atomic<bool> stop{false};
  std::atomic<int> echoed{0};
  std::thread server_thread([&] {
    while (!stop) {
      bool any = false;
      while (auto event = server.poll()) {
        any = true;
        if (const auto *packet = std::get_if<Packet>(&*event)) {
          if (server.send(packet->from, packet->payload, Channel::Reliable))
            echoed++;
        }
      }
      if (!any)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });

  GnsTransport client;
  expect(client.connect("127.0.0.1", port), "client connects");
  bool connected = false;
  const auto connect_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(8);
  while (!connected && std::chrono::steady_clock::now() < connect_deadline) {
    while (auto event = client.poll())
      connected = connected || std::holds_alternative<Connected>(*event);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  expect(connected, "client connected while server thread polled");

  constexpr int kPackets = 300;
  std::atomic<int> send_failures{0};
  std::thread sender([&] {
    for (int i = 0; i < kPackets; ++i) {
      if (!client.send(kServerPeer, bytes_from("n:" + std::to_string(i)),
                       Channel::Reliable))
        send_failures++;
    }
  });
  std::atomic<bool> reading{true};
  std::thread reader([&] {
    while (reading) {
      (void)client.connection_stats(kServerPeer);
      (void)client.peers();
      (void)client.local_peer_id();
      (void)server.peers();
      (void)server.is_open();
    }
  });

  std::set<int> received;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(15);
  while (static_cast<int>(received.size()) < kPackets &&
         std::chrono::steady_clock::now() < deadline) {
    bool any = false;
    while (auto event = client.poll()) {
      any = true;
      if (const auto *packet = std::get_if<Packet>(&*event)) {
        const std::string text(view_bytes(packet->payload));
        if (text.starts_with("n:"))
          received.insert(std::stoi(text.substr(2)));
      }
    }
    if (!any)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  sender.join();
  reading = false;
  reader.join();
  std::cout << "echoed " << echoed << ", received " << received.size()
            << " of " << kPackets << '\n';
  expect(send_failures == 0, "sender thread sends all packets");
  expect(static_cast<int>(received.size()) == kPackets,
         "every reliable echo arrives exactly once");
  expect(!received.empty() && *received.begin() == 0 &&
             *received.rbegin() == kPackets - 1,
         "echo set is the whole range");

  client.close(); // another endpoint is still polling
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  stop = true;
  server_thread.join();
  server.close();

  if (failures) return 1;
  std::cout << "afterhours-online GNS threading tests passed\n";
  return 0;
}
