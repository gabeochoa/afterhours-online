#pragma once

#include <algorithm>
#include <cstddef>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "core.h"

namespace afterhours::online {

template <typename Side> class PeerBook {
public:
  explicit PeerBook(std::vector<Side> sides) {
    for (const Side &side : sides)
      if (!std::ranges::contains(side_list, side))
        side_list.push_back(side); // a side listed twice is still one seat
  }

  enum class AssignResult { Assigned, AlreadyAssigned, Full };

  [[nodiscard]] AssignResult assign(PeerId peer, Side *assigned = nullptr) {
    if (by_peer.contains(peer)) {
      if (assigned)
        *assigned = by_peer.at(peer);
      return AssignResult::AlreadyAssigned;
    }
    for (const Side &side : side_list) {
      if (!peer_of(side)) {
        by_peer[peer] = side;
        if (assigned)
          *assigned = side;
        return AssignResult::Assigned;
      }
    }
    return AssignResult::Full;
  }

  [[nodiscard]] bool free_peer(PeerId peer) { return by_peer.erase(peer); }
  void clear() { by_peer.clear(); }

  [[nodiscard]] std::optional<Side> side_of(PeerId peer) const {
    const auto it = by_peer.find(peer);
    return it == by_peer.end() ? std::nullopt : std::optional<Side>{it->second};
  }
  [[nodiscard]] std::optional<PeerId> peer_of(Side side) const {
    const auto it = std::ranges::find(by_peer, side,
                                      &decltype(by_peer)::value_type::second);
    return it == by_peer.end() ? std::nullopt
                               : std::optional<PeerId>{it->first};
  }
  [[nodiscard]] std::size_t size() const { return by_peer.size(); }
  [[nodiscard]] bool full() const { return by_peer.size() >= side_list.size(); }
  [[nodiscard]] const std::vector<Side> &sides() const { return side_list; }

private:
  std::vector<Side> side_list;
  std::map<PeerId, Side> by_peer;
};

// Handler: on_connected(const Connected&) -- the whole event, so
// admission user data is not lost -- on_packet, and on_disconnected
// after the side is freed. Borrowed transport.
template <typename Side, typename Handler> class SessionDriver {
public:
  SessionDriver(Transport &transport, std::vector<Side> sides, Handler &handler)
      : backend(transport), peer_book(std::move(sides)), handler(handler) {}

  std::size_t pump() {
    std::size_t drained = 0;
    while (auto event = backend.poll()) {
      ++drained;
      if (const auto *connected = std::get_if<Connected>(&*event)) {
        handler.on_connected(*connected);
      } else if (const auto *packet = std::get_if<Packet>(&*event)) {
        handler.on_packet(*packet);
      } else if (const auto *disconnected =
                     std::get_if<Disconnected>(&*event)) {
        const std::optional<Side> side = peer_book.side_of(disconnected->peer);
        (void)peer_book.free_peer(disconnected->peer);
        handler.on_disconnected(disconnected->peer, disconnected->reason, side);
      }
    }
    return drained;
  }

  [[nodiscard]] PeerBook<Side> &book() { return peer_book; }
  [[nodiscard]] const PeerBook<Side> &book() const { return peer_book; }

private:
  Transport &backend;
  PeerBook<Side> peer_book;
  Handler &handler;
};

}
