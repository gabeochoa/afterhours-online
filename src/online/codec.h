#pragma once

// Type byte + message. A message's serialize() archives fields only;
// decode requires exact exhaustion, so trailing bytes are rejected.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include "zpp_serialize.h"

namespace afterhours::online {

template <typename Enum>
  requires std::is_enum_v<Enum>
[[nodiscard]] inline std::optional<Enum>
peek_typed(std::span<const std::byte> bytes) {
  if (bytes.empty())
    return std::nullopt;
  return static_cast<Enum>(
      std::to_integer<std::underlying_type_t<Enum>>(bytes.front()));
}

template <typename Enum, typename Message>
  requires std::is_enum_v<Enum>
[[nodiscard]] inline std::vector<std::byte> encode_typed(Enum type,
                                                         Message &message) {
  std::vector<std::byte> bytes;
  auto out = make_wire_out(bytes);
  auto type_byte = static_cast<std::uint8_t>(type);
  (void)out(type_byte, message);
  return bytes;
}

template <typename Enum, typename Message>
  requires std::is_enum_v<Enum>
[[nodiscard]] inline std::optional<Message>
decode_typed(std::span<const std::byte> bytes, Enum expected) {
  if (peek_typed<Enum>(bytes) != expected)
    return std::nullopt;
  Message message{};
  auto in = make_wire_in(bytes);
  std::uint8_t type_byte = 0;
  if (zpp::bits::failure(in(type_byte, message)) ||
      in.position() != bytes.size())
    return std::nullopt;
  return message;
}

} // namespace afterhours::online
