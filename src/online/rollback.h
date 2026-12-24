#pragma once

// Rollback and lockstep over a deterministic simulation (gaps future
// scope). The demonstrated model in this library is authoritative
// snapshots; this is the other model, for a game whose simulation is
// a pure function of state and inputs and would rather predict than
// interpolate.
//
// The library owns the bookkeeping every rollback implementation
// re-derives: input delay, per-tick snapshots, prediction by repeating
// a player's last confirmed input, resimulation when a confirmation
// disagrees with what was predicted, a bound on how far back that can
// go, and checksums so a desync is a number instead of two players
// describing different matches. The game owns the simulation, the
// input schema, and the wire -- input_ack.h is how inputs survive a
// dropped packet, and this header neither sends nor encodes anything.
//
// Deterministic is the game's promise, and it is a real one: same
// state and inputs, same next state, on every machine. Floats that
// differ by platform, unordered iteration, and wall-clock reads inside
// the step all break it, and the checksum is how a game finds out.
//
// No consumer has adopted this. It is proven against a toy integer
// simulation and a ground truth, which proves the bookkeeping and
// nothing about a real game's determinism.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace afterhours::online {

enum class DeterministicMode {
  // Simulate a tick whose remote inputs have not arrived, predicting
  // them, and resimulate when the truth disagrees.
  Rollback,
  // Never simulate a tick until every input for it is confirmed. No
  // prediction, no resimulation, and a stall where rollback would
  // have guessed: the right trade for a slow game on a good network.
  Lockstep,
};

