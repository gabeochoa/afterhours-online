#include "../src/online/online.h"
#include "../src/online/testing.h"

#include <cassert>
#include <iostream>
#include <memory>
#include <variant>

using namespace afterhours::online;

static void expect(bool condition, const char *message) {
  if (!condition)
    std::cerr << "FAIL: " << message << '\n';
  assert(condition);
}

static void test_codec() {
  Writer writer;
  writer.u8(7);
  writer.u16(0xBEEF);
  writer.u32(0x12345678u);
  writer.u64(0x1122334455667788ull);
  writer.i32(-42);
  writer.f32(12.5f);
  writer.boolean(true);
  writer.string("slime");

  Reader reader(writer.span());
  expect(reader.u8() == 7, "u8");
  expect(reader.u16() == 0xBEEF, "u16");
  expect(reader.u32() == 0x12345678u, "u32");
  expect(reader.u64() == 0x1122334455667788ull, "u64");
  expect(reader.i32() == -42, "i32");
  expect(reader.f32() == 12.5f, "f32");
  expect(reader.boolean() == true, "bool");
  expect(reader.string() == "slime", "string");
  expect(reader.exhausted(), "codec consumes full packet");

  auto truncated = writer.bytes();
  truncated.resize(4);
  Reader short_reader(truncated);
  expect(!short_reader.string(), "truncated packet rejected");
}

static std::optional<Packet> next_packet(Transport &transport) {
  while (auto event = transport.poll()) {
    if (auto *packet = std::get_if<Packet>(&*event))
      return *packet;
  }
  return std::nullopt;
}

static void test_local_transport() {
  auto hub = std::make_shared<LocalHub>();
  LocalTransport no_server(hub);
  expect(!no_server.connect("local", 7777), "connect needs server");

  LocalTransport server(hub);
  expect(server.listen(7777), "server listens");
  LocalTransport second_server(hub);
  expect(!second_server.listen(7777), "second server rejected");

  LocalTransport a(hub), b(hub);
  expect(a.connect("local", 7777), "client a connects");
  expect(b.connect("local", 7777), "client b connects");
  expect(server.is_server() && !a.is_server(), "roles");
  expect(a.local_peer_id() == kFirstRemotePeer, "first remote id");
  expect(b.local_peer_id() == kFirstRemotePeer + 1, "second remote id");

  auto hello = bytes_from("hello");
  expect(a.send(kServerPeer, hello, Channel::Reliable), "a sends to server");
  auto got = next_packet(server);
  expect(got && got->from == a.local_peer_id(), "server receives from a");
  expect(got && view_bytes(got->payload) == "hello", "payload survives");
  expect(got && got->channel == Channel::Reliable, "channel survives");

  auto all = bytes_from("all");
  expect(server.broadcast(all, Channel::Unreliable), "server broadcasts");
  auto got_a = next_packet(a);
  auto got_b = next_packet(b);
  expect(got_a && view_bytes(got_a->payload) == "all", "a gets broadcast");
  expect(got_b && view_bytes(got_b->payload) == "all", "b gets broadcast");

  const PeerId a_id = a.local_peer_id();
  a.close();
  bool saw_disconnect = false;
  while (auto event = server.poll()) {
    if (auto *disconnected = std::get_if<Disconnected>(&*event))
      saw_disconnect = disconnected->peer == a_id;
  }
  expect(saw_disconnect, "server sees disconnect");
}

