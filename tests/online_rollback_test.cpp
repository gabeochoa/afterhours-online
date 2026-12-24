// Rollback and lockstep against a ground truth. The simulation is a
// toy and integer-only on purpose: this proves the bookkeeping --
// delay, prediction, resimulation, bounds, checksums -- and nothing
// about a real game's determinism, which is the game's promise.
#include "../src/online/rollback.h"

#include <cstdio>
#include <string>
#include <vector>

using namespace afterhours::online;

static int checks = 0;
static int failures = 0;
static void check(bool cond, const char *what) {
  ++checks;
  if (!cond) {
    ++failures;
    std::printf("  FAIL: %s\n", what);
  }
}

struct Input {
  int move = 0;
  bool jump = false;
  bool operator==(const Input &) const = default;
};

struct State {
  int x[2] = {0, 100};
  int velocity[2] = {0, 0};
  int score = 0;
  bool operator==(const State &) const = default;
};

static void step(State &state, const std::vector<Input> &inputs,
                 std::int64_t) {
  for (int player = 0; player < 2; ++player) {
    state.velocity[player] += inputs[player].move;
    state.velocity[player] = std::clamp(state.velocity[player], -5, 5);
    state.x[player] += state.velocity[player];
    if (inputs[player].jump)
      state.score += player == 0 ? 1 : 10;
  }
  if (state.x[0] >= state.x[1]) { // a collision both peers must agree on
    state.x[0] = state.x[1] - 1;
    state.velocity[0] = -state.velocity[0];
  }
}

static std::uint64_t hash(const State &state) {
  std::uint64_t out = 1469598103934665603ull;
  for (int value : {state.x[0], state.x[1], state.velocity[0],
                    state.velocity[1], state.score}) {
    out ^= static_cast<std::uint64_t>(static_cast<std::int64_t>(value));
    out *= 1099511628211ull;
  }
  return out;
}

using Session = RollbackSession<State, Input>;

// What a player does at a frame, before delay moves it.
static Input scripted(int player, int frame) {
  if (player == 0)
    return {(frame / 7) % 2 == 0 ? 1 : -1, frame % 23 == 5};
  return {(frame / 5) % 2 == 0 ? -1 : 1, frame % 17 == 3};
}

int main() {
  constexpr int kDelay = 2;
  constexpr int kFrames = 240;
  constexpr int kLatency = 6; // frames an input spends on the wire

  // Ground truth: every input known, no network.
  State truth;
  for (int tick = 0; tick < kFrames; ++tick) {
    std::vector<Input> inputs(2);
    for (int player = 0; player < 2; ++player)
      inputs[player] =
          tick < kDelay ? Input{} : scripted(player, tick - kDelay);
    step(truth, inputs, tick);
  }

  Session peers[2] = {
      Session(State{}, {.players = 2, .local_player = 0, .input_delay = kDelay},
              step, hash),
      Session(State{}, {.players = 2, .local_player = 1, .input_delay = kDelay},
              step, hash)};

  struct InFlight {
    int deliver_at;
    int from;
    std::int64_t tick;
    Input input;
  };
  std::vector<InFlight> wire;
  int predicted_states = 0;
  for (int frame = 0; frame < kFrames; ++frame) {
    for (int player = 0; player < 2; ++player) {
      const Input input = scripted(player, frame);
      const auto tick = peers[player].submit_local(input);
      wire.push_back({frame + kLatency, player, tick, input});
    }
    for (const auto &message : wire)
      if (message.deliver_at == frame)
        peers[1 - message.from].confirm_remote(
            static_cast<std::size_t>(message.from), message.tick,
            message.input);
    for (auto &peer : peers)
      check(peer.advance(), "rollback never stalls a frame");
    if (!(peers[0].state() == peers[1].state()))
      ++predicted_states;
  }
  // The last inputs land after the last frame, as they do in life.
  for (const auto &message : wire)
    if (message.deliver_at >= kFrames && message.tick < kFrames)
      peers[1 - message.from].confirm_remote(
          static_cast<std::size_t>(message.from), message.tick, message.input);

  std::printf("  rollbacks %zu/%zu, resimulated %lld/%lld ticks, deepest "
              "%lld, frames spent disagreeing %d\n",
              peers[0].rollbacks(), peers[1].rollbacks(),
              (long long)peers[0].resimulated_ticks(),
              (long long)peers[1].resimulated_ticks(),
              (long long)peers[0].deepest_rollback(), predicted_states);
  check(predicted_states > 0,
        "the peers really did predict differently in flight");
  check(peers[0].rollbacks() > 0 && peers[1].rollbacks() > 0,
        "and both had to rewrite history");
  check(peers[0].state() == truth && peers[1].state() == truth,
        "both peers land exactly on the ground truth");
  check(peers[0].checksum(kFrames) == peers[1].checksum(kFrames),
        "with checksums that agree");
  check(peers[0].deepest_rollback() <= kLatency,
        "no rollback deeper than the wire");
  check(peers[0].confirmed_tick() == kFrames - 1,
        "history is confirmed all the way down");

  // Prediction that was right costs nothing.
  {
    Session session(State{}, {.players = 2, .local_player = 0, .input_delay = 0},
                    step, hash);
    session.submit_local({1, false});
    check(session.advance(), "advance with a predicted remote");
    check(session.confirm_remote(1, 0, Input{}) ==
              Session::Confirm::PredictedRight,
          "a default prediction confirmed");
    check(session.rollbacks() == 0, "and no resimulation was bought");
    check(session.confirm_remote(1, 0, Input{}) == Session::Confirm::Duplicate,
          "the same input again is a duplicate, not a rollback");
    check(session.confirm_remote(1, 0, {1, false}) ==
              Session::Confirm::Conflict,
          "a different one is a protocol bug, named");
    check(session.confirm_remote(9, 0, {}) == Session::Confirm::UnknownPlayer,
          "as is a player who does not exist");
    check(session.verify_checksum(1, *session.checksum(1)) == true,
          "a checksum verifies itself");
    check(session.verify_checksum(1, *session.checksum(1) ^ 1) == false,
          "and catches a desync");
    check(!session.verify_checksum(999, 0).has_value(),
          "a tick that has not happened cannot agree");
  }

  // Bounds: history older than the window is refused by name.
  {
    Session session(
        State{},
        {.players = 2, .local_player = 0, .input_delay = 0, .max_rollback = 8},
        step, hash);
    for (int i = 0; i < 40; ++i) {
      session.submit_local({1, false});
      (void)session.advance();
    }
    check(session.confirm_remote(1, 2, {1, true}) == Session::Confirm::TooOld,
          "a confirmation beyond the window is refused, not ignored");
    check(session.too_old() == 1, "and counted");
    check(!session.checksum(2).has_value(),
          "a pruned snapshot cannot agree either");
  }

  // Lockstep: no prediction, so a missing input is a stall.
  {
    Session session(State{},
                    {.players = 2,
                     .local_player = 0,
                     .input_delay = 0,
                     .mode = DeterministicMode::Lockstep},
                    step, hash);
    session.submit_local({1, false});
    check(!session.advance(), "lockstep stalls without the remote input");
    check(session.tick() == 0, "and time does not pass");
    check(session.confirm_remote(1, 0, {-1, false}) ==
              Session::Confirm::Stored,
          "the input arrives");
    check(session.advance() && session.tick() == 1,
          "and the tick runs, once");
    check(session.rollbacks() == 0, "lockstep never resimulates");
  }

  std::printf("online_rollback_test: %d/%d checks passed\n",
              checks - failures, checks);
  return failures == 0 ? 0 : 1;
}
