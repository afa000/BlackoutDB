#include "store.h"

#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <map>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>

#include "encoding.h"
#include "posix_file.h"
#include "test_util.h"

namespace blackout {
namespace {

std::unique_ptr<Store> open(const std::shared_ptr<MemoryDisk>& disk) {
  return std::make_unique<Store>(std::make_unique<MemoryFile>(disk));
}

std::unique_ptr<Store> open(const std::filesystem::path& path) {
  return std::make_unique<Store>(std::make_unique<PosixFile>(PosixFile::open(path)));
}

TEST(StoreTest, PutGetAndRemove) {
  const auto store = open(std::make_shared<MemoryDisk>());
  EXPECT_EQ(store->get("a"), std::nullopt);
  store->put("a", "1");
  store->put("a", "2");
  EXPECT_EQ(store->get("a"), "2");
  EXPECT_TRUE(store->remove("a"));
  EXPECT_EQ(store->get("a"), std::nullopt);
  EXPECT_FALSE(store->remove("a"));
}

TEST(StoreTest, AcceptsEmptyAndBinaryData) {
  const auto disk = std::make_shared<MemoryDisk>();
  const std::string binary("\0key\xFF", 5);
  {
    const auto store = open(disk);
    store->put("", "empty key");
    store->put("empty value", "");
    store->put(binary, binary);
  }
  const auto store = open(disk);
  EXPECT_EQ(store->get(""), "empty key");
  EXPECT_EQ(store->get("empty value"), "");
  EXPECT_EQ(store->get(binary), binary);
}

TEST(StoreTest, ChangesAreSyncedBeforeReturning) {
  const auto disk = std::make_shared<MemoryDisk>();
  const auto store = open(disk);
  store->put("a", "1");
  EXPECT_FALSE(disk->unsynced_changes);
  store->remove("a");
  EXPECT_FALSE(disk->unsynced_changes);
}

TEST(StoreTest, FailedPutIsNotVisible) {
  const auto disk = std::make_shared<MemoryDisk>();
  const auto store = open(disk);
  store->put("a", "old");
  disk->fail_syncs = true;
  EXPECT_THROW(store->put("a", "new"), std::system_error);
  EXPECT_EQ(store->get("a"), "old");
}

TEST(StoreTest, RefusesRecordsItCannotRead) {
  std::vector<std::byte> bad_key_length{std::byte{1}};
  append_u32(bad_key_length, 100);
  for (const std::vector<std::byte>& record :
       {std::vector<std::byte>{}, std::vector{std::byte{9}}, bad_key_length}) {
    const auto disk = std::make_shared<MemoryDisk>();
    Log(std::make_unique<MemoryFile>(disk), [](auto) {}).append(record);
    EXPECT_THROW(open(disk), std::runtime_error);
  }
}

// Does thousands of random operations, restarting now and then, and compares the store with a plain
// std::map after each restart.
TEST(StoreTest, MatchesAReferenceMapAcrossRestarts) {
  std::mt19937 random(20261222);  // Fixed seed, so a failure repeats.
  const auto disk = std::make_shared<MemoryDisk>();
  std::map<std::string, std::string> expected;
  auto store = open(disk);

  for (int step = 0; step < 5000; ++step) {
    const std::string key = "key" + std::to_string(random() % 50);
    const auto action = random() % 100;
    if (action < 60) {
      const std::string value(random() % 40, static_cast<char>('a' + random() % 26));
      store->put(key, value);
      expected[key] = value;
    } else if (action < 98) {
      ASSERT_EQ(store->remove(key), expected.erase(key) == 1);
    } else {
      store = open(disk);
      ASSERT_EQ(store->size(), expected.size());
      for (const auto& [k, v] : expected) ASSERT_EQ(store->get(k), v);
    }
  }
}

TEST(StoreTest, SurvivesRestartOnARealFile) {
  const TempDir dir;
  open(dir / "store")->put("city", "Hartford");
  EXPECT_EQ(open(dir / "store")->get("city"), "Hartford");
}

// This does NOT test power loss: the operating system survives and still writes the data to disk.
// It shows only that the store needs no clean shutdown.
TEST(StoreTest, SurvivesItsProcessBeingKilled) {
  const TempDir dir;
  const pid_t child = ::fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    const auto store = open(dir / "store");
    store->put("a", "1");
    store->put("b", "2");
    std::raise(SIGKILL);
  }
  int status = 0;
  ASSERT_EQ(::waitpid(child, &status, 0), child);
  ASSERT_TRUE(WIFSIGNALED(status));
  ASSERT_EQ(WTERMSIG(status), SIGKILL);

  const auto store = open(dir / "store");
  EXPECT_EQ(store->get("a"), "1");
  EXPECT_EQ(store->get("b"), "2");
}

}  // namespace
}  // namespace blackout