static void test_local_disconnect_peer() {
  auto hub = std::make_shared<LocalHub>();
  LocalTransport server(hub);
  expect(server.listen(7777), "server listens (disconnect test)");
  LocalTransport client(hub);
  expect(client.connect("local", 7777), "client connects (disconnect test)");
  const PeerId client_id = client.local_peer_id();
  while (server.poll()) {
  }
  while (client.poll()) {
  }

  const auto server_stats = server.connection_stats(client_id);
  expect(server_stats && server_stats->ping_ms == 0 &&
             server_stats->quality_local == 1.f,
         "local stats report a perfect in-process link");
  expect(!server.connection_stats(424242), "unknown peer has no stats");

  expect(server.disconnect(client_id), "server drops one peer");
  expect(!server.disconnect(client_id), "second drop reports false");

  bool server_saw = false;
  while (auto event = server.poll()) {
    if (auto *d = std::get_if<Disconnected>(&*event))
      server_saw = d->peer == client_id &&
                   d->reason == DisconnectReason::LocalClose;
  }
  expect(server_saw, "server sees its own peer drop as a local close");

  bool client_saw = false;
  while (auto event = client.poll()) {
    if (auto *d = std::get_if<Disconnected>(&*event))
      client_saw = d->peer == kServerPeer &&
                   d->reason == DisconnectReason::ClosedByPeer;
  }
  expect(client_saw, "dropped client sees a closed-by-peer disconnect");

  // Regression (R-185): a dropped idle client's own close() must not
  // announce the same peer to the server a second time.
  client.close();
  int extra_disconnects = 0;
  while (auto event = server.poll()) {
    if (std::get_if<Disconnected>(&*event))
      ++extra_disconnects;
  }
  expect(extra_disconnects == 0,
         "dropped client's close does not re-announce its disconnect");
  expect(!client.is_open(), "dropped client is closed after close()");
}

static void test_testing_sequence_envelope() {
  using namespace afterhours::online::testing;
  auto encoded = encode_sequence_packet(9, "body");
  auto decoded = decode_sequence_packet(encoded);
  expect(decoded && decoded->sequence == 9 && decoded->body == "body",
         "sequence envelope round-trips");

  encoded[6] = static_cast<std::byte>(
      std::to_integer<unsigned char>(encoded[6]) ^ 0xFFu);
  expect(!decode_sequence_packet(encoded),
         "sequence envelope checksum rejects corruption");

  SequenceTracker tracker;
  expect(tracker.observe(2) == SequenceTracker::Observation::Accepted,
         "tracker accepts first sequence");
  expect(tracker.observe(1) == SequenceTracker::Observation::Accepted,
         "tracker accepts reordered sequence");
  expect(tracker.observe(2) == SequenceTracker::Observation::Duplicate,
         "tracker detects duplicate");
  expect(tracker.unique_count() == 2 && tracker.duplicates() == 1 &&
             tracker.inversions() == 1 && tracker.missing_in_range() == 0,
         "tracker summarizes duplicate/reorder");
}

static void test_testing_fault_transport() {
  using namespace afterhours::online::testing;
  auto hub = std::make_shared<LocalHub>();
  LocalTransport server(hub);
  expect(server.listen(7777), "fault-test server listens");

  FaultConfig faults;
  faults.seed = 7;
  faults.drop_first_sends = 1;
  FaultTransport client(std::make_unique<LocalTransport>(hub), faults);
  expect(client.connect("local", 7777), "fault-test client connects");
  while (server.poll()) {
  }
  while (client.poll()) {
  }

  expect(client.send(kServerPeer, bytes_from("retry"), Channel::Reliable),
         "dropped send reports success by default");
  expect(!next_packet(server), "first send is dropped");
  expect(client.send(kServerPeer, bytes_from("retry"), Channel::Reliable),
         "retry send succeeds");
  auto retried = next_packet(server);
  expect(retried && view_bytes(retried->payload) == "retry", "retry arrives");
  expect(client.stats().sends_dropped == 1, "fault stats record drop");

  client.config().drop_first_sends = 0;
  client.config().duplicate_send_rate = 1.0;
  auto duplicate_payload = encode_sequence_packet(5, "twice");
  expect(client.send(kServerPeer, duplicate_payload, Channel::Reliable),
         "duplicated send succeeds");
  auto first = next_packet(server);
  auto second = next_packet(server);
  expect(first && second && first->payload == duplicate_payload &&
             second->payload == duplicate_payload,
         "duplicate copies both arrive");

  client.config().duplicate_send_rate = 0.0;
  client.config().corruption = Corruption::FlipByte;
  client.config().corrupt_send_rate = 1.0;
  client.config().corrupt_offset = 6;
  auto checked = encode_sequence_packet(6, "checked");
  expect(client.send(kServerPeer, checked, Channel::Reliable),
         "corrupted send succeeds at transport");
  auto corrupted = next_packet(server);
  expect(corrupted && !decode_sequence_packet(corrupted->payload),
         "corrupted sequence packet is rejected");
}

