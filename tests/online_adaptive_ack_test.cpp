// OG-05 residue: adaptive interpolation delay and input ack/redundancy.
//   clang++ -std=c++23 -Wall -Wextra -Wpedantic -Werror \
//     tests/online_adaptive_ack_test.cpp -o online-adaptive-ack-test
#include "../src/online/input_ack.h"
#include "../src/online/snapshot.h"

#include <chrono>
#include <cstdio>
#include <string>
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
  const auto t0 = AdaptiveInterpolationDelay::Clock::time_point{};

  // A LAN: snapshots on schedule stay at the minimum delay.
  {
    auto delay = AdaptiveInterpolationDelay::for_hz(20.0, 2, 16);
    for (std::uint64_t tick = 1; tick <= 40; ++tick)
      delay.observe(tick, t0 + std::chrono::milliseconds(50 * tick));
    std::printf("  lan: %llu ticks, jitter %lldms\n",
                (unsigned long long)delay.delay_ticks(),
                (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                    delay.jitter())
                    .count());
    check(delay.delay_ticks() == 2, "on-schedule arrivals keep the minimum");
    check(!delay.observe(40, t0 + 3s) && !delay.observe(3, t0 + 3s),
          "duplicate and stale ticks say nothing about the network");
  }

  // A missing snapshot that arrives on schedule for its tick is not jitter.
  {
    auto delay = AdaptiveInterpolationDelay::for_hz(20.0, 2, 16);
    delay.observe(1, t0 + 50ms);
    delay.observe(4, t0 + 200ms);
    delay.observe(5, t0 + 250ms);
    check(delay.delay_ticks() == 2, "tick gaps are accounted, not punished");
  }

  // Hotel wifi: alternating late and bunched arrivals raise the delay,
  // a quiet network earns it back slowly, and the clamp holds.
  {
    auto delay = AdaptiveInterpolationDelay::for_hz(20.0, 2, 16);
    auto now = t0;
    std::uint64_t tick = 0;
    delay.observe(++tick, now);
    for (int i = 0; i < 30; ++i) {
      now += (i % 2 == 0) ? 140ms : 10ms; // 50ms ticks, badly delivered
      delay.observe(++tick, now);
    }
    const std::uint64_t jittery = delay.delay_ticks();
    std::printf("  jittery: %llu ticks, jitter %lldms\n",
                (unsigned long long)jittery,
                (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                    delay.jitter())
                    .count());
    check(jittery > 2, "jitter raises the delay");
    const auto before_recovery = delay.delay();
    now += 50ms;
    delay.observe(++tick, now);
    check(delay.delay() > before_recovery - 20ms,
          "one quiet packet does not undo it");
    for (int i = 0; i < 300; ++i) {
      now += 50ms;
      delay.observe(++tick, now);
    }
    check(delay.delay_ticks() == 2, "a quiet network earns the minimum back");

    auto clamped = AdaptiveInterpolationDelay::for_hz(20.0, 2, 4);
    clamped.observe(1, t0);
    for (std::uint64_t i = 2; i < 40; ++i)
      clamped.observe(i, t0 + std::chrono::seconds(i));
    check(clamped.delay_ticks() <= 4, "the maximum is a maximum");
    clamped.reset();
    check(clamped.delay_ticks() == 2 && clamped.sample_count() == 0,
          "a new match is a new network");
  }

  // The delay is what SnapshotBuffer samples with.
  {
    SnapshotBuffer<int> buffer;
    auto delay = AdaptiveInterpolationDelay::for_hz(20.0, 2, 16);
    for (std::uint64_t tick = 1; tick <= 10; ++tick) {
      buffer.push(tick, static_cast<int>(tick * 10));
      delay.observe(tick, t0 + std::chrono::milliseconds(50 * tick));
    }
    const auto sampled = buffer.sample_delayed(
        delay.delay_ticks(), [](int a, int, float) { return a; });
    check(sampled == 80, "two ticks behind the newest on a LAN");
  }

  // A jump in a dropped packet arrives in the next one, exactly once.
  {
    struct Input {
      bool jump = false;
      int move = 0;
    };
    InputHistory<Input> sender;
    InputReceiver receiver;
    std::vector<std::uint64_t> applied;
    int jumps = 0;
    auto deliver = [&](const std::vector<InputHistory<Input>::Entry> &packet) {
      return receiver.apply(packet, [&](const auto &entry) {
        applied.push_back(entry.seq);
        jumps += entry.value.jump ? 1 : 0;
      });
    };

    sender.push(Input{false, 1});
    check(deliver(sender.for_send(8)) == 1, "first input applies");
    sender.note_ack(receiver.ack());
    check(sender.unacked() == 0, "the ack retires it");

    sender.push(Input{true, 1});  // the jump
    (void)sender.for_send(8);     // ...in a packet that is dropped
    sender.push(Input{false, 1}); // next tick
    check(deliver(sender.for_send(8)) == 2,
          "redundancy carries the dropped input in the next packet");
    check(jumps == 1 && applied == std::vector<std::uint64_t>{1, 2, 3},
          "the jump happens once, in order");
    check(deliver(sender.for_send(8)) == 0,
          "the same packet again applies nothing");
    check(receiver.duplicates() + receiver.stale() == 2,
          "and the redundancy is counted, not re-applied");
    check(sender.note_ack(receiver.ack()) == 2 && sender.unacked() == 0,
          "one ack retires the tail");
    check(sender.note_ack(999) == 0 && sender.acked_seq() == 3,
          "an ack from the future is not a promise");
  }

  // Gaps, capacity, and honest loss.
  {
    InputReceiver receiver;
    check(receiver.observe(1) == InputReceiver::Observation::New, "first");
    receiver.observe(5);
    check(receiver.gaps() == 3 && receiver.ack() == 5,
          "a hole is counted and the ack still moves");
    check(receiver.observe(5) == InputReceiver::Observation::Duplicate &&
              receiver.observe(2) == InputReceiver::Observation::Stale &&
              receiver.observe(0) == InputReceiver::Observation::Stale,
          "duplicate, stale, and zero are distinct answers");

    InputHistory<int> sender(4);
    for (int i = 0; i < 10; ++i)
      sender.push(i);
    check(sender.unacked() == 4 && sender.dropped() == 6,
          "a silent peer bounds the tail and the loss is named");
    const auto packet = sender.for_send(2);
    check(packet.size() == 2 && packet[0].seq == 9 && packet[1].seq == 10,
          "for_send is the newest tail, oldest first");
    sender.reset();
    check(sender.newest_seq() == 0 && sender.push(1) == 1,
          "reset starts sequences over");
  }

  std::printf("online_adaptive_ack_test: %d/%d checks passed\n",
              checks - failures, checks);
  return failures > 0 ? 1 : 0;
}
