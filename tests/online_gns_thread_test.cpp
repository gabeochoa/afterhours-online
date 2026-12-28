// Stress with exact counts, not TSan (GNS is uninstrumented).
#include "../src/online/gns.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <set>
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

static bool listen_eventually(GnsTransport &server, std::uint16_t port) {
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  while (std::chrono::steady_clock::now() < deadline) {
    if (server.listen(port))
      return true;
    std::this_thread::sleep_for(10ms);
  }
  return false;
}

static std::uint16_t listen_scanning(GnsTransport &transport,
                                     std::uint16_t base) {
  for (std::uint16_t port = base; port < base + 40; ++port)
    if (transport.listen(port))
      return port;
  return 0;
}

int main() {
  // Concurrent lifecycle, from the pharmasea twin of this change (#22).
  // An anchor avoids rapid GNS Kill/Init cycles, which assert inside GNS.
  {
    GnsTransport anchor;
    check(listen_scanning(anchor, 28200) != 0, "anchor listens");
    std::atomic<int> lifecycle_failures = 0;
    std::vector<std::thread> threads;
    for (int t = 0; t < 6; ++t)
      threads.emplace_back([&, t] {
        for (int round = 0; round < 8; ++round) {
          GnsTransport transport;
          if (!listen_scanning(
                  transport,
                  static_cast<std::uint16_t>(28300 + t * 50 + round)))
            lifecycle_failures++;
          (void)transport.poll();
          transport.close();
        }
      });
    for (auto &thread : threads)
      thread.join();
    check(lifecycle_failures == 0, "concurrent listen/close rounds");
  }

  std::uint16_t port = 0;
  for (std::uint16_t candidate = 28060; candidate < 28100; ++candidate) {
    GnsTransport probe;
    if (probe.listen(candidate)) {
      port = candidate;
      probe.close();
      break;
    }
  }
  check(port != 0, "found a port to race for");
  {
    GnsTransport a;
    GnsTransport b;
    std::atomic<int> wins = 0;
    std::atomic<bool> go = false;
    auto race = [&](GnsTransport &server) {
      while (!go)
        std::this_thread::yield();
      wins += server.listen(port) ? 1 : 0;
    };
    std::thread one(race, std::ref(a));
    std::thread two(race, std::ref(b));
    go = true;
    one.join();
    two.join();
    check(wins <= 1, "a port race has at most one winner");
  }

  GnsTransport server(8);
  std::atomic<int> admissions = 0;
  server.set_admission_policy([&](const AdmissionRequest &) {
    admissions++;
    (void)server.parked_admissions();
    return AdmissionDecision::accept();
  });
  check(listen_eventually(server, port), "server listens");

  std::atomic<bool> stop = false;
  std::atomic<int> echoed = 0;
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
        std::this_thread::sleep_for(1ms);
    }
  });
  std::thread questions([&] {
    while (!stop) {
      (void)server.peers();
      (void)server.is_open();
      (void)server.max_peers();
      (void)server.parked_admissions();
      (void)server.connection_stats(kFirstRemotePeer);
      std::this_thread::sleep_for(1ms);
    }
  });

  constexpr int kClients = 3;
  constexpr int kMessages = 60;
  std::vector<int> received(kClients, 0);
  std::vector<int> distinct(kClients, 0);
  std::vector<std::thread> clients;
  for (int index = 0; index < kClients; ++index) {
    clients.emplace_back([&, index] {
      GnsTransport client;
      if (!client.connect("127.0.0.1", port))
        return;
      std::set<std::string> seen;
      bool connected = false;
      int sent = 0;
      const auto deadline = std::chrono::steady_clock::now() + 15s;
      while (std::chrono::steady_clock::now() < deadline &&
             (int)seen.size() < kMessages) {
        while (auto event = client.poll()) {
          if (std::holds_alternative<Connected>(*event))
            connected = true;
          if (const auto *packet = std::get_if<Packet>(&*event)) {
            received[index]++;
            seen.emplace(view_bytes(packet->payload));
          }
        }
        if (connected && sent < kMessages) {
          const std::string payload =
              "c" + std::to_string(index) + "-" + std::to_string(sent);
          if (client.send(kServerPeer, bytes_from(payload),
                          Channel::Reliable))
            sent++;
        }
        std::this_thread::sleep_for(1ms);
      }
      distinct[index] = (int)seen.size();
      client.close();
    });
  }
  for (auto &client : clients)
    client.join();
  stop = true;
  server_thread.join();
  questions.join();

  check(admissions == kClients, "the policy ran once per connection");
  for (int index = 0; index < kClients; ++index) {
    check(received[index] == kMessages && distinct[index] == kMessages,
          "every client got every echo exactly once");
  }
  check(echoed >= kClients * kMessages, "the server thread echoed them all");
  server.close();

  std::printf("online_gns_thread_test: %d/%d checks passed\n",
              checks - failures, checks);
  return failures > 0 ? 1 : 0;
}
