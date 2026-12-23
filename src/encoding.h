#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace blackout {

// Integers are stored lowest byte first on every machine, so a file can move between computers.

inline void append_u32(std::vector<std::byte>& out, std::uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    out.push_back(static_cast<std::byte>((value >> shift) & 0xFF));
  }
}

inline std::uint32_t read_u32(std::span<const std::byte, 4> in) {
  std::uint32_t value = 0;
  for (std::size_t i = 0; i < in.size(); ++i) {
    value |= std::to_integer<std::uint32_t>(in[i]) << (8 * i);
  }
  return value;
}

inline void write_u32(std::span<std::byte, 4> out, std::uint32_t value) {
  for (std::size_t i = 0; i < out.size(); ++i) {
    out[i] = static_cast<std::byte>((value >> (8 * i)) & 0xFF);
  }
}

inline std::uint16_t read_u16(std::span<const std::byte, 2> in) {
  return static_cast<std::uint16_t>(std::to_integer<unsigned>(in[0]) |
                                    std::to_integer<unsigned>(in[1]) << 8);
}

inline void write_u16(std::span<std::byte, 2> out, std::uint16_t value) {
  out[0] = static_cast<std::byte>(value & 0xFF);
  out[1] = static_cast<std::byte>(value >> 8);
}

}  // namespace blackout
