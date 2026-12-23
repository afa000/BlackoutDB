#include "sim_disk.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>

#include "test_util.h"

namespace blackout::sim {
namespace {

std::string contents(SimDisk& disk, const std::string& name) {
  const auto file = disk.open(name);
  std::string out(file->size(), '?');
  file->read_at(0, std::as_writable_bytes(std::span(out)));
  return out;
}

// Creates a disk holding a synced file "f" with the given contents.
std::unique_ptr<SimDisk> disk_with(std::uint64_t seed, std::string_view data) {
  auto disk = std::make_unique<SimDisk>(seed);
  const auto file = disk->open("f");
  disk->sync();
  file->write_at(0, bytes(data));
  file->sync();
  return disk;
}

// Collects every result a power failure can produce, over many seeds.
template <typename Action>
std::set<std::string> outcomes(std::string_view before, Action action) {
  std::set<std::string> results;
  for (std::uint64_t seed = 0; seed < 2000; ++seed) {
    const auto disk = disk_with(seed, before);
    action(*disk->open("f"));
    disk->restart(CrashKind::kPowerLoss);
    results.insert(contents(*disk, "f"));
  }
  return results;
}

TEST(SimDiskTest, SyncedDataAlwaysSurvives) {
  EXPECT_EQ(outcomes("safe", [](File&) {}), std::set<std::string>{"safe"});
}

TEST(SimDiskTest, UnsyncedOverwriteCanSurviveVanishOrTear) {
  const auto results = outcomes("aaaa", [](File& file) { file.write_at(0, bytes("BBBB")); });
  EXPECT_TRUE(results.contains("aaaa"));
  EXPECT_TRUE(results.contains("BBBB"));
  EXPECT_TRUE(results.contains("BBaa"));
  EXPECT_TRUE(results.contains("aaBB"));
  EXPECT_TRUE(results.contains("aBBa"));
}

TEST(SimDiskTest, UnsyncedWritesCanArriveOutOfOrder) {
  const auto results = outcomes("", [](File& file) {
    file.write_at(0, bytes("1"));
    file.write_at(1, bytes("2"));
  });
  EXPECT_TRUE(
      results.contains(std::string("\0"
                                   "2",
                                   2)));
  EXPECT_TRUE(results.contains("1"));
}

TEST(SimDiskTest, AFileCanGrowWithoutItsData) {
  const auto results = outcomes("x", [](File& file) { file.write_at(1, bytes("yy")); });
  EXPECT_TRUE(results.contains(std::string("x\0\0", 3)));
  // Leftover bytes from the disk, which are neither the old data, the new data nor zeros.
  EXPECT_TRUE(std::ranges::any_of(results, [](const std::string& result) {
    return result.size() == 3 && result[1] != 'y' && result[1] != '\0';
  }));
}

TEST(SimDiskTest, UnsyncedTruncateMayNotHappen) {
  const auto results = outcomes("abcd", [](File& file) { file.truncate(2); });
  EXPECT_EQ(results, (std::set<std::string>{"ab", "abcd"}));
}

TEST(SimDiskTest, FileCanVanishUntilItsNameIsSynced) {
  std::set<std::string> results;
  for (std::uint64_t seed = 0; seed < 100; ++seed) {
    SimDisk disk(seed);
    const auto file = disk.open("f");
    file->write_at(0, bytes("data"));
    file->sync();  // Saves the contents, but not the name.
    disk.restart(CrashKind::kPowerLoss);
    results.insert(contents(disk, "f"));
  }
  EXPECT_EQ(results, (std::set<std::string>{"", "data"}));
}

TEST(SimDiskTest, KilledProcessLosesNothingButPowerLossStillCan) {
  std::set<std::string> after_power_loss;
  for (std::uint64_t seed = 0; seed < 100; ++seed) {
    const auto disk = disk_with(seed, "old");
    disk->open("f")->write_at(0, bytes("new"));
    disk->restart(CrashKind::kProcessKill);
    ASSERT_EQ(contents(*disk, "f"), "new");
    disk->restart(CrashKind::kPowerLoss);
    after_power_loss.insert(contents(*disk, "f"));
  }
  EXPECT_TRUE(after_power_loss.contains("old"));
}

TEST(SimDiskTest, CrashesDuringTheChosenOperationAndStaysDown) {
  SimDisk disk(1);
  disk.crash_during(3);
  const auto file = disk.open("f");
  disk.sync();
  EXPECT_THROW(file->write_at(0, bytes("x")), Crashed);
  EXPECT_THROW(file->size(), Crashed);
  EXPECT_THROW(file->sync(), Crashed);
  EXPECT_THROW(disk.open("g"), Crashed);

  disk.restart(CrashKind::kProcessKill);
  EXPECT_THROW(file->size(), std::logic_error);  // Opened by a program that no longer exists.
  EXPECT_EQ(contents(disk, "f"), "x");
}

TEST(SimDiskTest, SameSeedGivesTheSameResult) {
  for (std::uint64_t seed = 0; seed < 50; ++seed) {
    std::optional<std::string> first;
    for (int attempt = 0; attempt < 2; ++attempt) {
      const auto disk = disk_with(seed, "before");
      disk->open("f")->write_at(3, bytes("a longer unsynced write"));
      disk->restart(CrashKind::kPowerLoss);
      const std::string result = contents(*disk, "f");
      if (!first) first = result;
      EXPECT_EQ(result, *first);
    }
  }
}

}  // namespace
}  // namespace blackout::sim