template <typename State, typename Input> class RollbackSession {
public:
  using Tick = std::int64_t;
  using Step = std::function<void(State &, const std::vector<Input> &, Tick)>;
  using Hash = std::function<std::uint64_t(const State &)>;

  struct Config {
    std::size_t players = 2;
    std::size_t local_player = 0;
    // Ticks between a local input being made and taking effect. Delay
    // is what buys remote inputs time to arrive before they are
    // needed; too little predicts constantly, too much feels like
    // the controls are in another room.
    Tick input_delay = 2;
    // How far back a confirmation may rewrite history. Snapshots
    // older than this are dropped, and a confirmation for one is
    // refused by name rather than silently ignored.
    Tick max_rollback = 128;
    DeterministicMode mode = DeterministicMode::Rollback;
  };

  enum class Confirm {
    Stored,        // for a tick not simulated yet
    PredictedRight,
    RolledBack,    // history was rewritten and resimulated
    Duplicate,
    Conflict,      // a different input for a confirmed tick: protocol bug
    TooOld,        // beyond max_rollback; the snapshot is gone
    UnknownPlayer,
  };

  RollbackSession(State initial, Config config, Step step, Hash hash = {})
      : config_(config), step_(std::move(step)), hash_(std::move(hash)),
        state_(initial) {
    config_.players = std::max<std::size_t>(config_.players, 1);
    config_.local_player =
        std::min(config_.local_player, config_.players - 1);
    config_.input_delay = std::max<Tick>(config_.input_delay, 0);
    config_.max_rollback = std::max<Tick>(config_.max_rollback, 1);
    snapshots_[0] = state_;
    // The delay window has to contain something: ticks before the
    // first real local input are confirmed default inputs, on every
    // peer, or the peers would predict them differently.
    for (Tick tick = 0; tick < config_.input_delay; ++tick)
      inputs_[tick][config_.local_player] = Input{};
    next_local_tick_ = config_.input_delay;
  }

  // Make a local input. Returns the tick it takes effect, which is
  // what the game sends beside it.
  Tick submit_local(Input input) {
    const Tick tick = next_local_tick_++;
    inputs_[tick][config_.local_player] = std::move(input);
    return tick;
  }

  [[nodiscard]] std::optional<Input> local_input(Tick tick) const {
    const auto it = inputs_.find(tick);
    if (it == inputs_.end())
      return std::nullopt;
    const auto player = it->second.find(config_.local_player);
    return player == it->second.end() ? std::nullopt
                                      : std::optional<Input>{player->second};
  }

  // A remote input arrived. This is where rollback happens, in the
  // call that learned the truth, so the state a game reads after it
  // is never the predicted one it just disproved.
  Confirm confirm_remote(std::size_t player, Tick tick, Input input) {
    if (player >= config_.players || player == config_.local_player)
      return Confirm::UnknownPlayer;
    if (const auto existing = confirmed(player, tick)) {
      if (*existing == input)
        return Confirm::Duplicate;
      ++conflicts_;
      return Confirm::Conflict;
    }
    if (tick < tick_ && !snapshots_.contains(tick)) {
      ++too_old_;
      return Confirm::TooOld;
    }
    inputs_[tick][player] = input;
    if (tick >= tick_)
      return Confirm::Stored;
    const auto used = used_inputs_.find(tick);
    if (used != used_inputs_.end() && used->second[player] == input)
      return Confirm::PredictedRight;
    resimulate_from(tick);
    return Confirm::RolledBack;
  }

  // Simulate one tick if the mode allows it. False means stalled:
  // lockstep waiting for an input, or no local input submitted for
  // this tick yet. A game calls this once a frame and renders
  // whatever state it has.
  bool advance() {
    if (!confirmed(config_.local_player, tick_))
      return false;
    if (config_.mode == DeterministicMode::Lockstep) {
      for (std::size_t player = 0; player < config_.players; ++player)
        if (!confirmed(player, tick_))
          return false;
    }
    snapshots_[tick_] = state_;
    std::vector<Input> inputs = inputs_for(tick_);
    used_inputs_[tick_] = inputs;
    step_(state_, inputs, tick_);
    ++tick_;
    prune();
    return true;
  }

  [[nodiscard]] const State &state() const { return state_; }
  [[nodiscard]] Tick tick() const { return tick_; }
  [[nodiscard]] const Config &config() const { return config_; }

  // The newest tick every player has confirmed, or -1. Below this,
  // history cannot change; above it, some of it is a guess.
  [[nodiscard]] Tick confirmed_tick() const {
    Tick out = -1;
    for (Tick tick = std::max<Tick>(0, tick_ - config_.max_rollback);
         tick < tick_; ++tick) {
      bool all = true;
      for (std::size_t player = 0; player < config_.players; ++player)
        all = all && confirmed(player, tick).has_value();
      if (!all)
        break;
      out = tick;
    }
    return out;
  }

  // Checksum of the state before `tick`, or of the current state when
  // tick is now. Nullopt when there is no hash, or the snapshot was
  // pruned, or the tick has not happened: a desync check that cannot
  // run must not read as agreement.
  [[nodiscard]] std::optional<std::uint64_t> checksum(Tick tick) const {
    if (!hash_)
      return std::nullopt;
    if (tick == tick_)
      return hash_(state_);
    const auto it = snapshots_.find(tick);
    return it == snapshots_.end() ? std::nullopt
                                  : std::optional<std::uint64_t>{hash_(it->second)};
  }

  [[nodiscard]] std::optional<bool> verify_checksum(Tick tick,
                                                     std::uint64_t theirs) const {
    const auto ours = checksum(tick);
    return ours ? std::optional<bool>{*ours == theirs} : std::nullopt;
  }

  [[nodiscard]] std::size_t rollbacks() const { return rollbacks_; }
  [[nodiscard]] Tick resimulated_ticks() const { return resimulated_; }
  [[nodiscard]] Tick deepest_rollback() const { return deepest_; }
  [[nodiscard]] std::size_t conflicts() const { return conflicts_; }
  [[nodiscard]] std::size_t too_old() const { return too_old_; }

private:
  [[nodiscard]] std::optional<Input> confirmed(std::size_t player,
                                               Tick tick) const {
    const auto it = inputs_.find(tick);
    if (it == inputs_.end())
      return std::nullopt;
    const auto found = it->second.find(player);
    return found == it->second.end() ? std::nullopt
                                     : std::optional<Input>{found->second};
  }

  // Confirmed where possible, predicted where not: a player repeats
  // their last confirmed input, which is right about holding a
  // direction and wrong about every press, exactly as advertised.
  [[nodiscard]] std::vector<Input> inputs_for(Tick tick) const {
    std::vector<Input> out(config_.players);
    for (std::size_t player = 0; player < config_.players; ++player) {
      if (const auto input = confirmed(player, tick)) {
        out[player] = *input;
        continue;
      }
      for (Tick back = tick - 1; back >= 0; --back) {
        if (const auto input = confirmed(player, back)) {
          out[player] = *input;
          break;
        }
        if (!inputs_.contains(back) && back < tick_ - config_.max_rollback)
          break;
      }
    }
    return out;
  }

  void resimulate_from(Tick tick) {
    const Tick target = tick_;
    state_ = snapshots_.at(tick);
    ++rollbacks_;
    deepest_ = std::max(deepest_, target - tick);
    for (Tick at = tick; at < target; ++at) {
      snapshots_[at] = state_;
      std::vector<Input> inputs = inputs_for(at);
      used_inputs_[at] = inputs;
      step_(state_, inputs, at);
      ++resimulated_;
    }
  }

  void prune() {
    const Tick oldest = tick_ - config_.max_rollback;
    if (oldest <= 0)
      return;
    std::erase_if(snapshots_,
                  [&](const auto &entry) { return entry.first < oldest; });
    std::erase_if(used_inputs_,
                  [&](const auto &entry) { return entry.first < oldest; });
    // Inputs go too, or a long match is a map of its whole history.
    // Prediction looks back no further than the rollback window.
    std::erase_if(inputs_,
                  [&](const auto &entry) { return entry.first < oldest; });
  }

  Config config_;
  Step step_;
  Hash hash_;
  State state_;
  Tick tick_ = 0;
  Tick next_local_tick_ = 0;
  std::map<Tick, std::map<std::size_t, Input>> inputs_;
  std::map<Tick, std::vector<Input>> used_inputs_;
  std::map<Tick, State> snapshots_;
  std::size_t rollbacks_ = 0;
  Tick resimulated_ = 0;
  Tick deepest_ = 0;
  std::size_t conflicts_ = 0;
  std::size_t too_old_ = 0;
};

} // namespace afterhours::online
