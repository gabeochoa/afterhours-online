#pragma once

// Determinism is the game's promise: platform floats, unordered
// iteration, and wall-clock reads in the step break it. No consumer yet.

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
  Rollback,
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
    Tick input_delay = 2;
    Tick max_rollback = 128;
    DeterministicMode mode = DeterministicMode::Rollback;
  };

  // Refusals are named, not boolean.
  enum class Confirm {
    Stored, // for a tick not simulated yet
    PredictedRight,
    RolledBack, // history was rewritten and resimulated
    Duplicate,
    Conflict, // a different input for a confirmed tick: protocol bug
    TooOld,   // beyond max_rollback; the snapshot is gone
    UnknownPlayer,
  };

  RollbackSession(State initial, Config config, Step step, Hash hash = {})
      : config_(config), step_(std::move(step)), hash_(std::move(hash)),
        state_(initial) {
    config_.players = std::max<std::size_t>(config_.players, 1);
    config_.local_player = std::min(config_.local_player, config_.players - 1);
    config_.input_delay = std::max<Tick>(config_.input_delay, 0);
    config_.max_rollback = std::max<Tick>(config_.max_rollback, 1);
    snapshots_[0] = state_;
    for (Tick tick = 0; tick < config_.input_delay; ++tick)
      inputs_[tick][config_.local_player] = Input{};
    next_local_tick_ = config_.input_delay;
  }

  Tick submit_local(Input input) {
    const Tick tick = next_local_tick_++;
    inputs_[tick][config_.local_player] = std::move(input);
    return tick;
  }

  [[nodiscard]] std::optional<Input> local_input(Tick tick) const {
    return confirmed(config_.local_player, tick);
  }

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

  bool advance() {
    if (!confirmed(config_.local_player, tick_))
      return false;
    if (config_.mode == DeterministicMode::Lockstep) {
      for (std::size_t player = 0; player < config_.players; ++player)
        if (!confirmed(player, tick_))
          return false;
    }
    simulate(tick_);
    ++tick_;
    prune();
    return true;
  }

  [[nodiscard]] const State &state() const { return state_; }
  [[nodiscard]] Tick tick() const { return tick_; }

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

  // nullopt if unhashable, pruned, or future: never read as agreement.
  [[nodiscard]] std::optional<std::uint64_t> checksum(Tick tick) const {
    if (!hash_)
      return std::nullopt;
    if (tick == tick_)
      return hash_(state_);
    const auto it = snapshots_.find(tick);
    return it == snapshots_.end()
               ? std::nullopt
               : std::optional<std::uint64_t>{hash_(it->second)};
  }

  [[nodiscard]] std::optional<bool>
  verify_checksum(Tick tick, std::uint64_t theirs) const {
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

  // Prediction repeats a player's last confirmed input.
  [[nodiscard]] std::vector<Input> inputs_for(Tick tick) const {
    std::vector<Input> out(config_.players);
    for (std::size_t player = 0; player < config_.players; ++player) {
      if (const auto input = confirmed(player, tick)) {
        out[player] = *input;
        continue;
      }
      for (Tick back = tick - 1;
           back >= std::max<Tick>(0, tick_ - config_.max_rollback); --back)
        if (const auto input = confirmed(player, back)) {
          out[player] = *input;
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
    for (Tick at = tick; at < target; ++at, ++resimulated_)
      simulate(at);
  }

  void simulate(Tick tick) {
    snapshots_[tick] = state_;
    used_inputs_[tick] = inputs_for(tick);
    step_(state_, used_inputs_[tick], tick);
  }

  void prune() {
    const Tick oldest = tick_ - config_.max_rollback;
    if (oldest <= 0)
      return;
    snapshots_.erase(snapshots_.begin(), snapshots_.lower_bound(oldest));
    used_inputs_.erase(used_inputs_.begin(), used_inputs_.lower_bound(oldest));
    inputs_.erase(inputs_.begin(), inputs_.lower_bound(oldest));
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