static void test_local_capacity() {
  {
    auto hub = std::make_shared<LocalHub>();
    LocalTransport server(hub);
    expect(server.listen(7777), "uncapped server listens");
    std::vector<std::unique_ptr<LocalTransport>> clients;
    for (int i = 0; i < 9; ++i) {
      clients.push_back(std::make_unique<LocalTransport>(hub));
      expect(clients.back()->connect("local", 7777),
             "ninth in-process client still connects by default");
    }
  }
  {
    auto hub = std::make_shared<LocalHub>();
    LocalTransport server(hub, 1);
    int asked = 0;
    bool park_next = false;
    server.set_admission_policy([&](const AdmissionRequest &request) {
      ++asked;
      expect(request.max_peers == 1, "the policy is told the cap");
      return park_next ? AdmissionDecision::park()
                       : AdmissionDecision::accept();
    });
    expect(server.listen(7777), "capped server listens");
    LocalTransport parked(hub);
    park_next = true;
    expect(parked.connect("local", 7777), "a client can be parked");
    park_next = false;
    LocalTransport seated(hub);
    expect(seated.connect("local", 7777),
           "parked does not count against capacity");
    LocalTransport extra(hub);
    const int asked_before = asked;
    expect(!extra.connect("local", 7777), "a full server refuses");
    expect(asked == asked_before,
           "and does not ask a policy about a connection with no room");
    server.retry_parked_admissions();
    auto event = parked.poll();
    const auto *gone =
        event ? std::get_if<Disconnected>(&*event) : nullptr;
    expect(gone && gone->reason == DisconnectReason::ServerFull,
           "a parked accept into a full server is a capacity refusal");
    seated.close();
    LocalTransport next(hub);
    expect(next.connect("local", 7777), "a freed slot can be taken");
  }
}

namespace session_layer_test {
struct Snap {
  float x = 0.f;
  float y = 0.f;
};
static Snap lerp_snap(const Snap &a, const Snap &b, float t) {
  return {a.x + (b.x - a.x) * t, 42.f};
}
enum class Msg : std::uint8_t { Hello = 3, Input = 1 };
struct Hello {
  std::uint32_t version = 0;
  std::uint8_t character = 0;
};
constexpr auto serialize(auto &archive, Hello &packet) {
  return archive(packet.version, packet.character);
}
struct Blob {
  std::vector<std::uint8_t> bytes;
};
constexpr auto serialize(auto &archive, Blob &packet) {
  return archive(packet.bytes);
}
}

