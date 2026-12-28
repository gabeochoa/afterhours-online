#pragma once

// The transport is borrowed; installing starts no network.
//
// Sides are assigned when the transport connects, before any game
// Hello. A HandshakeServer over the same book sees that seat as
// already assigned, and its Bye frees it; a game that must validate
// before seating anybody gives the plugin no sides and lets the
// handshake own its own book.

#include <any>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include <afterhours/src/ecs.h>
#include <afterhours/src/plugin.h>

#include "core.h"
#include "session.h"

namespace afterhours::online {

// A disconnected peer stays an entity through that tick, then is reaped.
template <typename Side = int> struct OnlinePeer : BaseComponent {
  PeerId peer = kInvalidPeer;
  std::optional<Side> side;
  bool connected = true;
  DisconnectReason disconnect_reason = DisconnectReason::Unknown;
  std::any user_data; // what admission knew; server only
};

// Never cleared by the library; game systems drain it.
struct OnlineInbox : BaseComponent {
  std::vector<Packet> packets;

  [[nodiscard]] std::vector<Packet> take() {
    return std::exchange(packets, {});
  }
};

struct OnlineOutbox : BaseComponent {
  struct Message {
    std::vector<std::byte> payload;
    Channel channel = Channel::Reliable;
  };
  std::vector<Message> messages;

  void queue(std::span<const std::byte> payload,
             Channel channel = Channel::Reliable) {
    messages.push_back({{payload.begin(), payload.end()}, channel});
  }
};

template <typename Side = int> struct ProvidesOnlineSession : BaseComponent {
  Transport *transport = nullptr;
  PeerBook<Side> book{std::vector<Side>{}};
  std::map<PeerId, EntityID> peer_entities;
  std::size_t packets_received = 0;
  std::size_t messages_sent = 0;
  std::size_t sends_failed = 0;
  std::size_t peers_without_a_side = 0;

  [[nodiscard]] bool open() const { return transport && transport->is_open(); }
  [[nodiscard]] bool is_server() const {
    return transport && transport->is_server();
  }
  [[nodiscard]] std::optional<EntityID> entity_for(PeerId peer) const {
    const auto it = peer_entities.find(peer);
    return it == peer_entities.end() ? std::nullopt
                                     : std::optional<EntityID>{it->second};
  }
};

namespace ecs_detail {

template <typename Side>
Entity *find_peer(EntityCollection &collection,
                  ProvidesOnlineSession<Side> &session, PeerId peer) {
  const auto id = session.entity_for(peer);
  if (!id)
    return nullptr;
  OptEntity entity = collection.getEntityForID(*id);
  return entity ? *entity : nullptr;
}

}

template <typename Side = int>
struct OnlinePollSystem : System<ProvidesOnlineSession<Side>> {
  explicit OnlinePollSystem(EntityCollection &collection)
      : collection(collection) {}

  void for_each_with(Entity &, ProvidesOnlineSession<Side> &session,
                     float) override {
    if (!session.transport)
      return;
    while (auto event = session.transport->poll()) {
      if (const auto *connected = std::get_if<Connected>(&*event)) {
        connect(session, *connected);
      } else if (auto *packet = std::get_if<Packet>(&*event)) {
        Entity &entity = ensure_peer(session, packet->from);
        entity.get<OnlineInbox>().packets.push_back(std::move(*packet));
        ++session.packets_received;
      } else if (const auto *gone = std::get_if<Disconnected>(&*event)) {
        disconnect(session, gone->peer, gone->reason);
      }
    }
  }

  void after(float) override { collection.merge_entity_arrays(); }

  Entity &ensure_peer(ProvidesOnlineSession<Side> &session, PeerId peer) {
    if (Entity *existing = ecs_detail::find_peer(collection, session, peer))
      return *existing;
    Entity &entity = collection.createEntity();
    entity.addComponent<OnlinePeer<Side>>().peer = peer;
    entity.addComponent<OnlineInbox>();
    entity.addComponent<OnlineOutbox>();
    session.peer_entities[peer] = entity.id;
    return entity;
  }

  void connect(ProvidesOnlineSession<Side> &session,
               const Connected &event) {
    const PeerId peer = event.peer;
    Entity &entity = ensure_peer(session, peer);
    auto &component = entity.get<OnlinePeer<Side>>();
    component.connected = true;
    component.user_data = event.user_data;
    component.disconnect_reason = DisconnectReason::Unknown;
    if (session.is_server() && !session.book.sides().empty()) {
      // Always reconcile with the book: an id that left and returned
      // in one tick still wears its old side on the component, and
      // somebody else may be sitting there now.
      Side side{};
      if (session.book.assign(peer, &side) ==
          PeerBook<Side>::AssignResult::Full) {
        component.side.reset();
        ++session.peers_without_a_side;
      } else {
        component.side = side;
      }
    }
  }

  void disconnect(ProvidesOnlineSession<Side> &session, PeerId peer,
                  DisconnectReason reason) {
    (void)session.book.free_peer(peer);
    // ensure, not find: a connect that failed was never connected, and
    // dropping its only event would leave the game waiting forever.
    Entity &entity = ensure_peer(session, peer);
    auto &component = entity.get<OnlinePeer<Side>>();
    component.connected = false;
    component.disconnect_reason = reason;
  }

  EntityCollection &collection;
};

template <typename Side = int>
struct OnlineSendSystem : System<ProvidesOnlineSession<Side>> {
  explicit OnlineSendSystem(EntityCollection &collection)
      : collection(collection) {}

  void for_each_with(Entity &, ProvidesOnlineSession<Side> &session,
                     float) override {
    if (session.transport)
      for (const auto &[peer, id] : session.peer_entities) {
        (void)id;
        Entity *entity = ecs_detail::find_peer(collection, session, peer);
        if (!entity || !entity->get<OnlinePeer<Side>>().connected)
          continue;
        auto &outbox = entity->get<OnlineOutbox>();
        for (const auto &message : outbox.messages)
          ++(session.transport->send(peer, message.payload, message.channel)
                 ? session.messages_sent
                 : session.sends_failed);
        outbox.messages.clear();
      }
    std::erase_if(session.peer_entities, [&](const auto &entry) {
      Entity *entity = ecs_detail::find_peer(collection, session, entry.first);
      if (entity && entity->get<OnlinePeer<Side>>().connected)
        return false;
      if (entity)
        entity->cleanup = true;
      else
        (void)session.book.free_peer(entry.first); // the game deleted it
      return true;
    });
  }

  EntityCollection &collection;
};

template <typename Side = int> struct OnlinePlugin {
  Transport *transport = nullptr;
  std::vector<Side> sides = {};

  void install(PluginContext &ctx) const {
    auto &session = ctx.ensure_singleton<ProvidesOnlineSession<Side>>();
    session.transport = transport;
    session.book = PeerBook<Side>(sides);
    ctx.add_system(Stage::PreUpdate,
                   std::make_unique<OnlinePollSystem<Side>>(ctx.collection));
    ctx.add_system(Stage::PostUpdate,
                   std::make_unique<OnlineSendSystem<Side>>(ctx.collection));
  }
};

}
