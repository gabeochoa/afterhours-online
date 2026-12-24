// The ECS adapter end to end: a server world and two client worlds in
// one process, peers as entities, an echo written the way a game would
// write it -- an Update system draining inboxes into outboxes, with no
// transport call anywhere in game code.
//
// Needs Afterhours, which this repository does not vendor:
//   python3 tests/run_ecs_test.py --afterhours ~/w/afterhours
#include "../src/online/ecs.h"
#include "../src/online/local.h"

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

using namespace afterhours;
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

enum class Side { Left, Right };

// The game. Echoes with the sender's side attached, and remembers who
// left during the tick they left in.
struct EchoSystem : System<OnlinePeer<Side>, OnlineInbox, OnlineOutbox> {
  std::vector<std::string> heard;
  std::vector<PeerId> left;

  void for_each_with(Entity &, OnlinePeer<Side> &peer, OnlineInbox &inbox,
                     OnlineOutbox &outbox, float) override {
    if (!peer.connected) {
      left.push_back(peer.peer);
      return;
    }
    for (const auto &packet : inbox.take()) {
      heard.emplace_back(view_bytes(packet.payload));
      outbox.queue(std::string(view_bytes(packet.payload)) +
                   (peer.side == Side::Left ? " from-left" : " from-right"));
    }
  }
};

struct World {
  EntityCollection collection;
  SystemManager systems;
  std::unique_ptr<LocalTransport> transport;

  void tick() {
    EntityHelper::ScopedCollection scope(collection);
    systems.tick(collection.get_entities_for_mod(), 0.016f);
    collection.cleanup();
  }
  ProvidesOnlineSession<Side> &session() {
    return collection.get_singleton_cmp_enforce<ProvidesOnlineSession<Side>>();
  }
  Entity *peer_entity(PeerId peer) {
    const auto id = session().entity_for(peer);
    if (!id)
      return nullptr;
    OptEntity entity = collection.getEntityForID(*id);
    return entity ? *entity : nullptr;
  }
};

int main() {
  auto hub = std::make_shared<LocalHub>();

  World server;
  server.transport = std::make_unique<LocalTransport>(hub);
  auto echo = std::make_unique<EchoSystem>();
  EchoSystem *echo_ptr = echo.get();
  int callbacks = 0;
  {
    EntityHelper::ScopedCollection scope(server.collection);
    PluginContext(server.systems, server.collection)
        .use(OnlinePlugin<Side>{
            .transport = server.transport.get(),
            .sides = {Side::Left, Side::Right},
            .on_connected = [&](Entity &, PeerId) { ++callbacks; }});
    server.systems.register_system(Stage::Update, std::move(echo));
  }
  check(!server.session().open(),
        "installing the plugin starts no network");
  check(server.transport->listen(7777), "server listens when asked");

  World one, two;
  for (World *client : {&one, &two}) {
    client->transport = std::make_unique<LocalTransport>(hub);
    EntityHelper::ScopedCollection scope(client->collection);
    PluginContext(client->systems, client->collection)
        .use(OnlinePlugin<Side>{.transport = client->transport.get()});
    check(client->transport->connect("local", 7777), "client connects");
  }
  const PeerId one_peer = one.transport->local_peer_id();
  const PeerId two_peer = two.transport->local_peer_id();

  server.tick();
  one.tick();
  two.tick();
  check(server.session().peer_entities.size() == 2,
        "one entity per accepted peer");
  check(callbacks == 2, "and the callback saw both");
  Entity *first = server.peer_entity(one_peer);
  Entity *second = server.peer_entity(two_peer);
  check(first && first->get<OnlinePeer<Side>>().side == Side::Left,
        "first peer takes the first side");
  check(second && second->get<OnlinePeer<Side>>().side == Side::Right,
        "second peer takes the other");
  check(one.peer_entity(kServerPeer) != nullptr,
        "a client's peer entity is the server");
  check(!one.peer_entity(kServerPeer)->get<OnlinePeer<Side>>().side,
        "with no side invented before a handshake");

  // Game code queues bytes; the send system is the only sender.
  one.peer_entity(kServerPeer)->get<OnlineOutbox>().queue("hello");
  two.peer_entity(kServerPeer)->get<OnlineOutbox>().queue(
      "hi", Channel::Unreliable);
  one.tick();
  two.tick();
  server.tick(); // poll into inboxes, echo, send
  one.tick();
  two.tick();
  check(echo_ptr->heard.size() == 2, "the server game system heard both");
  auto &one_inbox = one.peer_entity(kServerPeer)->get<OnlineInbox>();
  check(one_inbox.packets.size() == 1 &&
            view_bytes(one_inbox.packets[0].payload) == "hello from-left",
        "an echo came back wearing the side admission assigned");
  auto &two_inbox = two.peer_entity(kServerPeer)->get<OnlineInbox>();
  check(two_inbox.packets.size() == 1 &&
            view_bytes(two_inbox.packets[0].payload) == "hi from-right",
        "in both directions, per peer");
  check(server.session().messages_sent == 2 &&
            server.session().sends_failed == 0,
        "sent once each, at the end of the tick");
  check(server.session().packets_received == 2, "and counted on the way in");

  // A third client with no side free is an entity and a count, not a
  // crash or a silently shared side.
  World three;
  three.transport = std::make_unique<LocalTransport>(hub);
  {
    EntityHelper::ScopedCollection scope(three.collection);
    PluginContext(three.systems, three.collection)
        .use(OnlinePlugin<Side>{.transport = three.transport.get()});
  }
  check(three.transport->connect("local", 7777), "third client connects");
  server.tick();
  check(server.session().peers_without_a_side == 1,
        "a cap that disagrees with the side list is counted");
  three.transport->close();
  server.tick();

  // Leaving: game systems see it in the tick it happens, the entity
  // is gone after, and the side is free for the next match.
  one.transport->close();
  server.tick();
  check(echo_ptr->left.size() == 2 && echo_ptr->left.back() == one_peer,
        "a game system saw the departure as state");
  check(server.peer_entity(one_peer) == nullptr,
        "and the entity was reaped after that tick");
  check(!server.session().book.side_of(one_peer),
        "with its side freed");

  World again;
  again.transport = std::make_unique<LocalTransport>(hub);
  {
    EntityHelper::ScopedCollection scope(again.collection);
    PluginContext(again.systems, again.collection)
        .use(OnlinePlugin<Side>{.transport = again.transport.get()});
  }
  check(again.transport->connect("local", 7777), "a new client joins");
  server.tick();
  Entity *rejoined = server.peer_entity(again.transport->local_peer_id());
  check(rejoined && rejoined->get<OnlinePeer<Side>>().side == Side::Left,
        "and takes the seat that was freed");

  std::printf("online_ecs_test: %d/%d checks passed\n", checks - failures,
              checks);
  return failures == 0 ? 0 : 1;
}