static void test_snapshot_buffer_and_rate_gate() {
  using namespace session_layer_test;
  SnapshotBuffer<Snap> buffer(4);
  expect(!buffer.sample_delayed(6, lerp_snap), "empty buffer samples nothing");
  expect(buffer.push(10, {0.f, 1.f}), "first snapshot accepted");
  expect(buffer.push(12, {20.f, 2.f}), "newer snapshot accepted");
  expect(!buffer.push(12, {99.f, 9.f}), "duplicate tick rejected");
  expect(!buffer.push(11, {99.f, 9.f}), "stale tick rejected");
  expect(buffer.duplicates() == 1 && buffer.stale_dropped() == 1 &&
             buffer.accepted() == 2,
         "snapshot push accounting");
  auto mid = buffer.sample_delayed(1, lerp_snap);
  expect(mid && mid->x == 10.f && mid->y == 42.f,
         "interpolation lerps x, takes rest from newer");
  expect(buffer.push(13, {30.f, 3.f}) && buffer.push(14, {40.f, 4.f}) &&
             buffer.push(15, {50.f, 5.f}),
         "fill to capacity");
  expect(buffer.size() == 4 && buffer.newest_tick() == 15,
         "capacity bounds buffer, oldest pruned");
  expect(buffer.sample(13, lerp_snap)->x == 30.f, "sample prunes to bracket");
  auto past = buffer.sample(999, lerp_snap);
  expect(past && past->x == 50.f, "no extrapolation past newest");
  expect(buffer.sample(13, lerp_snap)->x == 30.f && buffer.size() == 4,
         "sampling is a query: an older tick still answers after a newer one");
  SnapshotBuffer<Snap> single(0);
  expect(single.push(1, {1.f, 1.f}) && single.size() == 1,
         "a zero capacity still holds the newest snapshot");
  buffer.clear_keeping_newest();
  expect(buffer.size() == 1 && buffer.newest_tick() == 15,
         "clear_keeping_newest restarts around freshest");

  using namespace std::chrono_literals;
  RateGate gate = gate_for_hz(20.0);
  const auto t0 = RateGate::Clock::time_point{} + 1s;
  expect(gate.try_take(t0), "rate gate first send allowed");
  expect(!gate.try_take(t0 + 49ms), "rate gate blocks inside period");
  expect(gate.try_take(t0 + 50ms), "rate gate opens at period");
  gate.reset();
  expect(gate.try_take(t0), "rate gate reset allows immediate send");
}

static void test_typed_codec() {
  using namespace session_layer_test;
  Hello hello{7u, 2u};
  const auto bytes = encode_typed(Msg::Hello, hello);
  expect(peek_typed<Msg>(bytes) == Msg::Hello, "typed codec peeks type");
  const auto back = decode_typed<Msg, Hello>(bytes, Msg::Hello);
  expect(back && back->version == 7u && back->character == 2u,
         "typed codec round-trips");
  expect(!decode_typed<Msg, Hello>(bytes, Msg::Input),
         "typed codec rejects wrong expected type");
  auto trailing = bytes;
  trailing.push_back(std::byte{0});
  expect(!decode_typed<Msg, Hello>(trailing, Msg::Hello),
         "typed codec requires exhaustion");
  auto truncated = bytes;
  truncated.pop_back();
  expect(!decode_typed<Msg, Hello>(truncated, Msg::Hello),
         "typed codec rejects truncated input");
  expect(!peek_typed<Msg>(std::span<const std::byte>{}),
         "typed codec peek rejects empty input");
  // Five bytes claiming a two-gigabyte vector: malformed, not an allocation.
  const std::vector<std::byte> evil{std::byte{3}, std::byte{0xff},
                                    std::byte{0xff}, std::byte{0xff},
                                    std::byte{0x7f}};
  expect(!decode_typed<Msg, Blob>(evil, Msg::Hello),
         "a hostile container length is refused before allocating");
  Blob blob{std::vector<std::uint8_t>(65536, 7)};
  const auto blob_back =
      decode_typed<Msg, Blob>(encode_typed(Msg::Hello, blob), Msg::Hello);
  expect(blob_back && blob_back->bytes.size() == 65536,
         "a large honest container still round-trips");
}

