#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <deque>
#include <optional>
#include <utility>

namespace afterhours::online {

// Wall clock, not game dt: a fixed-dt loop can outrun real time.
class RateGate {
public:
  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;

  explicit RateGate(std::chrono::nanoseconds period) : interval(period) {}

  [[nodiscard]] bool try_take(TimePoint now) {
    if (last && now - *last < interval)
      return false;
    last = now;
    return true;
  }
  [[nodiscard]] bool try_take() { return try_take(Clock::now()); }
  void reset() { last.reset(); }

private:
  std::chrono::nanoseconds interval;
  std::optional<TimePoint> last;
};

[[nodiscard]] inline RateGate gate_for_hz(double hz) {
  using namespace std::chrono;
  return RateGate{hz > 0
                      ? duration_cast<nanoseconds>(duration<double>(1.0 / hz))
                      : nanoseconds{0}};
}

// No extrapolation; sampling prunes entries before the bracketing pair.
// Lerp(a, b, t) should take non-lerped fields from b, the newer value.
template <typename T> class SnapshotBuffer {
public:
  struct Entry {
    std::uint64_t tick = 0;
    T value;
  };

  explicit SnapshotBuffer(std::size_t capacity = 32) : capacity(capacity) {}

  bool push(std::uint64_t tick, T value) {
    if (!entries.empty() && tick <= entries.back().tick) {
      ++(tick == entries.back().tick ? duplicate_count : stale);
      return false;
    }
    entries.push_back(Entry{tick, std::move(value)});
    ++accepted_count;
    while (entries.size() > capacity)
      entries.pop_front();
    return true;
  }

  template <typename Lerp>
  [[nodiscard]] std::optional<T> sample(std::uint64_t target, Lerp &&lerp) {
    if (entries.empty())
      return std::nullopt;
    while (entries.size() > 2 && entries[1].tick <= target)
      entries.pop_front();
    if (entries.size() == 1 || entries.front().tick >= target)
      return entries.front().value;
    if (target >= entries.back().tick)
      return entries.back().value;
    const Entry &a = entries[0]; // pruning left the bracketing pair first
    const Entry &b = entries[1];
    return lerp(a.value, b.value,
                static_cast<float>(target - a.tick) /
                    static_cast<float>(b.tick - a.tick));
  }

  template <typename Lerp>
  [[nodiscard]] std::optional<T> sample_delayed(std::uint64_t delay_ticks,
                                                Lerp &&lerp) {
    if (entries.empty())
      return std::nullopt;
    const std::uint64_t newest = entries.back().tick;
    const std::uint64_t target =
        newest > delay_ticks ? newest - delay_ticks : entries.front().tick;
    return sample(target, std::forward<Lerp>(lerp));
  }

  void clear() { entries.clear(); }

  void clear_keeping_newest() {
    if (!entries.empty())
      entries.erase(entries.begin(), entries.end() - 1);
  }

  [[nodiscard]] bool empty() const { return entries.empty(); }
  [[nodiscard]] std::size_t size() const { return entries.size(); }
  [[nodiscard]] const T *newest() const {
    return entries.empty() ? nullptr : &entries.back().value;
  }
  [[nodiscard]] std::uint64_t newest_tick() const {
    return entries.empty() ? 0 : entries.back().tick;
  }

  [[nodiscard]] std::uint64_t accepted() const { return accepted_count; }
  [[nodiscard]] std::uint64_t duplicates() const { return duplicate_count; }
  [[nodiscard]] std::uint64_t stale_dropped() const { return stale; }

private:
  std::deque<Entry> entries;
  std::size_t capacity;
  std::uint64_t accepted_count = 0;
  std::uint64_t duplicate_count = 0;
  std::uint64_t stale = 0;
};

// How far behind the newest snapshot to sample, from how snapshots
// actually arrive (OG-05 residue).
//
// A fixed delay is a bet on somebody else's network: six ticks at
// 20 Hz is 300 ms of input lag on a LAN and still underruns on a bad
// hotel connection. This measures inter-arrival deviation from the
// tick period -- accounting for tick gaps, so a missing snapshot that
// arrives on schedule for its tick is not jitter -- smooths it, and
// moves the delay toward min + multiple * jitter. It rises fast and
// falls slowly on purpose: underrunning the buffer is a visible
// freeze, while a few extra ticks for a second is not, so recovery
// should not chase the first quiet packet.
//
// Feed it every accepted snapshot, then sample_delayed(delay_ticks()).
// Prediction and reconciliation remain the game's, forever: this only
// decides where in the buffer to look.
class AdaptiveInterpolationDelay {
public:
  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;

