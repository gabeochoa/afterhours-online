#pragma once

// The optional Afterhours-native layer (gaps item 5), built on the
// session seam in session.h and nothing else.
//
// core.h stays dependency-free and this header is the only one in the
// repository that includes Afterhours, so a game that wants the
// transport without the ECS still changes no link line, and a game
// that wants peers as entities includes this one file. It needs
// Afterhours on the include path as <afterhours/src/...>, which is how
// consumers already vendor it.
//
// What it owns, because every game built it identically: pumping the
// transport before game systems run, one entity per peer with an inbox
// and an outbox, side assignment through PeerBook, a disconnected
// peer surviving long enough for game systems to see it leave, and
// sending what game systems queued after they ran.
//
// What it does not own: schemas, dispatch, the handshake, snapshots,
// or what a packet means. An inbox is bytes in arrival order. A game
// that wants typed messages decodes them in its own Update system,
// which is the one place that knows the protocol.
//
//   PluginContext(systems).use(online::OnlinePlugin<Side>{
//       .transport = &transport, .sides = {Side::Left, Side::Right}});
//
// The transport is borrowed, as in SessionDriver: the game creates,
// listens or connects, and closes it. Installing the plugin starts no
// network, so a menu can install once and connect when a person asks.

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <afterhours/src/ecs.h>
#include <afterhours/src/plugin.h>

#include "core.h"
#include "session.h"

namespace afterhours::online {

// One entity per peer. On a client that is the server; on a server,
// every accepted client. `connected` goes false in the poll that sees
// the disconnect and the entity is reaped after that tick's game
// systems, so "a player left" is state a system can read rather than
// a callback it had to be registered for in time.
template <typename Side = int> struct OnlinePeer : BaseComponent {
  PeerId peer = kInvalidPeer;
  std::optional<Side> side;
  bool connected = true;
  DisconnectReason disconnect_reason = DisconnectReason::Unknown;
};

// Bytes that arrived, in arrival order, with their channels. Game
// systems drain it; nothing here clears it behind their back, because
// a packet dropped by the library to keep a queue tidy is a bug with
// no author. A game that never drains will grow, visibly.
struct OnlineInbox : BaseComponent {
  std::vector<Packet> packets;

  [[nodiscard]] std::vector<Packet> take() {
    std::vector<Packet> out = std::move(packets);
    packets.clear();
    return out;
  }
};

// Bytes to send at the end of this tick. Queueing rather than sending
// from inside a game system keeps every send in one place in the
// frame, after the state it describes is final.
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
  void queue(std::string_view text, Channel channel = Channel::Reliable) {
    messages.push_back({bytes_from(text), channel});
  }
};

template <typename Side = int>
struct ProvidesOnlineSession : BaseComponent {
  Transport *transport = nullptr; // borrowed; see the header note
  PeerBook<Side> book{std::vector<Side>{}};
  std::map<PeerId, EntityID> peer_entities;
  std::size_t events_pumped = 0;
  std::size_t packets_received = 0;
  std::size_t messages_sent = 0;
  std::size_t sends_failed = 0;
  // Peers who connected with no side free. Capacity should prevent
  // this; counting it is how a game finds out its cap and its side
  // list disagree.
  std::size_t peers_without_a_side = 0;

  // Optional, for games that want a callback as well as entities.
  // They run inside the poll, after the entity exists (connected) or
  // after the side is freed (disconnected), mirroring SessionDriver.
  std::function<void(Entity &, PeerId)> on_connected;
  std::function<void(Entity &, PeerId, DisconnectReason, std::optional<Side>)>
      on_disconnected;

  [[nodiscard]] bool open() const {
    return transport && transport->is_open();
  }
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

} // namespace ecs_detail

// PreUpdate: drain the transport into entities before any game system
// reads the world.
template <typename Side = int>
struct OnlinePollSystem : System<ProvidesOnlineSession<Side>> {
  explicit OnlinePollSystem(EntityCollection &collection)
      : collection(collection) {}

  void for_each_with(Entity &, ProvidesOnlineSession<Side> &session,
                     float) override {
    if (!session.transport)
      return;
    while (auto event = session.transport->poll()) {
      ++session.events_pumped;
      if (const auto *connected = std::get_if<Connected>(&*event)) {
        connect(session, connected->peer);
      } else if (auto *packet = std::get_if<Packet>(&*event)) {
        // A packet can beat its Connected event into a queue on a
        // backend that batches, so an unknown sender gets its entity
        // here rather than losing its first message.
        Entity &entity = ensure_peer(session, packet->from);
        entity.get<OnlineInbox>().packets.push_back(std::move(*packet));
        ++session.packets_received;
      } else if (const auto *gone = std::get_if<Disconnected>(&*event)) {
        disconnect(session, gone->peer, gone->reason);
      }
    }
  }

