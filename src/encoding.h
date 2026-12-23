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

}  // namespace blackout
