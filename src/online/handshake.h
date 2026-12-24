#pragma once

// The Hello/Welcome/Bye flow every game was writing again (OG-19).
//
// PeerBook (#2) owns slot bookkeeping. This owns the order around it,
// which is where the bugs were: decode before assigning anything,
// validate before taking a slot, a duplicate Hello resending the same
// Welcome instead of taking a second side, capacity and rejection
// answering with a Bye the client can display rather than a silent
// drop, and a failed Welcome send giving the slot back.
//
// Schemas stay in the game, entirely. The callbacks are the game's own
// codec and rules: what a Hello contains, which versions or names are
// refused and with what reason text, what a Welcome carries. Dispatch
// stays in the game too -- call handle_hello when peek_typed says this
// packet is a Hello, and route everything else as before. Identity,
// passwords, and resume are validate()'s business if a game wants
// them, not the transport's (see gaps item 9 for the pre-accept hook,
// which is a different door at a different time).

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core.h"
#include "session.h"

namespace afterhours::online {

template <typename Side, typename Hello, typename Welcome>
class HandshakeServer {
public:
  struct Callbacks {
    // nullopt is malformed: wrong shape, hostile bytes, a version the
    // decoder itself refuses. Semantic refusals with a reason a person
    // should read belong in validate.
    std::function<std::optional<Hello>(std::span<const std::byte>)>
        decode_hello;
    // nullopt accepts. A string is the Bye reason, in the game's words:
    // "version mismatch", "name taken", "match already started".
    std::function<std::optional<std::string>(PeerId, const Hello &)> validate;
    std::function<Welcome(PeerId, Side, const Hello &)> make_welcome;
    std::function<std::vector<std::byte>(const Welcome &)> encode_welcome;
    std::function<std::vector<std::byte>(std::string_view)> encode_bye;
    // Optional: spawn the player, start a snapshot stream. Runs after
    // the Welcome is on the wire.
    std::function<void(PeerId, Side, const Hello &)> on_welcomed;
  };

  enum class Result {
    Welcomed,
    Duplicate,  // already welcomed; the same Welcome was resent
    Malformed,  // undecodable Hello; Bye, then dropped
    Rejected,   // validate said no, with its reason
    Full,       // no side left
    SendFailed, // the Welcome could not be sent; the slot was returned
  };

  // The book is the session's, not this class's: SessionDriver frees a
  // side on disconnect, and two owners of slot state is how a side gets
  // handed out twice.
  HandshakeServer(PeerBook<Side> &book, Callbacks callbacks)
      : book(book), callbacks(std::move(callbacks)) {}

  Result handle_hello(Transport &transport, const Packet &packet) {
    return handle_hello(transport, packet.from, packet.payload);
  }

  Result handle_hello(Transport &transport, PeerId peer,
                      std::span<const std::byte> bytes) {
    if (const auto known = welcomed.find(peer); known != welcomed.end()) {
      // A retry, a duplicated packet, or a client that never saw its
      // Welcome. The answer is the same Welcome, not a second side and
      // not a rejection for asking twice.
      ++duplicate_count;
      return send_welcome(transport, peer, known->second.side,
                          known->second.hello)
                 ? Result::Duplicate
                 : Result::SendFailed;
    }

    const std::optional<Hello> hello =
        callbacks.decode_hello ? callbacks.decode_hello(bytes) : std::nullopt;
    if (!hello) {
      ++malformed_count;
      bye_and_drop(transport, peer, "malformed hello");
      return Result::Malformed;
    }
    if (callbacks.validate) {
      if (const auto reason = callbacks.validate(peer, *hello)) {
        ++rejected_count;
        bye_and_drop(transport, peer, *reason);
        return Result::Rejected;
      }
    }

    Side side{};
    const auto assigned = book.assign(peer, &side);
    if (assigned == PeerBook<Side>::AssignResult::Full) {
      ++full_count;
      bye_and_drop(transport, peer, "server full");
      return Result::Full;
    }
    // AlreadyAssigned without a welcomed record means the game assigned
    // a side before the handshake. Honour it rather than re-seating them.
    if (!send_welcome(transport, peer, side, *hello)) {
      (void)book.free_peer(peer);
      return Result::SendFailed;
    }
    welcomed.emplace(peer, Record{side, *hello});
    ++welcomed_count;
    if (callbacks.on_welcomed)
      callbacks.on_welcomed(peer, side, *hello);
    return Result::Welcomed;
  }

  // Forget the handshake and free the side. Safe to call when
  // SessionDriver already freed it: freeing twice is a false, not a
  // second handout.
  void on_disconnected(PeerId peer) {
    welcomed.erase(peer);
    (void)book.free_peer(peer);
  }

  void clear() {
    welcomed.clear();
    book.clear();
  }

  [[nodiscard]] bool is_welcomed(PeerId peer) const {
    return welcomed.contains(peer);
  }
  [[nodiscard]] std::optional<Side> side_of(PeerId peer) const {
    return book.side_of(peer);
  }
  [[nodiscard]] std::size_t welcomed_peers() const { return welcomed.size(); }
  [[nodiscard]] std::uint64_t welcomed_total() const { return welcomed_count; }
  [[nodiscard]] std::uint64_t duplicates() const { return duplicate_count; }
  [[nodiscard]] std::uint64_t malformed() const { return malformed_count; }
  [[nodiscard]] std::uint64_t rejected() const { return rejected_count; }
  [[nodiscard]] std::uint64_t full_refusals() const { return full_count; }

private:
  struct Record {
    Side side;
    Hello hello;
  };

  bool send_welcome(Transport &transport, PeerId peer, Side side,
                    const Hello &hello) {
    if (!callbacks.make_welcome || !callbacks.encode_welcome)
      return false;
    const Welcome welcome = callbacks.make_welcome(peer, side, hello);
    const std::vector<std::byte> bytes = callbacks.encode_welcome(welcome);
    return !bytes.empty() &&
           transport.send(peer, bytes, Channel::Reliable);
  }

  void bye_and_drop(Transport &transport, PeerId peer,
                    std::string_view reason) {
    // Bye first, reliably, then the drop: GNS disconnect lingers, and a
    // client that only sees a closed socket can display nothing better
    // than "connection lost" for a full server.
    if (callbacks.encode_bye) {
      const std::vector<std::byte> bytes = callbacks.encode_bye(reason);
      if (!bytes.empty())
        (void)transport.send(peer, bytes, Channel::Reliable);
    }
    (void)transport.disconnect(peer);
  }

  PeerBook<Side> &book;
  Callbacks callbacks;
  std::map<PeerId, Record> welcomed;
  std::uint64_t welcomed_count = 0;
  std::uint64_t duplicate_count = 0;
  std::uint64_t malformed_count = 0;
  std::uint64_t rejected_count = 0;
  std::uint64_t full_count = 0;
};

} // namespace afterhours::online
