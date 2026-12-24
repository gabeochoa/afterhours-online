// mig-M14: the topology that asked -- a server thread polling and
// echoing while client threads send, plus a thread asking questions
// and two endpoints racing for one port. Links like online_gns_test.cpp.
//
// This is a stress test with exact counts, not a race detector: GNS
// itself is not TSan-instrumented, so a sanitizer run would mostly
// report Valve's socket thread. What it proves is that the documented
// topology runs, delivers everything once, and does not deadlock.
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

int main() {
  // One port, two threads, one server.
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
    // The probe's kernel socket may still be closing, in which case
    // nobody wins; what must never happen is two servers.
    check(wins <= 1, "a port race has at most one winner");
    std::printf("  port race winners: %d\n", wins.load());
  }

  GnsTransport server(8);
  std::atomic<int> admissions = 0;
  server.set_admission_policy([&](const AdmissionRequest &) {
    admissions++;
    // Same-thread reentrancy under the backend lock, on purpose.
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

  std::printf("  admissions %d, echoed %d, received %d/%d/%d\n",
              admissions.load(), echoed.load(), received[0], received[1],
              received[2]);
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
