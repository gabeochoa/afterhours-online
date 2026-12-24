#pragma once

// Input acknowledgement and redundancy (OG-05 residue, beyond EdgeLatch).
//
// EdgeLatch keeps a press alive inside one endpoint. It cannot keep it
// alive across a dropped unreliable packet: the sender has already
// moved on to the next input, and the receiver never knew there was a
// jump. The standard answer is small and was being re-derived per game:
//
// - the sender stamps each input with a sequence, keeps the unacked
//   tail, and puts the last few in every packet;
// - the receiver applies only sequences it has not seen, in order, and
//   sends back the newest sequence it applied;
// - the sender prunes everything the ack covers.
//
// Schemas and encoding stay in the game, including how many redundant
// inputs a packet can afford. Sequences are uint64 and start at 1, so
// 0 is "nothing yet" on both sides and wraparound is not a case a match
// can reach. This is not reliability: a long enough outage still loses
// inputs, and dropped() says how many instead of pretending otherwise.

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

  // capacity bounds an unacked tail whose peer stopped answering. The
  // oldest go first: a jump from four seconds ago is history, not input.
  explicit InputHistory(std::size_t capacity = 128)
      : capacity(std::max<std::size_t>(capacity, 1)) {}

  std::uint64_t push(T value) {
    const std::uint64_t seq = ++newest;
    entries.push_back(Entry{seq, std::move(value)});
    while (entries.size() > capacity) {
      entries.pop_front();
      ++dropped_count;
    }
    return seq;
  }

  // The tail to put in this packet, oldest first so the receiver can
  // apply it in order. Fewer than asked is normal at a match start.
  [[nodiscard]] std::vector<Entry> for_send(std::size_t max_entries) const {
    const std::size_t count = std::min(max_entries, entries.size());
    return {entries.end() - static_cast<std::ptrdiff_t>(count),
            entries.end()};
  }

  // The receiver applied everything through seq. Returns how many
  // entries that retired; an ack from the future retires what exists
  // and is not stored as a promise about inputs not yet made.
  std::size_t note_ack(std::uint64_t seq) {
    std::size_t pruned = 0;
    while (!entries.empty() && entries.front().seq <= seq) {
      entries.pop_front();
      ++pruned;
    }
    acked = std::max(acked, std::min(seq, newest));
    return pruned;
  }

  void clear() { entries.clear(); }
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

  // Apply a redundant packet: only sequences not seen before reach the
  // game, in the order the sender packed them. Returns how many did.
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

  // Send this back however the protocol already talks (a field in the
  // snapshot is the usual place). 0 means nothing applied yet.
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

} // namespace afterhours::online
