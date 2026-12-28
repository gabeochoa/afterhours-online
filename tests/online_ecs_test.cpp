#include "../src/online/ecs.h"
#include "../src/online/local.h"

#include <cstdio>
#include <deque>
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
      outbox.queue(
          bytes_from(std::string(view_bytes(packet.payload)) +
                     (peer.side == Side::Left ? " from-left" : " from-right")));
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

// Events a real backend produces but LocalTransport cannot spell: a
// connect that ends before it connects, and an id returning in one tick.
struct FakeTransport : Transport {
  std::deque<Event> events;
  bool server = false;
  bool listen(std::uint16_t) override { return server = true; }
  bool connect(std::string_view, std::uint16_t) override { return true; }
  void close() override {}
  bool send(PeerId, std::span<const std::byte>, Channel) override {
    return true;
  }
  bool broadcast(std::span<const std::byte>, Channel) override { return true; }
  std::optional<Event> poll() override {
    if (events.empty())
      return std::nullopt;
    Event event = std::move(events.front());
    events.pop_front();
    return event;
  }
  [[nodiscard]] PeerId local_peer_id() const override { return kServerPeer; }
  [[nodiscard]] bool is_server() const override { return server; }
  [[nodiscard]] bool is_open() const override { return true; }
};

int main() {
  auto hub = std::make_shared<LocalHub>();

  World server;
  server.transport = std::make_unique<LocalTransport>(hub);
  auto echo = std::make_unique<EchoSystem>();
  EchoSystem *echo_ptr = echo.get();
  {
    EntityHelper::ScopedCollection scope(server.collection);
    PluginContext(server.systems, server.collection)
        .use(OnlinePlugin<Side>{.transport = server.transport.get(),
                                .sides = {Side::Left, Side::Right}});
    server.systems.register_system(Stage::Update, std::move(echo));
  }
  check(!server.session().open(), "installing the plugin starts no network");
  check(server.transport->listen(7777), "server listens when asked");

  auto join = [&](World &client) {
    client.transport = std::make_unique<LocalTransport>(hub);
    EntityHelper::ScopedCollection scope(client.collection);
    PluginContext(client.systems, client.collection)
        .use(OnlinePlugin<Side>{.transport = client.transport.get()});
  };
  World one, two;
  for (World *client : {&one, &two}) {
    join(*client);
    check(client->transport->connect("local", 7777), "client connects");
  }
  const PeerId one_peer = one.transport->local_peer_id();
  const PeerId two_peer = two.transport->local_peer_id();

  server.tick();
  one.tick();
  two.tick();
  check(server.session().peer_entities.size() == 2,
        "one entity per accepted peer");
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

  one.peer_entity(kServerPeer)->get<OnlineOutbox>().queue(bytes_from("hello"));
  two.peer_entity(kServerPeer)
      ->get<OnlineOutbox>()
      .queue(bytes_from("hi"), Channel::Unreliable);
  one.tick();
  two.tick();
  server.tick();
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

  World three;
  join(three);
  check(three.transport->connect("local", 7777), "third client connects");
  server.tick();
  check(server.session().peers_without_a_side == 1,
        "a cap that disagrees with the side list is counted");
  three.transport->close();
  server.tick();

  one.transport->close();
  server.tick();
  check(echo_ptr->left.size() == 2 && echo_ptr->left.back() == one_peer,
        "a game system saw the departure as state");
  check(server.peer_entity(one_peer) == nullptr,
        "and the entity was reaped after that tick");
  check(!server.session().book.side_of(one_peer), "with its side freed");

  World again;
  join(again);
  check(again.transport->connect("local", 7777), "a new client joins");
  server.tick();
  Entity *rejoined = server.peer_entity(again.transport->local_peer_id());
  check(rejoined && rejoined->get<OnlinePeer<Side>>().side == Side::Left,
        "and takes the seat that was freed");

  {
    FakeTransport fake;
    World client;
    auto seen = std::make_unique<EchoSystem>();
    EchoSystem *seen_ptr = seen.get();
    {
      EntityHelper::ScopedCollection scope(client.collection);
      PluginContext(client.systems, client.collection)
          .use(OnlinePlugin<Side>{.transport = &fake});
      client.systems.register_system(Stage::Update, std::move(seen));
    }
    fake.events.emplace_back(
        Disconnected{kServerPeer, DisconnectReason::Unreachable});
    client.tick();
    check(seen_ptr->left == std::vector<PeerId>{kServerPeer},
          "a connect that never connected is still state a game can read");
  }
  {
    FakeTransport fake;
    fake.server = true;
    World host;
    {
      EntityHelper::ScopedCollection scope(host.collection);
      PluginContext(host.systems, host.collection)
          .use(OnlinePlugin<Side>{.transport = &fake,
                                  .sides = {Side::Left, Side::Right}});
    }
    fake.events.emplace_back(Connected{10000});
    fake.events.emplace_back(Connected{10001});
    fake.events.emplace_back(
        Disconnected{10000, DisconnectReason::ClosedByPeer});
    fake.events.emplace_back(Connected{10002, std::string("slot-3")});
    fake.events.emplace_back(Connected{10000});
    host.tick();
    Entity *returned = host.peer_entity(10000);
    check(returned && !returned->get<OnlinePeer<Side>>().side,
          "an id returning to a full server does not keep somebody's seat");
    check(host.peer_entity(10002)->get<OnlinePeer<Side>>().side == Side::Left,
          "the peer who took the seat still has it");
    check(std::any_cast<std::string>(
              host.peer_entity(10002)->get<OnlinePeer<Side>>().user_data) ==
              "slot-3",
          "and admission's note is on the component");
  }

  std::printf("online_ecs_test: %d/%d checks passed\n", checks - failures,
              checks);
  return failures == 0 ? 0 : 1;
}