  // The manager merges the default collection after a system; a
  // session in its own collection needs the same courtesy, or peer
  // entities created here are invisible until somebody else merges.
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

  void connect(ProvidesOnlineSession<Side> &session, PeerId peer) {
    Entity &entity = ensure_peer(session, peer);
    auto &component = entity.get<OnlinePeer<Side>>();
    component.connected = true;
    // Sides are a server's to assign. A client learns its own from
    // the handshake and writes it on the component.
    if (session.is_server() && !session.book.sides().empty() &&
        !component.side) {
      Side side{};
      if (session.book.assign(peer, &side) ==
          PeerBook<Side>::AssignResult::Full)
        ++session.peers_without_a_side;
      else
        component.side = side;
    }
    if (session.on_connected)
      session.on_connected(entity, peer);
  }

  void disconnect(ProvidesOnlineSession<Side> &session, PeerId peer,
                  DisconnectReason reason) {
    Entity *entity = ecs_detail::find_peer(collection, session, peer);
    if (!entity)
      return; // a connect that never connected has no entity to leave
    const std::optional<Side> side = session.book.side_of(peer);
    (void)session.book.free_peer(peer);
    auto &component = entity->get<OnlinePeer<Side>>();
    component.connected = false;
    component.disconnect_reason = reason;
    if (session.on_disconnected)
      session.on_disconnected(*entity, peer, reason, side);
  }

  EntityCollection &collection;
};

// PostUpdate, in registration order: send what game systems queued,
// then reap peers who left. A disconnected peer's outbox is not sent:
// the transport would refuse it anyway, and counting that as a failed
// send would blame the game for a departure.
template <typename Side = int>
struct OnlineSendSystem : System<ProvidesOnlineSession<Side>> {
  explicit OnlineSendSystem(EntityCollection &collection)
      : collection(collection) {}

  void for_each_with(Entity &, ProvidesOnlineSession<Side> &session,
                     float) override {
    if (!session.transport)
      return;
    for (const auto &[peer, id] : session.peer_entities) {
      (void)id;
      Entity *entity = ecs_detail::find_peer(collection, session, peer);
      if (!entity || !entity->get<OnlinePeer<Side>>().connected)
        continue;
      auto &outbox = entity->get<OnlineOutbox>();
      for (const auto &message : outbox.messages) {
        if (session.transport->send(peer, message.payload, message.channel))
          ++session.messages_sent;
        else
          ++session.sends_failed;
      }
      outbox.messages.clear();
    }
  }

  EntityCollection &collection;
};

template <typename Side = int>
struct OnlineReapSystem : System<ProvidesOnlineSession<Side>> {
  explicit OnlineReapSystem(EntityCollection &collection)
      : collection(collection) {}

  void for_each_with(Entity &, ProvidesOnlineSession<Side> &session,
                     float) override {
    std::vector<PeerId> gone;
    for (const auto &[peer, id] : session.peer_entities) {
      (void)id;
      Entity *entity = ecs_detail::find_peer(collection, session, peer);
      if (!entity || !entity->get<OnlinePeer<Side>>().connected)
        gone.push_back(peer);
    }
    for (const PeerId peer : gone) {
      if (Entity *entity = ecs_detail::find_peer(collection, session, peer))
        entity->cleanup = true; // the collection sweeps outside the tick
      session.peer_entities.erase(peer);
    }
  }

  EntityCollection &collection;
};

template <typename Side = int> struct OnlinePlugin {
  Transport *transport = nullptr;
  std::vector<Side> sides;
  std::function<void(Entity &, PeerId)> on_connected;
  std::function<void(Entity &, PeerId, DisconnectReason, std::optional<Side>)>
      on_disconnected;

  void install(PluginContext &ctx) const {
    auto &session = ctx.ensure_singleton<ProvidesOnlineSession<Side>>();
    session.transport = transport;
    session.book = PeerBook<Side>(sides);
    session.on_connected = on_connected;
    session.on_disconnected = on_disconnected;
    ctx.add_system(Stage::PreUpdate,
                   std::make_unique<OnlinePollSystem<Side>>(ctx.collection));
    ctx.add_system(Stage::PostUpdate,
                   std::make_unique<OnlineSendSystem<Side>>(ctx.collection));
    ctx.add_system(Stage::PostUpdate,
                   std::make_unique<OnlineReapSystem<Side>>(ctx.collection));
  }
};

} // namespace afterhours::online