  struct Config {
    std::chrono::nanoseconds tick_period{std::chrono::milliseconds{50}};
    std::uint64_t min_delay_ticks = 2;
    std::uint64_t max_delay_ticks = 16;
    double jitter_multiple = 2.0;
  };

  explicit AdaptiveInterpolationDelay(Config config) : config(config) {
    if (this->config.tick_period.count() <= 0)
      this->config.tick_period = std::chrono::milliseconds{50};
    this->config.max_delay_ticks = std::max(
        this->config.min_delay_ticks, this->config.max_delay_ticks);
    delay_seconds = min_seconds();
  }

  // Convenience for the rate a game actually sends at.
  static AdaptiveInterpolationDelay for_hz(double hz,
                                           std::uint64_t min_ticks = 2,
                                           std::uint64_t max_ticks = 16) {
    Config config;
    if (hz > 0.0)
      config.tick_period = std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::duration<double>(1.0 / hz));
    config.min_delay_ticks = min_ticks;
    config.max_delay_ticks = max_ticks;
    return AdaptiveInterpolationDelay(config);
  }

  // False for a stale or duplicate tick, which says nothing about the
  // network that the buffer did not already count.
  bool observe(std::uint64_t tick, TimePoint now) {
    if (!has_last) {
      has_last = true;
      last_tick = tick;
      last_arrival = now;
      return true;
    }
    if (tick <= last_tick)
      return false;
    const double expected =
        static_cast<double>(tick - last_tick) * period_seconds();
    const double actual =
        std::chrono::duration<double>(now - last_arrival).count();
    last_tick = tick;
    last_arrival = now;
    const double deviation = std::fabs(actual - expected);
    jitter_seconds = has_jitter
                         ? jitter_seconds + (deviation - jitter_seconds) * 0.2
                         : deviation;
    has_jitter = true;
    ++samples;

    const double target =
        std::clamp(min_seconds() + config.jitter_multiple * jitter_seconds,
                   min_seconds(), max_seconds());
    // Fast up, slow down. See the class comment: the two errors do
    // not cost the same.
    const double alpha = target > delay_seconds ? 0.5 : 0.05;
    delay_seconds += (target - delay_seconds) * alpha;
    // Asymptotic recovery would keep a whole extra tick forever,
    // because delay_ticks ceils. Close is arrived.
    if (std::fabs(target - delay_seconds) < 0.01 * period_seconds())
      delay_seconds = target;
    return true;
  }
  bool observe(std::uint64_t tick) { return observe(tick, Clock::now()); }

  [[nodiscard]] std::uint64_t delay_ticks() const {
    const auto ticks = static_cast<std::uint64_t>(
        std::ceil(delay_seconds / period_seconds() - 1e-9));
    return std::clamp(ticks, config.min_delay_ticks,
                      config.max_delay_ticks);
  }
  [[nodiscard]] std::chrono::nanoseconds delay() const {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::duration<double>(delay_seconds));
  }
  [[nodiscard]] std::chrono::nanoseconds jitter() const {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::duration<double>(jitter_seconds));
  }
  [[nodiscard]] std::uint64_t sample_count() const { return samples; }

  // A new match or a reconnect is a new network. Keeping the old
  // jitter would open the match at the previous hotel's delay.
  void reset() {
    has_last = false;
    has_jitter = false;
    jitter_seconds = 0.0;
    samples = 0;
    delay_seconds = min_seconds();
  }

private:
  [[nodiscard]] double period_seconds() const {
    return std::chrono::duration<double>(config.tick_period).count();
  }
  [[nodiscard]] double min_seconds() const {
    return static_cast<double>(config.min_delay_ticks) * period_seconds();
  }
  [[nodiscard]] double max_seconds() const {
    return static_cast<double>(config.max_delay_ticks) * period_seconds();
  }

  Config config;
  bool has_last = false;
  bool has_jitter = false;
  std::uint64_t last_tick = 0;
  TimePoint last_arrival{};
  double jitter_seconds = 0.0;
  double delay_seconds = 0.0;
  std::uint64_t samples = 0;
};

} // namespace afterhours::online
