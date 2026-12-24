#pragma once

#include <chrono>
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

} // namespace afterhours::online
