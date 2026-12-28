#pragma once

// Sequences start at 1; dropped() counts outage loss.
//
// The ack is cumulative, and saying so matters: when a receiver applies
// sequence 5 after 1, ack() is 5 and the sender retires 2-4 unapplied.
// Inputs older than the redundancy a packet affords are abandoned, not
// eventually delivered -- a press that old would arrive as history.
// apply() expects entries oldest first, which is for_send()'s order.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>
#include <vector>

namespace afterhours::online {

template <typename T> class InputHistory {
public:
  struct Entry {
    std::uint64_t seq = 0;
    T value;
  };

  explicit InputHistory(std::size_t capacity = 128)
      : capacity(std::max<std::size_t>(capacity, 1)) {}

  std::uint64_t push(T value) {
    const std::uint64_t seq = ++newest;
    entries.push_back(Entry{seq, std::move(value)});
    if (entries.size() > capacity) {
      entries.pop_front();
      ++dropped_count;
    }
    return seq;
  }

  [[nodiscard]] std::vector<Entry> for_send(std::size_t max_entries) const {
    const std::size_t count = std::min(max_entries, entries.size());
    return {entries.end() - static_cast<std::ptrdiff_t>(count), entries.end()};
  }

  // A future ack retires what exists; it is not stored as a promise.
  std::size_t note_ack(std::uint64_t seq) {
    acked = std::max(acked, std::min(seq, newest));
    return std::erase_if(entries,
                         [seq](const Entry &e) { return e.seq <= seq; });
  }
  void reset() {
    entries.clear();
    newest = 0;
    acked = 0;
    dropped_count = 0;
  }

  [[nodiscard]] std::uint64_t newest_seq() const { return newest; }
  [[nodiscard]] std::uint64_t acked_seq() const { return acked; }
  [[nodiscard]] std::size_t unacked() const { return entries.size(); }
  [[nodiscard]] std::uint64_t dropped() const { return dropped_count; }

private:
  std::deque<Entry> entries;
  std::size_t capacity;
  std::uint64_t newest = 0;
  std::uint64_t acked = 0;
  std::uint64_t dropped_count = 0;
};

class InputReceiver {
public:
  enum class Observation { New, Duplicate, Stale };

  Observation observe(std::uint64_t seq) {
    if (seq == 0 || seq < newest) {
      ++stale_count;
      return Observation::Stale;
    }
    if (seq == newest) {
      ++duplicate_count;
      return Observation::Duplicate;
    }
    if (newest != 0 && seq > newest + 1)
      gap_count += seq - newest - 1;
    newest = seq;
    ++applied_count;
    return Observation::New;
  }

  template <typename Entries, typename Apply>
  std::size_t apply(const Entries &entries, Apply &&apply_one) {
    std::size_t applied = 0;
    for (const auto &entry : entries) {
      if (observe(entry.seq) == Observation::New) {
        apply_one(entry);
        ++applied;
      }
    }
    return applied;
  }

  [[nodiscard]] std::uint64_t ack() const { return newest; }
  [[nodiscard]] std::uint64_t gaps() const { return gap_count; }
  [[nodiscard]] std::uint64_t duplicates() const { return duplicate_count; }
  [[nodiscard]] std::uint64_t stale() const { return stale_count; }
  [[nodiscard]] std::uint64_t applied() const { return applied_count; }

  void reset() { *this = InputReceiver{}; }

private:
  std::uint64_t newest = 0;
  std::uint64_t gap_count = 0;
  std::uint64_t duplicate_count = 0;
  std::uint64_t stale_count = 0;
  std::uint64_t applied_count = 0;
};

}
