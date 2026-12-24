#include "log.h"

#include <gtest/gtest.h>

#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "test_util.h"

namespace blackout {
namespace {

using Records = std::vector<std::string>;

struct OpenLog {
  Records recovered;
  std::unique_ptr<Log> log;
};

OpenLog open(const std::shared_ptr<MemoryDisk>& disk) {
  OpenLog result;
  MemoryDirectory directory(disk);
  result.log = std::make_unique<Log>(directory, "log", [&](std::span<const std::byte> payload) {
    result.recovered.push_back(text(payload));
  });
  return result;
}

// Writes `records` to a new disk. If `ends` is given, it receives the file size after each one.
std::shared_ptr<MemoryDisk> disk_with(const Records& records, std::vector<std::size_t>* ends = {}) {
  auto disk = std::make_shared<MemoryDisk>();
  const OpenLog opened = open(disk);
  for (const std::string& record : records) {
    opened.log->append(bytes(record));
    if (ends != nullptr) ends->push_back(disk->data.size());
  }
  opened.log->sync();
  return disk;
}

// One record ends in zeros on purpose. If it is cut short there, recovery that filled in the
// missing bytes with zeros would compute a matching checksum and accept an incomplete record.
const Records kRecords = {"first", "", "the third record", std::string("\1\0\0\0", 4), "last"};

TEST(LogTest, NewLogIsEmptyAndSynced) {
  const auto disk = std::make_shared<MemoryDisk>();
  const OpenLog opened = open(disk);
  EXPECT_EQ(opened.recovered, Records{});
  EXPECT_EQ(opened.log->discarded_bytes(), 0u);
  EXPECT_EQ(text(disk->data), "BLKOUT01");
  EXPECT_FALSE(disk->unsynced_changes);
}

TEST(LogTest, ClearRemovesAllRecords) {
  const auto disk = disk_with(kRecords);
  {
    const OpenLog opened = open(disk);
    opened.log->clear();
    EXPECT_EQ(opened.log->size(), 8u);
    EXPECT_FALSE(disk->unsynced_changes);
    EXPECT_EQ(text(disk->data), "BLKOUT01");
    opened.log->append(bytes("new"));
  }
  EXPECT_EQ(open(disk).recovered, Records{"new"});
}

// Otherwise sync() could mistake a new record for an old one that is already safe.
TEST(LogTest, PositionsKeepGrowingAfterClear) {
  const auto disk = disk_with(kRecords);
  const OpenLog opened = open(disk);
  const std::uint64_t before = opened.log->position();
  opened.log->clear();
  EXPECT_EQ(opened.log->position(), before);
  opened.log->append(bytes("x"));
  EXPECT_GT(opened.log->position(), before);
  opened.log->sync();
  EXPECT_FALSE(disk->unsynced_changes);
}

TEST(LogTest, RecoversRecordsInOrder) {
  const auto disk = disk_with(kRecords);
  EXPECT_EQ(open(disk).recovered, kRecords);
}

TEST(LogTest, AppendsAfterRecoveredRecords) {
  const auto disk = disk_with({"one"});
  open(disk).log->append(bytes("two"));
  EXPECT_EQ(open(disk).recovered, (Records{"one", "two"}));
}

// A write can stop after any byte. Whatever the cut point, recovery must return exactly the records
// that were complete, and the log must work normally afterwards.
TEST(LogTest, RecoversFromACutAtEveryByte) {
  std::vector<std::size_t> ends;
  const auto original = disk_with(kRecords, &ends);

  for (std::size_t cut = 0; cut <= original->data.size(); ++cut) {
    SCOPED_TRACE("cut at byte " + std::to_string(cut));
    const auto disk = std::make_shared<MemoryDisk>(*original);
    disk->data.resize(cut);

    Records expected;
    for (std::size_t i = 0; i < ends.size() && ends[i] <= cut; ++i) expected.push_back(kRecords[i]);
    const OpenLog opened = open(disk);
    ASSERT_EQ(opened.recovered, expected);

    opened.log->append(bytes("new"));
    expected.push_back("new");
    ASSERT_EQ(open(disk).recovered, expected);
  }
}

// Damage to a record must never be returned as data. Everything before it must survive.
TEST(LogTest, DetectsEveryFlippedBit) {
  std::vector<std::size_t> ends;
  const auto original = disk_with(kRecords, &ends);

  for (std::size_t position = 8; position < original->data.size(); ++position) {
    for (int bit = 0; bit < 8; ++bit) {
      SCOPED_TRACE("byte " + std::to_string(position) + ", bit " + std::to_string(bit));
      const auto disk = std::make_shared<MemoryDisk>(*original);
      disk->data[position] ^= static_cast<std::byte>(1 << bit);

      Records expected;
      for (std::size_t i = 0; ends[i] <= position; ++i) expected.push_back(kRecords[i]);
      const OpenLog opened = open(disk);
      ASSERT_EQ(opened.recovered, expected);
      ASSERT_GT(opened.log->discarded_bytes(), 0u);
    }
  }
}

// After a blackout a file can have its new length but contain zeros where data never arrived.
TEST(LogTest, DoesNotMistakeZerosForRecords) {
  const auto disk = disk_with({"real"});
  disk->data.resize(disk->data.size() + 4096);
  const OpenLog opened = open(disk);
  EXPECT_EQ(opened.recovered, Records{"real"});
  EXPECT_EQ(opened.log->discarded_bytes(), 4096u);
}

// Recovery drops "bbbb" because it is damaged, and "cccc" because it comes later. A new record the
// same size as "bbbb" then ends exactly where the old "cccc" began. "cccc" must stay gone.
TEST(LogTest, DiscardedRecordsDoNotComeBack) {
  std::vector<std::size_t> ends;
  const auto disk = disk_with({"aaaa", "bbbb", "cccc"}, &ends);
  disk->data[ends[1] - 1] ^= std::byte{1};

  const OpenLog opened = open(disk);
  EXPECT_EQ(opened.recovered, Records{"aaaa"});
  opened.log->append(bytes("dddd"));
  EXPECT_EQ(open(disk).recovered, (Records{"aaaa", "dddd"}));
}

// A process can die after writing a record but before syncing it. The next process sees the record,
// and must make it safe before relying on it.
TEST(LogTest, RecoverySyncsRecordsTheLastProcessDidNot) {
  const auto disk = std::make_shared<MemoryDisk>();
  open(disk).log->append(bytes("never synced"));
  ASSERT_TRUE(disk->unsynced_changes);

  EXPECT_EQ(open(disk).recovered, Records{"never synced"});
  EXPECT_FALSE(disk->unsynced_changes);
}

TEST(LogTest, RestartsAnInterruptedCreation) {
  for (const std::string& partial :
       {std::string("BLK"), std::string("BLKO\0\0\0\0", 8), std::string("garbage!")}) {
    const auto disk = std::make_shared<MemoryDisk>();
    disk->data.assign(bytes(partial).begin(), bytes(partial).end());
    open(disk).log->append(bytes("works"));
    EXPECT_EQ(open(disk).recovered, Records{"works"});
  }
}

TEST(LogTest, RefusesAndPreservesOtherFiles) {
  for (const std::string& other : {std::string("a file that is not ours"),
                                   std::string("BLKOUT99 newer version"), std::string(100, '\0')}) {
    const auto disk = std::make_shared<MemoryDisk>();
    disk->data.assign(bytes(other).begin(), bytes(other).end());
    EXPECT_THROW(open(disk), std::runtime_error);
    EXPECT_EQ(text(disk->data), other);
  }
}

TEST(LogTest, StopsAfterAFailedWriteUntilReopened) {
  const auto disk = disk_with({"safe"});
  const OpenLog opened = open(disk);
  disk->fail_writes = true;
  EXPECT_THROW(opened.log->append(bytes("half written")), std::system_error);
  disk->fail_writes = false;
  EXPECT_THROW(opened.log->append(bytes("later")), std::runtime_error);
  EXPECT_NO_THROW(opened.log->sync());  // Everything before the failure was already safe.

  const OpenLog reopened = open(disk);
  EXPECT_EQ(reopened.recovered, Records{"safe"});
  EXPECT_NO_THROW(reopened.log->append(bytes("later")));
}

TEST(LogTest, StopsAfterAFailedSync) {
  const auto disk = std::make_shared<MemoryDisk>();
  const OpenLog opened = open(disk);
  opened.log->append(bytes("x"));
  disk->fail_syncs = true;
  EXPECT_THROW(opened.log->sync(), std::system_error);
  disk->fail_syncs = false;
  EXPECT_THROW(opened.log->sync(), std::runtime_error);
  EXPECT_THROW(opened.log->append(bytes("y")), std::runtime_error);
  EXPECT_THROW(opened.log->clear(), std::runtime_error);
}

TEST(LogTest, LimitsRecordSize) {
  const auto disk = std::make_shared<MemoryDisk>();
  const OpenLog opened = open(disk);
  EXPECT_THROW(opened.log->append(std::vector<std::byte>(Log::kMaxPayload + 1)), std::length_error);
  opened.log->append(std::vector<std::byte>(Log::kMaxPayload));  // Still usable, and this fits.
  const OpenLog reopened = open(disk);
  ASSERT_EQ(reopened.recovered.size(), 1u);
  EXPECT_EQ(reopened.recovered[0].size(), Log::kMaxPayload);
}

}  // namespace
}  // namespace blackout
