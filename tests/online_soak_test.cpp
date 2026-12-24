// Sequential matches, for as long as you are willing to wait (OG-12).
//
//   online-soak-test [--backend local|gns] [--rounds N] [--seconds S]
//                    [--messages N] [--port-base N]
//
// One server, match after match: clients join, every reliable message
// is echoed and counted, clients leave, the next match joins the same
// server. That is the shape a hours-long server actually has, and the
// one a 24-scenario matrix cannot see: peer ids and registries growing,
// a slot never freed, a socket per match. Defaults are a CI-sized 20
// rounds; --seconds is the nightly gate and runs matches until the
// clock says stop, however many that is.
//
// GNS is compiled in with -DONLINE_SOAK_WITH_GNS, like the e2e matrix.
#include "../src/online/local.h"
#ifdef ONLINE_SOAK_WITH_GNS
#include "../src/online/gns.h"
#endif

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <variant>
#include <vector>

using namespace afterhours::online;
using namespace std::chrono_literals;

namespace {

struct Options {
  std::string backend = "local";
  int rounds = 20;
  double seconds = 0.0;
  int messages = 10;
  std::uint16_t port_base = 28170;
};

bool pump_until(const std::vector<Transport *> &transports,
                const std::function<bool()> &done,
                const std::function<void(Transport &, const Event &)> &on_event,
                std::chrono::milliseconds timeout = 10000ms) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    bool any = false;
    for (Transport *transport : transports) {
      while (auto event = transport->poll()) {
        any = true;
        on_event(*transport, *event);
      }
    }
    if (done())
      return true;
    if (!any)
      std::this_thread::sleep_for(1ms);
  }
  return done();
}

} // namespace

int main(int argc, char *argv[]) {
  Options options;
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string key = argv[i];
    if (key == "--backend")
      options.backend = argv[i + 1];
    else if (key == "--rounds")
      options.rounds = std::atoi(argv[i + 1]);
    else if (key == "--seconds")
      options.seconds = std::atof(argv[i + 1]);
    else if (key == "--messages")
      options.messages = std::atoi(argv[i + 1]);
    else if (key == "--port-base")
      options.port_base = static_cast<std::uint16_t>(std::atoi(argv[i + 1]));
    else {
      std::fprintf(stderr, "unknown option %s\n", key.c_str());
      return 2;
    }
  }
#ifndef ONLINE_SOAK_WITH_GNS
  if (options.backend == "gns") {
    std::fprintf(stderr, "gns is not compiled into this binary\n");
    return 2;
  }
#endif

  auto hub = std::make_shared<LocalHub>();
  auto make = [&]() -> std::unique_ptr<Transport> {
#ifdef ONLINE_SOAK_WITH_GNS
    if (options.backend == "gns")
      return std::make_unique<GnsTransport>();
#endif
    return std::make_unique<LocalTransport>(hub);
  };

  auto server = make();
  std::uint16_t port = 7777;
  if (options.backend == "gns") {
    port = 0;
    for (std::uint16_t candidate = options.port_base;
         candidate < options.port_base + 60; ++candidate) {
      if (server->listen(candidate)) {
        port = candidate;
        break;
      }
    }
  } else if (!server->listen(port)) {
    port = 0;
  }
  if (port == 0) {
    std::fprintf(stderr, "server could not listen\n");
    return 1;
  }

  const auto started = std::chrono::steady_clock::now();
  long long reliable = 0;
  long long unreliable_seen = 0;
  int round = 0;
  while (true) {
    if (options.seconds > 0.0) {
      if (std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                         started)
                  .count() >= options.seconds &&
          round > 0)
        break;
    } else if (round >= options.rounds) {
      break;
    }
    ++round;

    std::vector<std::unique_ptr<Transport>> clients;
    for (int i = 0; i < 2; ++i) {
      clients.push_back(make());
      if (!clients.back()->connect("127.0.0.1", port)) {
        std::fprintf(stderr, "round %d: client %d could not connect\n", round,
                     i);
        return 1;
      }
    }
    std::vector<Transport *> all{server.get()};
    for (auto &client : clients)
      all.push_back(client.get());

    int connected = 0;
    if (!pump_until(
            all, [&] { return connected >= 2; },
            [&](Transport &transport, const Event &event) {
              if (&transport != server.get() &&
                  std::holds_alternative<Connected>(event))
                connected++;
            })) {
      std::fprintf(stderr, "round %d: clients did not connect\n", round);
      return 1;
    }

    std::set<std::string> echoed;
    for (int i = 0; i < 2; ++i) {
      for (int m = 0; m < options.messages; ++m) {
        const std::string payload = "r" + std::to_string(round) + "-c" +
                                    std::to_string(i) + "-" +
                                    std::to_string(m);
        clients[i]->send(kServerPeer, bytes_from(payload), Channel::Reliable);
        clients[i]->send(kServerPeer, bytes_from("u" + payload),
                         Channel::Unreliable);
      }
    }
    const int wanted = 2 * options.messages;
    if (!pump_until(
            all, [&] { return (int)echoed.size() >= wanted; },
            [&](Transport &transport, const Event &event) {
              const auto *packet = std::get_if<Packet>(&event);
              if (!packet)
                return;
              if (&transport == server.get()) {
                if (view_bytes(packet->payload).starts_with("u"))
                  unreliable_seen++;
                else
                  server->send(packet->from, packet->payload,
                               Channel::Reliable);
              } else {
                echoed.emplace(view_bytes(packet->payload));
              }
            })) {
      std::fprintf(stderr, "round %d: %d/%d reliable echoes\n", round,
                   (int)echoed.size(), wanted);
      return 1;
    }
    reliable += wanted;

    for (auto &client : clients)
      client->close();
    // Let the server see them leave, so the next match is a new match
    // and not two more peers in the old one.
    int left = 0;
    (void)pump_until(
        {server.get()}, [&] { return left >= 2; },
        [&](Transport &, const Event &event) {
          if (std::holds_alternative<Disconnected>(event))
            left++;
        },
        3000ms);
  }

  const double elapsed =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - started)
          .count();
  std::printf("online soak (%s): %d sequential matches, %lld reliable echoes, "
              "%lld unreliable seen, %.2fs\n",
              options.backend.c_str(), round, reliable, unreliable_seen,
              elapsed);
  return round > 0 ? 0 : 1;
}
