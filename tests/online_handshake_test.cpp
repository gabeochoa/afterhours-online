// OG-19: Hello/Welcome/Bye over the real LocalTransport.
//   clang++ -std=c++23 -Wall -Wextra -Wpedantic -Werror \
//     tests/online_handshake_test.cpp -o online-handshake-test
#include "../src/online/handshake.h"
#include "../src/online/local.h"
#include "../src/online/serialize.h"

#include <cstdio>
#include <memory>
#include <string>
#include <variant>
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

enum class Side { Left, Right };
struct Hello {
  std::uint32_t version = 0;
  std::string name;
};
struct Welcome {
  PeerId peer = kInvalidPeer;
  Side side = Side::Left;
};

static std::vector<std::byte> encode_hello(const Hello &hello) {
  Writer writer;
  writer.u8('H');
  writer.u32(hello.version);
  writer.string(hello.name);
  return writer.bytes();
}

static std::vector<Event> drain(Transport &transport) {
  std::vector<Event> events;
  while (auto event = transport.poll())
    events.push_back(std::move(*event));
  return events;
}

static std::vector<Packet> packets(const std::vector<Event> &events) {
  std::vector<Packet> out;
  for (const auto &event : events)
    if (const auto *packet = std::get_if<Packet>(&event))
      out.push_back(*packet);
  return out;
}

int main() {
  auto hub = std::make_shared<LocalHub>();
  LocalTransport server(hub);
  check(server.listen(7777), "server listens");
  PeerBook<Side> book({Side::Left, Side::Right});
  int spawned = 0;
  HandshakeServer<Side, Hello, Welcome> handshake(
      book,
      {.decode_hello =
           [](std::span<const std::byte> bytes) -> std::optional<Hello> {
         Reader reader(bytes);
         if (reader.u8() != 'H')
           return std::nullopt;
         const auto version = reader.u32();
         const auto name = reader.string();
         if (!version || !name || !reader.exhausted())
           return std::nullopt;
         return Hello{*version, *name};
       },
       .validate = [](PeerId, const Hello &hello)
           -> std::optional<std::string> {
         if (hello.version != 3)
           return std::string("version mismatch");
         if (hello.name.empty())
           return std::string("name required");
         return std::nullopt;
       },
       .make_welcome =
           [](PeerId peer, Side side, const Hello &) {
             return Welcome{peer, side};
           },
       .encode_welcome =
           [](const Welcome &welcome) {
             Writer writer;
             writer.u8('W');
             writer.i32(welcome.peer);
             writer.u8(welcome.side == Side::Left ? 0 : 1);
             return writer.bytes();
           },
       .encode_bye =
           [](std::string_view reason) {
             Writer writer;
             writer.u8('B');
             writer.string(std::string(reason));
             return writer.bytes();
           },
       .on_welcomed =
           [&](PeerId, Side, const Hello &) { spawned++; }});

  auto connect = [&] {
    auto client = std::make_unique<LocalTransport>(hub);
    check(client->connect("local", 7777), "client connects");
    drain(server);
    drain(*client);
    return client;
  };
  auto say_hello = [&](LocalTransport &client, const std::vector<std::byte> &bytes) {
    check(client.send(kServerPeer, bytes, Channel::Reliable), "hello sent");
    const auto got = packets(drain(server));
    check(got.size() == 1, "server got one hello");
    return got.empty() ? HandshakeServer<Side, Hello, Welcome>::Result::Malformed
                       : handshake.handle_hello(server, got[0]);
  };
  using Result = HandshakeServer<Side, Hello, Welcome>::Result;

  auto a = connect();
  check(say_hello(*a, encode_hello({3, "Slime"})) == Result::Welcomed,
        "a good hello is welcomed");
  check(book.side_of(a->local_peer_id()) == Side::Left && spawned == 1,
        "with the first side, and the game told after the wire");
  {
    const auto got = packets(drain(*a));
    Reader reader(got.at(0).payload);
    check(reader.u8() == 'W' && reader.i32() == a->local_peer_id() &&
              reader.u8() == 0,
          "the welcome carries peer and side");
  }
  check(say_hello(*a, encode_hello({3, "Slime"})) == Result::Duplicate,
        "asking twice is a duplicate, not a second side");
  check(book.size() == 1 && spawned == 1 && packets(drain(*a)).size() == 1,
        "the same welcome is resent and nobody respawns");

  auto bad_version = connect();
  check(say_hello(*bad_version, encode_hello({2, "Old"})) == Result::Rejected,
        "validate refuses with a reason");
  {
    const auto events = drain(*bad_version);
    const auto got = packets(events);
    Reader reader(got.at(0).payload);
    check(reader.u8() == 'B' && reader.string() == "version mismatch",
          "the client can display why");
    check(std::holds_alternative<Disconnected>(events.back()),
          "and is dropped after the bye");
  }
  check(book.size() == 1, "a refusal took no slot");
  drain(server);

  auto hostile = connect();
  check(say_hello(*hostile, bytes_from("not a hello at all")) ==
            Result::Malformed,
        "hostile bytes are malformed, not a crash");
  check(book.size() == 1, "and take no slot");
  drain(*hostile);
  drain(server);

  auto b = connect();
  check(say_hello(*b, encode_hello({3, "Pumpkin"})) == Result::Welcomed &&
            book.side_of(b->local_peer_id()) == Side::Right,
        "the second side goes to the second good hello");
  drain(*b);

  auto third = connect();
  check(say_hello(*third, encode_hello({3, "Third"})) == Result::Full,
        "capacity is an answer");
  {
    const auto got = packets(drain(*third));
    Reader reader(got.at(0).payload);
    check(reader.u8() == 'B' && reader.string() == "server full",
          "spelled for the person, not a silent drop");
  }
  drain(server);

  // Disconnect frees the side for a rejoin, in the same seat.
  handshake.on_disconnected(a->local_peer_id());
  a->close();
  drain(server);
  auto rejoin = connect();
  check(say_hello(*rejoin, encode_hello({3, "Slime"})) == Result::Welcomed &&
            book.side_of(rejoin->local_peer_id()) == Side::Left,
        "a freed side is handed out again");
  check(handshake.welcomed_total() == 3 && handshake.duplicates() == 1 &&
            handshake.malformed() == 1 && handshake.rejected() == 1 &&
            handshake.full_refusals() == 1,
        "every outcome is counted for a HUD or a log");
  std::printf("  welcomed %llu, duplicate %llu, malformed %llu, rejected "
              "%llu, full %llu\n",
              (unsigned long long)handshake.welcomed_total(),
              (unsigned long long)handshake.duplicates(),
              (unsigned long long)handshake.malformed(),
              (unsigned long long)handshake.rejected(),
              (unsigned long long)handshake.full_refusals());

  std::printf("online_handshake_test: %d/%d checks passed\n",
              checks - failures, checks);
  return failures > 0 ? 1 : 0;
}
