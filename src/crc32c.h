#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace blackout {

// CRC-32C checksum. Detects accidental damage such as a half-finished write. It is not a defense
// against someone changing the data on purpose.
std::uint32_t crc32c(std::span<const std::byte> data);

}  // namespace blackout
