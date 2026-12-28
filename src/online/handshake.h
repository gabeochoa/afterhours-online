#pragma once

// Validate before taking a slot; Bye reliably before any drop.

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core.h"
#include "session.h"

namespace afterhours::online {

template <typename Side, typename Hello> class HandshakeServer {
public:
  struct Callbacks {
    std::function<std::optional<Hello>(std::span<const std::byte>)>
        decode_hello; // nullopt = malformed
    // Optional. nullopt accepts; a string is the Bye reason.
    std::function<std::optional<std::string>(PeerId, const Hello &)> validate;
    std::function<std::vector<std::byte>(PeerId, Side, const Hello &)>
        encode_welcome;
    std::function<std::vector<std::byte>(std::string_view)> encode_bye;
    std::function<void(PeerId, Side, const Hello &)> on_welcomed;
  };

  enum class Result {
    Welcomed,
    Duplicate,
    Malformed,
    Rejected,
    Full,
    SendFailed, // a new slot is returned; a duplicate keeps its seat
  };

  HandshakeServer(PeerBook<Side> &book, Callbacks callbacks)
      : book(book), callbacks(std::move(callbacks)) {
    if (!this->callbacks.decode_hello || !this->callbacks.encode_welcome ||
        !this->callbacks.encode_bye)
      throw std::invalid_argument(
          "HandshakeServer needs decode_hello, encode_welcome, encode_bye");
  }

  Result handle_hello(Transport &transport, const Packet &packet) {
    return handle_hello(transport, packet.from, packet.payload);
  }

  Result handle_hello(Transport &transport, PeerId peer,
                      std::span<const std::byte> bytes) {
    if (const auto known = welcomed.find(peer); known != welcomed.end()) {
      // The book is the seat's owner. If it no longer seats this peer
      // there, the record is stale and this is a fresh hello, not a
      // welcome resent for somebody else's seat.
      if (book.side_of(peer) == known->second.side) {
        ++duplicate_count;
        return send_welcome(transport, peer, known->second.side,
                            known->second.hello)
                   ? Result::Duplicate
                   : Result::SendFailed;
      }
      welcomed.erase(known);
    }

    const auto hello = callbacks.decode_hello(bytes);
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
    const auto bytes = callbacks.encode_welcome(peer, side, hello);
    return !bytes.empty() && transport.send(peer, bytes, Channel::Reliable);
  }

  void bye_and_drop(Transport &transport, PeerId peer,
                    std::string_view reason) {
    if (const auto bytes = callbacks.encode_bye(reason); !bytes.empty())
      (void)transport.send(peer, bytes, Channel::Reliable);
    (void)book.free_peer(peer);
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

}
