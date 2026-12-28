#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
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

// No extrapolation.
// Lerp(a, b, t) should take non-lerped fields from b, the newer value.
template <typename T> class SnapshotBuffer {
public:
  struct Entry {
    std::uint64_t tick = 0;
    T value;
  };

  explicit SnapshotBuffer(std::size_t capacity = 32)
      : capacity(std::max<std::size_t>(capacity, 1)) {}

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

  // A query, not a cursor: sampling never drops history, so a HUD or a
  // replay can ask for an older tick after a newer one.
  template <typename Lerp>
  [[nodiscard]] std::optional<T> sample(std::uint64_t target,
                                        Lerp &&lerp) const {
    if (entries.empty())
      return std::nullopt;
    if (target <= entries.front().tick)
      return entries.front().value;
    if (target >= entries.back().tick)
      return entries.back().value;
    for (std::size_t i = 1; i < entries.size(); ++i) {
      if (entries[i].tick < target)
        continue;
      if (entries[i].tick == target)
        return entries[i].value;
      const Entry &a = entries[i - 1];
      const Entry &b = entries[i];
      return lerp(a.value, b.value,
                  static_cast<float>(target - a.tick) /
                      static_cast<float>(b.tick - a.tick));
    }
    return entries.back().value;
  }

  template <typename Lerp>
  [[nodiscard]] std::optional<T> sample_delayed(std::uint64_t delay_ticks,
                                                Lerp &&lerp) const {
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

// Tick gaps accounted; rises fast, falls slowly.
class AdaptiveInterpolationDelay {
public:
  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;

  explicit AdaptiveInterpolationDelay(double hz = 20.0,
                                      std::uint64_t min_ticks = 2,
                                      std::uint64_t max_ticks = 16)
      : period(hz > 0 ? 1.0 / hz : 0.05), min_ticks(min_ticks),
        max_ticks(std::max(min_ticks, max_ticks)),
        delay_seconds(static_cast<double>(min_ticks) * period) {}

  bool observe(std::uint64_t tick, TimePoint now) {
    if (!last) {
      last = {{tick, now}};
      return true;
    }
    if (tick <= last->first)
      return false;
    const double deviation =
        std::fabs(std::chrono::duration<double>(now - last->second).count() -
                  static_cast<double>(tick - last->first) * period);
    last = {{tick, now}};
    jitter_seconds = samples
                         ? jitter_seconds + (deviation - jitter_seconds) * 0.2
                         : deviation;
    ++samples;
    const double min = static_cast<double>(min_ticks) * period;
    const double target = std::clamp(min + 2.0 * jitter_seconds, min,
                                     static_cast<double>(max_ticks) * period);
    delay_seconds +=
        (target - delay_seconds) * (target > delay_seconds ? 0.5 : 0.05);
    if (std::fabs(target - delay_seconds) < 0.01 * period)
      delay_seconds = target; // else ceil keeps an extra tick forever
    return true;
  }
  bool observe(std::uint64_t tick) { return observe(tick, Clock::now()); }

  [[nodiscard]] std::uint64_t delay_ticks() const {
    return std::clamp(
        static_cast<std::uint64_t>(std::ceil(delay_seconds / period - 1e-9)),
        min_ticks, max_ticks);
  }
  [[nodiscard]] std::chrono::nanoseconds delay() const {
    return ns(delay_seconds);
  }
  [[nodiscard]] std::chrono::nanoseconds jitter() const {
    return ns(jitter_seconds);
  }
  [[nodiscard]] std::uint64_t sample_count() const { return samples; }
  void reset() {
    last.reset();
    jitter_seconds = 0.0;
    samples = 0;
    delay_seconds = static_cast<double>(min_ticks) * period;
  }

private:
  static std::chrono::nanoseconds ns(double seconds) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::duration<double>(seconds));
  }
  double period;
  std::uint64_t min_ticks;
  std::uint64_t max_ticks;
  double delay_seconds;
  std::optional<std::pair<std::uint64_t, TimePoint>> last;
  double jitter_seconds = 0.0;
  std::uint64_t samples = 0;
};
}
