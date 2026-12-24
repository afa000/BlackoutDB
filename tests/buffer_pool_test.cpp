#include "buffer_pool.h"

#include <gtest/gtest.h>

#include <memory>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "test_util.h"

namespace blackout {
namespace {

class BufferPoolTest : public ::testing::Test {
 protected:
  std::unique_ptr<BufferPool> open(std::size_t capacity) {
    MemoryDirectory directory(disk_, log_);
    return std::make_unique<BufferPool>(directory, "pages", capacity);
  }

  // Writes pages 0 to `count` - 1 to the main file, each marked with its own number.
  void make_pages(PageId count) {
    const auto pool = open(count);
    for (PageId id = 0; id < count; ++id) mark(*pool, id, static_cast<int>(id));
    pool->commit();
    pool->checkpoint();
    disk_->reads = disk_->writes = log_->writes = 0;
  }

  static void mark(BufferPool& pool, PageId id, int value) {
    pool.create(id).edit()[100] = static_cast<std::byte>(value);
  }
  static int marker(const BufferPool::Page& page) { return std::to_integer<int>(page.data()[100]); }

  std::shared_ptr<MemoryDisk> disk_ = std::make_shared<MemoryDisk>();
  std::shared_ptr<MemoryDisk> log_ = std::make_shared<MemoryDisk>();
};

TEST_F(BufferPoolTest, KeepsPagesInMemory) {
  make_pages(3);
  const auto pool = open(3);
  for (int round = 0; round < 5; ++round) {
    for (PageId id = 0; id < 3; ++id) EXPECT_EQ(marker(pool->fetch(id)), static_cast<int>(id));
  }
  EXPECT_EQ(disk_->reads, 3u);
}

TEST_F(BufferPoolTest, EvictsTheLeastRecentlyUsedPage) {
  make_pages(4);
  const auto pool = open(3);
  for (const PageId id : {0u, 1u, 2u}) pool->fetch(id);
  pool->fetch(0);  // Page 1 is now the least recently used.
  pool->fetch(3);
  EXPECT_EQ(disk_->reads, 4u);
  for (const PageId id : {0u, 2u, 3u}) pool->fetch(id);
  EXPECT_EQ(disk_->reads, 4u);
  pool->fetch(1);
  EXPECT_EQ(disk_->reads, 5u);
}

TEST_F(BufferPoolTest, WritesOnlyChangedPagesWhenEvicting) {
  make_pages(3);
  const auto pool = open(1);
  pool->fetch(0);
  pool->fetch(1).edit()[100] = std::byte{77};
  pool->commit();
  EXPECT_EQ(disk_->writes, 0u);
  pool->fetch(2);
  EXPECT_EQ(disk_->writes, 1u);
  EXPECT_EQ(marker(pool->fetch(1)), 77);
}

TEST_F(BufferPoolTest, NeverEvictsAPinnedPage) {
  make_pages(4);
  const auto pool = open(2);
  const BufferPool::Page pinned = pool->fetch(0);
  std::optional<BufferPool::Page> second = pool->fetch(0);  // Pinned twice.
  second.reset();                                           // Still pinned once.
  for (const PageId id : {1u, 2u, 3u}) pool->fetch(id);
  EXPECT_EQ(pinned.id(), 0u);
  EXPECT_EQ(marker(pinned), 0);

  // With every page pinned, the pool has to grow.
  const BufferPool::Page other = pool->fetch(1);
  EXPECT_EQ(marker(pool->fetch(2)), 2);
  EXPECT_EQ(marker(pinned), 0);
  EXPECT_EQ(marker(other), 1);
}

// A page may not reach the main file before the log that contains it is safe.
TEST_F(BufferPoolTest, SyncsTheLogBeforeEvictingAPage) {
  make_pages(4);
  const auto pool = open(2);
  pool->fetch(0).edit()[100] = std::byte{77};
  pool->commit();
  EXPECT_TRUE(log_->unsynced_changes);
  disk_->fail_writes = true;  // Stops the eviction right after the point of interest.
  EXPECT_THROW(
      {
        for (const PageId id : {1u, 2u}) pool->fetch(id);
      },
      std::system_error);
  EXPECT_FALSE(log_->unsynced_changes);
}

TEST_F(BufferPoolTest, NeverWritesUncommittedChanges) {
  make_pages(8);
  const auto pool = open(2);
  for (PageId id = 0; id < 6; ++id) pool->fetch(id).edit()[100] = std::byte{77};
  for (PageId id = 0; id < 8; ++id) pool->fetch(id);
  EXPECT_EQ(disk_->writes, 0u);
  EXPECT_EQ(log_->writes, 0u);
  for (PageId id = 0; id < 6; ++id) EXPECT_EQ(marker(pool->fetch(id)), 77);
}

TEST_F(BufferPoolTest, RollbackRestoresTheLastCommit) {
  make_pages(4);
  const auto pool = open(4);
  pool->fetch(0).edit()[100] = std::byte{50};
  pool->commit();  // Page 0 is now in the log, but not in the main file.

  for (const int value : {60, 61}) {
    for (const PageId id : {0u, 1u}) pool->fetch(id).edit()[100] = static_cast<std::byte>(value);
    mark(*pool, 2, value);  // An existing page, cleared.
    mark(*pool, 9, value);  // A new page.
  }
  EXPECT_TRUE(pool->has_changes());
  pool->rollback();
  EXPECT_FALSE(pool->has_changes());
  EXPECT_EQ(marker(pool->fetch(0)), 50);
  EXPECT_EQ(marker(pool->fetch(1)), 1);
  EXPECT_EQ(marker(pool->fetch(2)), 2);
  EXPECT_THROW(pool->fetch(9), std::runtime_error);

  EXPECT_EQ(marker(open(1)->fetch(0)), 50);
}

// A page that was written to the main file and changed again must be written again.
TEST_F(BufferPoolTest, CheckpointWritesTheLatestVersion) {
  make_pages(2);
  const auto pool = open(2);
  for (const int value : {50, 60}) {
    pool->fetch(0).edit()[100] = static_cast<std::byte>(value);
    pool->commit();
    pool->checkpoint();
    EXPECT_FALSE(disk_->unsynced_changes);
    EXPECT_EQ(std::to_integer<int>(disk_->data[100]), value);
  }
  const std::size_t writes = disk_->writes;
  pool->checkpoint();
  EXPECT_EQ(disk_->writes, writes);  // Nothing changed since.
}

TEST_F(BufferPoolTest, MovingAPageMovesThePin) {
  make_pages(3);
  const auto pool = open(1);
  std::optional<BufferPool::Page> first = pool->fetch(0);
  std::optional<BufferPool::Page> moved = std::move(*first);
  first.reset();
  for (const PageId id : {1u, 2u}) pool->fetch(id);
  EXPECT_EQ(marker(*moved), 0);  // Still pinned, so it was not replaced.
  moved.reset();
  for (const PageId id : {1u, 2u}) pool->fetch(id);
  disk_->reads = 0;
  pool->fetch(0);
  EXPECT_EQ(disk_->reads, 1u);  // Evicted, so it was no longer pinned.
}

TEST_F(BufferPoolTest, AssigningAPageReleasesTheOldOne) {
  make_pages(4);
  const auto pool = open(2);
  BufferPool::Page page = pool->fetch(0);
  page = pool->fetch(1);
  EXPECT_EQ(marker(page), 1);
  pool->fetch(2);
  disk_->reads = 0;
  pool->fetch(0);
  EXPECT_EQ(disk_->reads, 1u);  // Evicted, so it was no longer pinned.
}

TEST_F(BufferPoolTest, CreateClearsAPageAlreadyInMemory) {
  make_pages(1);
  const auto pool = open(2);
  EXPECT_EQ(marker(pool->fetch(0)), 0);
  pool->fetch(0).edit()[200] = std::byte{9};
  EXPECT_EQ(pool->create(0).data()[200], std::byte{0});
}

TEST_F(BufferPoolTest, DetectsDamagedAndMissingPages) {
  make_pages(3);
  disk_->data[kPageSize + 100] ^= std::byte{1};
  disk_->data.resize(2 * kPageSize + 50);
  const auto pool = open(1);
  EXPECT_THROW(pool->fetch(1), std::runtime_error);  // One bit is wrong.
  EXPECT_THROW(pool->fetch(2), std::runtime_error);  // Cut short.
  EXPECT_THROW(pool->fetch(9), std::runtime_error);  // Beyond the end.
  EXPECT_EQ(marker(pool->fetch(0)), 0);              // The failures did not use up the only frame.
}

TEST_F(BufferPoolTest, KeepsAChangedPageIfWritingItFails) {
  make_pages(2);
  const auto pool = open(1);
  pool->fetch(0).edit()[100] = std::byte{77};
  pool->commit();
  disk_->fail_writes = true;
  EXPECT_THROW(pool->fetch(1), std::system_error);
  disk_->fail_writes = false;
  EXPECT_EQ(marker(pool->fetch(0)), 77);
  EXPECT_EQ(marker(open(1)->fetch(0)), 77);
}

}  // namespace
}  // namespace blackout
