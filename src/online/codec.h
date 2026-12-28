#pragma once

// serialize() archives fields only; decode requires exact exhaustion.
// The type byte is one byte, so the enum must be too.

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include "zpp_serialize.h"

namespace afterhours::online {

template <typename Enum>
  requires std::is_enum_v<Enum> &&
           std::same_as<std::underlying_type_t<Enum>, std::uint8_t>
[[nodiscard]] inline std::optional<Enum>
peek_typed(std::span<const std::byte> bytes) {
  if (bytes.empty())
    return std::nullopt;
  return static_cast<Enum>(
      std::to_integer<std::underlying_type_t<Enum>>(bytes.front()));
}

template <typename Enum, typename Message>
  requires std::is_enum_v<Enum> &&
           std::same_as<std::underlying_type_t<Enum>, std::uint8_t>
[[nodiscard]] inline std::vector<std::byte> encode_typed(Enum type,
                                                         Message &message) {
  std::vector<std::byte> bytes;
  auto out = make_wire_out(bytes);
  auto type_byte = static_cast<std::uint8_t>(type);
  (void)out(type_byte, message);
  return bytes;
}

template <typename Enum, typename Message>
  requires std::is_enum_v<Enum> &&
           std::same_as<std::underlying_type_t<Enum>, std::uint8_t>
[[nodiscard]] inline std::optional<Message>
decode_typed(std::span<const std::byte> bytes, Enum expected) {
  if (peek_typed<Enum>(bytes) != expected)
    return std::nullopt;
  // Bytes off the wire are not a reason to unwind a game loop: a bad
  // container length reads as malformed, never as an exception. The
  // archive's allocation limit (zpp_serialize.h) bounds it first.
  try {
    Message message{};
    auto in = make_wire_in(bytes);
    std::uint8_t type_byte = 0;
    if (zpp::bits::failure(in(type_byte, message)) ||
        in.position() != bytes.size())
      return std::nullopt;
    return message;
  } catch (...) {
    return std::nullopt;
  }
}

}
