// Sequential matches, for as long as you are willing to wait (OG-12).
//
//   online-soak-test [--backend local|gns] [--rounds N] [--seconds S]
//                    [--messages N] [--port-base N]
//                    [--max-slope-mb-per-1000-rounds X] [--self-test]
//
// One server, match after match: clients join, every reliable message
// is echoed and counted, clients leave, the next match joins the same
// server. That is the shape a hours-long server actually has, and the
// one a 24-scenario matrix cannot see: peer ids and registries growing,
// a slot never freed, a socket per match. Defaults are a CI-sized 20
// rounds; --seconds is the nightly gate and runs matches until the
// clock says stop, however many that is.
//
// Memory is sampled as resident size and reported as a regression
// slope, not a first-versus-last difference: an allocator that grows
// once and then holds is not a leak, and one sample at each end cannot
// tell that from a slow climb. The slope is report-only unless a gate
// is asked for, because a twenty-round CI run has no honest threshold
// and a nightly's threshold belongs to the nightly.
//
// GNS is compiled in with -DONLINE_SOAK_WITH_GNS, like the e2e matrix.
#include "../src/online/local.h"
#ifdef ONLINE_SOAK_WITH_GNS
#include "../src/online/gns.h"
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#else
#include <unistd.h>
#endif

using namespace afterhours::online;
using namespace std::chrono_literals;

namespace {

struct Options {
  std::string backend = "local";
  int rounds = 20;
  double seconds = 0.0;
  int messages = 10;
  std::uint16_t port_base = 28170;
  double max_slope_mb_per_1000 = -1.0; // negative: report only
  bool self_test = false;
};

// Resident bytes, or 0 where the platform will not say. Resident rather
// than virtual: virtual grows when an allocator reserves an arena it
// may never touch, which is exactly the false leak this should not
// report.
std::size_t resident_bytes() {
#if defined(__APPLE__)
  mach_task_basic_info info{};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS)
    return 0;
  return static_cast<std::size_t>(info.resident_size);
#elif defined(_WIN32)
  PROCESS_MEMORY_COUNTERS counters{};
  if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
    return 0;
  return counters.WorkingSetSize;
#else
  if (std::FILE *f = std::fopen("/proc/self/statm", "r")) {
    long total = 0, resident = 0;
    const int read = std::fscanf(f, "%ld %ld", &total, &resident);
    std::fclose(f);
    if (read == 2 && resident > 0)
      return static_cast<std::size_t>(resident) *
             static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
  }
  return 0;
#endif
}

// Least-squares slope of y over x. Zero when the samples cannot carry
// one, which the caller must not mistake for flat -- it checks the
// sample count first when a gate was asked for.
double regression_slope(const std::vector<std::pair<double, double>> &samples) {
  if (samples.size() < 2)
    return 0.0;
  double mean_x = 0, mean_y = 0;
  for (const auto &[x, y] : samples) {
    mean_x += x;
    mean_y += y;
  }
  mean_x /= static_cast<double>(samples.size());
  mean_y /= static_cast<double>(samples.size());
  double numerator = 0, denominator = 0;
  for (const auto &[x, y] : samples) {
    numerator += (x - mean_x) * (y - mean_y);
    denominator += (x - mean_x) * (x - mean_x);
  }
  return denominator == 0.0 ? 0.0 : numerator / denominator;
}

int self_test() {
  int failures = 0;
  auto check = [&](bool cond, const char *what) {
    if (!cond) {
      ++failures;
      std::printf("  FAIL: %s\n", what);
    }
  };
  // A leak of 1 MB every 100 rounds, with allocator noise on top.
  std::vector<std::pair<double, double>> leak;
  for (int round = 0; round <= 1000; round += 50)
    leak.emplace_back(round, 50.0 + round * 0.01 + (round % 150 == 0 ? 0.4 : -0.2));
  check(std::abs(regression_slope(leak) * 1000 - 10.0) < 0.5,
        "a steady climb slopes at its rate through noise");
  // Grow once in warmup, then hold. The graded samples start after
  // warmup, so this is flat -- where a first-versus-last difference
  // over the whole run would call the arena a 20 MB leak, and a
  // regression that kept the warmup samples would still read +5.
  std::vector<std::pair<double, double>> arena;
  for (int round = 100; round <= 1000; round += 50)
    arena.emplace_back(round, 70.0);
  check(regression_slope(arena) == 0.0,
        "one warmup step is not a climb");
  check(regression_slope({{0, 50}, {1000, 50}}) == 0.0, "flat is flat");
  check(regression_slope({{0, 50}}) == 0.0, "one sample carries no slope");
  check(resident_bytes() > 0, "this platform reports a resident size");
  std::printf("soak memory self-test: %s (resident %.1f MB)\n",
              failures == 0 ? "passed" : "FAILURES",
              resident_bytes() / 1048576.0);
  return failures == 0 ? 0 : 1;
}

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
  for (int i = 1; i < argc; ++i)
    if (std::string(argv[i]) == "--self-test")
      return self_test();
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
    else if (key == "--max-slope-mb-per-1000-rounds")
      options.max_slope_mb_per_1000 = std::atof(argv[i + 1]);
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
  std::vector<std::pair<double, double>> memory_samples;
  auto sample_memory = [&] {
    if (const std::size_t resident = resident_bytes())
      memory_samples.emplace_back(round, resident / 1048576.0);
  };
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
    if (round % 10 == 0)
      sample_memory();
  }
  sample_memory();

  const double elapsed =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - started)
          .count();
  std::printf("online soak (%s): %d sequential matches, %lld reliable echoes, "
              "%lld unreliable seen, %.2fs\n",
              options.backend.c_str(), round, reliable, unreliable_seen,
              elapsed);
  if (round == 0)
    return 1;
  // Warmup is not evidence: the first matches allocate the registries,
  // buffers, and arenas every later match reuses.
  std::vector<std::pair<double, double>> graded;
  const double warmup = std::max(10.0, round * 0.1);
  for (const auto &sample : memory_samples)
    if (sample.first > warmup)
      graded.push_back(sample);
  if (graded.size() < 3)
    graded = memory_samples;
  const double slope = regression_slope(graded) * 1000.0;
  if (!memory_samples.empty())
    std::printf("  resident: %.1f MB at round %.0f, %.1f MB at round %.0f, "
                "slope %+.3f MB per 1000 rounds over %d samples\n",
                memory_samples.front().second, memory_samples.front().first,
                memory_samples.back().second, memory_samples.back().first,
                slope, (int)graded.size());
  if (options.max_slope_mb_per_1000 >= 0.0) {
    if (graded.size() < 3) {
      std::fprintf(stderr, "memory gate asked for, but %d samples cannot "
                           "carry a slope\n",
                   (int)graded.size());
      return 1;
    }
    if (slope > options.max_slope_mb_per_1000) {
      std::fprintf(stderr, "resident slope %+.3f MB per 1000 rounds exceeds "
                           "%.3f\n",
                   slope, options.max_slope_mb_per_1000);
      return 1;
    }
  }
  return 0;
}
