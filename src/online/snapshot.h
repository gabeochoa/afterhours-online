#pragma once

// Snapshot interpolation buffer and wall-clock send pacing (OG-05 /
// gaps item 6, Pumpkin Q, Pharmasea G-P2).
//
// Both snapshot games hand-rolled the same two pieces: a bounded deque
// of authoritative snapshots sampled a fixed delay behind the newest,
// and steady_clock pacing for input/snapshot/probe sends (wall clock,
// not game dt: a fixed-dt or headless loop can spin far faster than
// real time and would otherwise flood the connection). These headers
// own only the timing and buffer bookkeeping. Snapshot schemas, which
// fields lerp, prediction, reconciliation thresholds, and authority
// stay in the game.
//
// Sampling policy, spelled out because games must not rediscover it:
// - No extrapolation. A target past the newest snapshot returns the
//   newest; a target before the oldest returns the oldest.
// - Pruning happens on sample: entries older than the bracketing pair
//   for the sampled target are dropped, so the buffer stays small
//   without a separate housekeeping call.
// - Stale (tick older than the newest) and duplicate (tick equal to
//   the newest) pushes are rejected and counted, not silently stored.

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <deque>
#include <optional>
#include <utility>

namespace afterhours::online {

// Paces a recurring send at a fixed wall-clock period. The clock is
// injectable: pass explicit time points in tests, omit them in games.
class RateGate {
public:
  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;

  explicit RateGate(std::chrono::nanoseconds period) : interval(period) {}

  // True (and records the send) at most once per period. The first
  // call after construction or reset() always succeeds, matching the
  // games' zero-initialized last-send timestamps.
  [[nodiscard]] bool try_take(TimePoint now) {
    if (has_last && now - last < interval)
      return false;
    last = now;
    has_last = true;
    return true;
  }
  [[nodiscard]] bool try_take() { return try_take(Clock::now()); }

  // Forget the last send; the next try_take succeeds immediately.
  void reset() { has_last = false; }

  void set_period(std::chrono::nanoseconds period) { interval = period; }
  [[nodiscard]] std::chrono::nanoseconds period() const { return interval; }

  // Time until the next allowed send (zero when one is due now).
  [[nodiscard]] std::chrono::nanoseconds remaining(TimePoint now) const {
    if (!has_last)
      return std::chrono::nanoseconds{0};
    const auto elapsed = now - last;
    return elapsed >= interval ? std::chrono::nanoseconds{0}
                              : interval - elapsed;
  }

private:
  std::chrono::nanoseconds interval;
  TimePoint last{};
  bool has_last = false;
};

// Convenience constructors for the rates games actually spell.
[[nodiscard]] inline RateGate gate_for_hz(double hz) {
  const auto period = hz > 0.0
                          ? std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::duration<double>(1.0 / hz))
                          : std::chrono::nanoseconds{0};
  return RateGate{period};
}

// Bounded buffer of authoritative snapshots, keyed by tick.
//
// T is the game's snapshot value type. Interpolation is the game's:
// pass a callable `T(const T& a, const T& b, float t)` that lerps the
// fields the game interpolates and takes the rest from `b` (the newer
// snapshot), exactly as Pumpkin Beachball's sampler does today.
template <typename T> class SnapshotBuffer {
public:
  struct Entry {
    std::uint64_t tick = 0;
    T value;
  };

  explicit SnapshotBuffer(std::size_t capacity = 32) : capacity(capacity) {}

  // Store a snapshot. Returns false (and counts the reason) for a
  // stale or duplicate tick; the buffer is left unchanged.
  bool push(std::uint64_t tick, T value) {
    if (!entries.empty()) {
      if (tick < entries.back().tick) {
        ++stale;
        return false;
      }
      if (tick == entries.back().tick) {
        ++duplicate_count;
        return false;
      }
    }
    entries.push_back(Entry{tick, std::move(value)});
    ++accepted_count;
    while (entries.size() > capacity)
      entries.pop_front();
    return true;
  }

  // Sample at an absolute tick, interpolating between the bracketing
  // snapshots. Entries before the bracketing pair are pruned.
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
    // Find the bracketing pair (buffer is tick-ordered and small).
    std::size_t i = 0;
    while (i + 1 < entries.size() && entries[i + 1].tick < target)
      ++i;
    const Entry &a = entries[i];
    const Entry &b = entries[i + 1];
    const float span =
        static_cast<float>(std::max<std::uint64_t>(b.tick - a.tick, 1));
    const float t =
        std::clamp(static_cast<float>(target - a.tick) / span, 0.f, 1.f);
    return lerp(a.value, b.value, t);
  }

  // Sample `delay_ticks` behind the newest snapshot: the fixed-delay
  // interpolation both games use (Pumpkin: six ticks at 20 Hz).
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

  // Restart interpolation around the freshest snapshot (Pumpkin's
  // serve reset: stale bracketing would smear entities across a
  // teleport). No-op when empty.
  void clear_keeping_newest() {
    if (entries.empty())
      return;
    Entry newest = std::move(entries.back());
    entries.clear();
    entries.push_back(std::move(newest));
  }

  [[nodiscard]] bool empty() const { return entries.empty(); }
  [[nodiscard]] std::size_t size() const { return entries.size(); }
  [[nodiscard]] const T *newest() const {
    return entries.empty() ? nullptr : &entries.back().value;
  }
  [[nodiscard]] const T *oldest() const {
    return entries.empty() ? nullptr : &entries.front().value;
  }
  [[nodiscard]] std::uint64_t newest_tick() const {
    return entries.empty() ? 0 : entries.back().tick;
  }

  // Push accounting, for HUDs/logs and for spotting a sender that
  // stopped stamping monotonic ticks.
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