static void test_endpoint_and_connect_helpers() {
  using namespace std::chrono_literals;
  const auto plain = parse_endpoint("  example.local ", 7777);
  expect(plain && plain->host == "example.local" && plain->port == 7777 &&
             !plain->ipv6_literal,
         "endpoint: bare host gets default port");
  const auto with_port = parse_endpoint("192.168.1.5:27015", 7777);
  expect(with_port && with_port->port == 27015, "endpoint: host:port");
  const auto v6 = parse_endpoint("[2001:db8::1]:9999", 7777);
  expect(v6 && v6->ipv6_literal && v6->host == "2001:db8::1" &&
             v6->port == 9999 &&
             format_endpoint(*v6) == "[2001:db8::1]:9999",
         "endpoint: bracketed IPv6 round-trips");
  for (const char *bad : {"2001:db8::1", "bad host!", "host:0", "host:99999",
                          "host:-1", "[fe80::1%2]", ""})
    expect(!parse_endpoint(bad, 7777), "endpoint: invalid rejected");

  expect(!parse_endpoint("host", 0), "endpoint: no port and no default");
  expect(parse_endpoint("host:7777", 0)->port == 7777,
         "endpoint: a spelled port needs no default");

  ConnectAttempt attempt{12s};
  const auto t0 = ConnectAttempt::Clock::time_point{} + 1s;
  attempt.begin(t0);
  attempt.note_hello_sent();
  expect(!attempt.poll(t0 + 11s), "connect attempt alive before deadline");
  const auto timeout = attempt.poll(t0 + 12s);
  expect(timeout && *timeout == "Connect failed: no welcome from server",
         "connect attempt deadline maps to welcome timeout");
  attempt.begin(t0);
  const auto rejected = attempt.note_disconnected(DisconnectReason::ServerFull);
  expect(rejected && *rejected == "Connect failed: server full",
         "connect attempt maps capacity to server full");
  attempt.begin(t0);
  const auto refused = attempt.note_disconnected(DisconnectReason::Rejected);
  expect(refused && *refused != "Connect failed: server full",
         "a policy refusal is not reported as a full server");
  attempt.begin(t0);
  attempt.note_welcomed();
  expect(!attempt.note_disconnected(DisconnectReason::ClosedByPeer),
         "welcomed disconnect is not a connect failure");
  expect(!attempt.active() && attempt.welcomed(),
         "a welcomed attempt is finished, not still in progress");

  RttTracker rtt;
  rtt.note_ping(kFirstRemotePeer, 1, t0);
  const auto sample = rtt.note_pong(kFirstRemotePeer, 1, t0 + 100ms);
  expect(sample && *sample > 99.f && *sample < 101.f, "rtt sample measured");
  expect(!rtt.note_pong(kFirstRemotePeer, 1, t0 + 100ms),
         "duplicate pong ignored (first wins)");
  const auto smoothed = rtt.rtt_ms(kFirstRemotePeer, t0 + 100ms);
  expect(smoothed && *smoothed > 99.f, "rtt smoothed value present");
  expect(!rtt.rtt_ms(kFirstRemotePeer, t0 + 10s), "rtt goes stale");

  EdgeLatch latch;
  latch.latch(false);
  expect(!latch.peek(), "edge latch stays clear without press");
  latch.latch(true);
  latch.latch(false);
  expect(latch.consume() && !latch.consume(),
         "edge latch OR-latches until consumed");
}

