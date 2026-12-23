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
    return std::make_unique<BufferPool>(std::make_unique<MemoryFile>(disk_), capacity);
  }

  // Writes pages 0 to `count` - 1 to the disk, each marked with its own number.
  void make_pages(PageId count) {
    const auto pool = open(count);
    for (PageId id = 0; id < count; ++id) mark(*pool, id, static_cast<int>(id));
    pool->flush();
    disk_->reads = disk_->writes = 0;
  }

  static void mark(BufferPool& pool, PageId id, int value) {
    pool.create(id).edit()[100] = static_cast<std::byte>(value);
  }
  static int marker(const BufferPool::Page& page) { return std::to_integer<int>(page.data()[100]); }

  std::shared_ptr<MemoryDisk> disk_ = std::make_shared<MemoryDisk>();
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

  const BufferPool::Page other = pool->fetch(1);
  EXPECT_THROW(pool->fetch(2), std::runtime_error);
}

TEST_F(BufferPoolTest, MovingAPageMovesThePin) {
  make_pages(3);
  const auto pool = open(1);
  std::optional<BufferPool::Page> first = pool->fetch(0);
  std::optional<BufferPool::Page> moved = std::move(*first);
  first.reset();
  EXPECT_THROW(pool->fetch(1), std::runtime_error);
  moved.reset();
  EXPECT_EQ(marker(pool->fetch(1)), 1);
}

TEST_F(BufferPoolTest, AssigningAPageReleasesTheOldOne) {
  make_pages(4);
  const auto pool = open(2);
  BufferPool::Page page = pool->fetch(0);
  page = pool->fetch(1);
  EXPECT_EQ(marker(page), 1);
  EXPECT_EQ(marker(pool->fetch(2)), 2);  // Possible only if page 0 is no longer pinned.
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
  disk_->fail_writes = true;
  EXPECT_THROW(pool->fetch(1), std::system_error);
  disk_->fail_writes = false;
  EXPECT_EQ(marker(pool->fetch(0)), 77);
  pool->flush();
  EXPECT_EQ(marker(open(1)->fetch(0)), 77);
}

TEST_F(BufferPoolTest, FlushWritesAndSyncs) {
  const auto pool = open(4);
  mark(*pool, 0, 5);
  mark(*pool, 1, 6);
  pool->flush();
  EXPECT_FALSE(disk_->unsynced_changes);
  EXPECT_EQ(marker(open(1)->fetch(1)), 6);
  const std::size_t writes = disk_->writes;
  pool->flush();
  EXPECT_EQ(disk_->writes, writes);  // Nothing changed since.
}

}  // namespace
}  // namespace blackout
