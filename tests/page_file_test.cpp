#include "page_file.h"

#include <gtest/gtest.h>

#include <memory>
#include <stdexcept>
#include <system_error>
#include <vector>

#include "test_util.h"

namespace blackout {
namespace {

class PageFileTest : public ::testing::Test {
 protected:
  PageFile open() {
    MemoryDirectory directory(disk_, log_);
    return PageFile(directory, "pages");
  }

  static std::vector<std::byte> page(int value) {
    return std::vector<std::byte>(kPageSize, static_cast<std::byte>(value));
  }

  static void commit(PageFile& file, const std::map<PageId, int>& values) {
    std::map<PageId, std::vector<std::byte>> data;
    PageFile::Pages pages;
    for (const auto& [id, value] : values) {
      data[id] = page(value);
      pages.emplace(id, std::span(data[id]).first<kPageSize>());
    }
    file.commit(pages);
    file.sync(file.log_position());
  }

  static int read(const PageFile& file, PageId id) {
    std::vector<std::byte> data(kPageSize);
    file.read(id, std::span(data).first<kPageSize>());
    EXPECT_EQ(data[100], data[kPageSize - 1]);
    return std::to_integer<int>(data[100]);
  }

  std::shared_ptr<MemoryDisk> disk_ = std::make_shared<MemoryDisk>();
  std::shared_ptr<MemoryDisk> log_ = std::make_shared<MemoryDisk>();
};

TEST_F(PageFileTest, CommitSyncsOnlyTheLog) {
  PageFile file = open();
  EXPECT_TRUE(file.empty());
  commit(file, {{0, 5}});
  EXPECT_FALSE(log_->unsynced_changes);
  EXPECT_TRUE(disk_->data.empty());
}

TEST_F(PageFileTest, OpeningCopiesTheLatestVersionsToTheMainFile) {
  {
    PageFile file = open();
    commit(file, {{0, 5}, {1, 6}, {3, 7}});
    commit(file, {{1, 8}});
  }
  const PageFile file = open();
  EXPECT_EQ(read(file, 0), 5);
  EXPECT_EQ(read(file, 1), 8);
  EXPECT_EQ(read(file, 3), 7);
  EXPECT_FALSE(disk_->unsynced_changes);
  EXPECT_EQ(file.log_size(), 8u);
}

TEST_F(PageFileTest, OpeningRepairsAHalfWrittenPage) {
  {
    PageFile file = open();
    commit(file, {{0, 5}, {1, 6}});
    std::vector<std::byte> data = page(6);
    file.write(1, std::span(data).first<kPageSize>(), file.log_position());
  }
  disk_->data.resize(kPageSize + 1000);
  EXPECT_EQ(read(open(), 1), 6);
}

TEST_F(PageFileTest, CheckpointSyncsAndClearsTheLog) {
  PageFile file = open();
  commit(file, {{0, 5}});
  std::vector<std::byte> data = page(5);
  file.write(0, std::span(data).first<kPageSize>(), file.log_position());
  EXPECT_TRUE(disk_->unsynced_changes);
  file.checkpoint();
  EXPECT_FALSE(disk_->unsynced_changes);
  EXPECT_FALSE(log_->unsynced_changes);
  EXPECT_EQ(log_->data.size(), 8u);
  EXPECT_EQ(read(open(), 0), 5);
}

TEST_F(PageFileTest, StopsAfterAFailedCheckpoint) {
  PageFile file = open();
  commit(file, {{0, 5}});
  disk_->fail_syncs = true;
  EXPECT_THROW(file.checkpoint(), std::system_error);
  disk_->fail_syncs = false;
  EXPECT_THROW(commit(file, {{0, 6}}), std::runtime_error);
  EXPECT_THROW(file.checkpoint(), std::runtime_error);
  EXPECT_EQ(read(open(), 0), 5);
}

TEST_F(PageFileTest, DetectsDamagedAndMissingPages) {
  {
    PageFile file = open();
    commit(file, {{0, 5}, {1, 6}, {2, 7}});
  }
  const PageFile file = open();
  disk_->data[kPageSize + 100] ^= std::byte{1};
  disk_->data.resize(2 * kPageSize + 50);
  EXPECT_THROW(read(file, 1), std::runtime_error);  // One bit is wrong.
  EXPECT_THROW(read(file, 2), std::runtime_error);  // Cut short.
  EXPECT_THROW(read(file, 9), std::runtime_error);  // Beyond the end.
  EXPECT_EQ(read(file, 0), 5);
}

TEST_F(PageFileTest, RefusesRecordsItCannotRead) {
  for (const std::size_t size : {std::size_t{0}, std::size_t{100}, kPageSize + 5}) {
    log_->data.clear();
    MemoryDirectory directory(disk_, log_);
    Log(directory, "pages.log", [](auto) {}).append(std::vector<std::byte>(size));
    EXPECT_THROW(open(), std::runtime_error);
    EXPECT_TRUE(disk_->data.empty());
  }
}

}  // namespace
}  // namespace blackout
