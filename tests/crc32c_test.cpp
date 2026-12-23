#include "crc32c.h"

#include <gtest/gtest.h>

#include <vector>

#include "test_util.h"

namespace blackout {
namespace {

// Published CRC-32C test values. The 32-byte ones are from RFC 3720, appendix B.4.
TEST(Crc32cTest, MatchesPublishedValues) {
  EXPECT_EQ(crc32c(bytes("123456789")), 0xE3069283u);
  EXPECT_EQ(crc32c(std::vector(32, std::byte{0x00})), 0x8A9136AAu);
  EXPECT_EQ(crc32c(std::vector(32, std::byte{0xFF})), 0x62A8AB43u);
  EXPECT_EQ(crc32c({}), 0u);
}

}  // namespace
}  // namespace blackout