static void test_session_driver() {
  enum class Side { Left, Right };
  struct Handler {
    std::vector<std::string> log;
    PeerBook<Side> *book = nullptr;
    void on_connected(const Connected &event) {
      log.push_back("connected " + std::to_string(event.peer) +
                    (event.user_data.has_value()
                         ? " " + std::any_cast<std::string>(event.user_data)
                         : ""));
    }
    void on_packet(const Packet &packet) {
      log.push_back("packet " + std::string(view_bytes(packet.payload)));
    }
    void on_disconnected(PeerId peer, DisconnectReason,
                         std::optional<Side> side) {
      log.push_back("disconnected " + std::to_string(peer) +
                    (side ? " had-side" : " no-side") +
                    (book && !book->side_of(peer) ? " freed" : " LEAK"));
    }
  };
  auto hub = std::make_shared<LocalHub>();
  LocalTransport server(hub);
  server.set_admission_policy([](const AdmissionRequest &) {
    return AdmissionDecision::accept(std::string("slot-3"));
  });
  expect(server.listen(7777), "session-test server listens");
  LocalTransport client(hub);
  expect(client.connect("local", 7777), "session-test client connects");

  Handler handler;
  SessionDriver<Side, Handler> driver(server, {Side::Left, Side::Right},
                                      handler);
  handler.book = &driver.book();
  expect(driver.pump() >= 1, "driver pumps connect event");
  const PeerId client_id = client.local_peer_id();
  Side assigned = Side::Right;
  expect(driver.book().assign(client_id, &assigned) ==
                 PeerBook<Side>::AssignResult::Assigned &&
             assigned == Side::Left,
         "peer book assigns first free side");
  expect(driver.book().assign(client_id) ==
             PeerBook<Side>::AssignResult::AlreadyAssigned,
         "peer book detects duplicate assign");
  expect(client.send(kServerPeer, bytes_from("hi"), Channel::Reliable),
         "session-test client sends");
  driver.pump();
  client.close();
  driver.pump();
  expect(std::ranges::contains(handler.log,
                               "connected " + std::to_string(client_id) +
                                   " slot-3"),
         "driver carries admission data, not just a peer id");
  expect(std::ranges::contains(handler.log, "packet hi"),
         "driver delivers packet to handler");
  PeerBook<Side> twice({Side::Left, Side::Left});
  expect(twice.sides().size() == 1 &&
             twice.assign(1) == PeerBook<Side>::AssignResult::Assigned &&
             twice.full(),
         "a side listed twice is one seat, and it can be full");
  expect(std::ranges::contains(
             handler.log,
             "disconnected " + std::to_string(client_id) + " had-side freed"),
         "driver frees side before disconnect callback");
}

static void test_local_topology() {
  auto hub = std::make_shared<LocalHub>();
  LocalTransport server(hub);
  expect(server.listen(7777), "topology server listens");
  LocalTransport a(hub), b(hub);
  expect(a.connect("local", 7777) && b.connect("local", 7777),
         "two clients connect");
  expect(!a.disconnect(b.local_peer_id()),
         "a client cannot drop another client");
  expect(b.send(kServerPeer, bytes_from("still here"), Channel::Reliable),
         "and the other client is untouched");
  expect(a.disconnect(kServerPeer), "a client can leave");
  expect(!a.send(kServerPeer, bytes_from("gone"), Channel::Reliable),
         "a departed client cannot send");

  server.close();
  LocalTransport next(hub);
  expect(next.listen(7777), "a new server takes the hub");
  expect(!b.send(kServerPeer, bytes_from("zombie"), Channel::Reliable),
         "the old server's client cannot send to the new one");
  expect(!next.broadcast(bytes_from("anybody"), Channel::Reliable),
         "and the new server inherited nobody");

  LocalTransport replacement(hub);
  next.set_admission_policy([&](const AdmissionRequest &) {
    next.close();
    (void)replacement.listen(7777);
    return AdmissionDecision::accept();
  });
  LocalTransport late(hub);
  expect(!late.connect("local", 7777),
         "a policy answered for a server that no longer exists");
}

int main() {
  test_codec();
  test_snapshot_buffer_and_rate_gate();
  test_typed_codec();
  test_endpoint_and_connect_helpers();
  test_session_driver();
  test_local_transport();
  test_local_disconnect_peer();
  test_local_topology();
  test_testing_sequence_envelope();
  test_testing_fault_transport();
  test_local_capacity();
  expect(protocol_hash("slime-v1") == protocol_hash("slime-v1"),
         "protocol hash stable");
  expect(protocol_hash("slime-v1") != protocol_hash("slime-v2"),
         "protocol hash distinguishes labels");
  std::cout << "afterhours-online core tests passed\n";
  return 0;
}
