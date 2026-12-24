// Tests with several threads. They matter most in the build with ThreadSanitizer, which reports two
// threads using the same memory without a lock even if nothing went wrong this time.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "btree.h"
#include "log.h"
#include "posix_file.h"
#include "test_util.h"

namespace blackout {
namespace {

// Real files, except that every sync of the log calls a function first.
class HookedDirectory final : public Directory {
 public:
  HookedDirectory(const TempDir& dir, std::function<void()> before_sync)
      : directory_(dir.path()), before_sync_(std::move(before_sync)) {}

  std::unique_ptr<File> open(std::string_view name) override {
    auto file = directory_.open(name);
    if (!name.ends_with(".log")) return file;
    return std::make_unique<HookedFile>(std::move(file), before_sync_);
  }
  void sync() override { directory_.sync(); }

 private:
  class HookedFile final : public File {
   public:
    HookedFile(std::unique_ptr<File> file, std::function<void()> before_sync)
        : file_(std::move(file)), before_sync_(std::move(before_sync)) {}

    std::size_t read_at(std::uint64_t offset, std::span<std::byte> out) const override {
      return file_->read_at(offset, out);
    }
    void write_at(std::uint64_t offset, std::span<const std::byte> data) override {
      file_->write_at(offset, data);
    }
    void sync() override {
      before_sync_();
      file_->sync();
    }
    void truncate(std::uint64_t size) override { file_->truncate(size); }
    std::uint64_t size() const override { return file_->size(); }

   private:
    std::unique_ptr<File> file_;
    std::function<void()> before_sync_;
  };

  PosixDirectory directory_;
  std::function<void()> before_sync_;
};

// Holds the first sync until two more records were added. One more sync must then save both of
// them, and the first sync must not count for them, because it had already begun.
TEST(ConcurrencyTest, OneSyncSavesEveryoneWhoIsWaiting) {
  const TempDir dir;
  std::atomic<int> syncs = 0;
  std::atomic<bool> hold = false;
  std::promise<void> first_started;
  std::promise<void> release_first;
  HookedDirectory directory(dir, [&] {
    ++syncs;
    if (hold.exchange(false)) {
      first_started.set_value();
      release_first.get_future().wait();
    }
  });
  Log log(directory, "test.log", [](auto) {});
  syncs = 0;

  hold = true;
  log.append(bytes("a"));
  std::jthread first([&log, position = log.position()] { log.sync(position); });
  first_started.get_future().wait();

  std::vector<std::jthread> others;
  for (const char* record : {"b", "c"}) log.append(bytes(record));
  for (int i = 0; i < 2; ++i) {
    others.emplace_back([&log, position = log.position()] { log.sync(position); });
  }
  release_first.set_value();
  first.join();
  others.clear();  // Waits for both.
  EXPECT_EQ(syncs, 2);
}

TEST(ConcurrencyTest, CommitsFromManyThreadsShareSyncs) {
  constexpr int kThreads = 8;
  constexpr int kCommits = 50;
  const TempDir dir;
  std::atomic<int> syncs = 0;
  HookedDirectory directory(dir, [&] {
    ++syncs;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  });
  {
    BTree tree(directory, "tree", 16);
    std::vector<std::jthread> threads;
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&tree, t] {
        for (int i = 0; i < kCommits; ++i) {
          tree.put(std::to_string(t) + "/" + std::to_string(i), std::to_string(i));
        }
      });
    }
    threads.clear();
    EXPECT_LT(syncs, kThreads * kCommits / 2);
  }
  const BTree tree(directory, "tree", 16);
  tree.check();
  EXPECT_EQ(tree.size(), static_cast<std::uint64_t>(kThreads * kCommits));
  for (int t = 0; t < kThreads; ++t) {
    for (int i = 0; i < kCommits; ++i) {
      ASSERT_EQ(tree.get(std::to_string(t) + "/" + std::to_string(i)), std::to_string(i));
    }
  }
}

// These two tests call every function that may be used while other threads work. ThreadSanitizer
// then reports any that forgets to lock.
TEST(ConcurrencyTest, LogFunctionsCanOverlap) {
  const TempDir dir;
  PosixDirectory directory(dir.path());
  Log log(directory, "test.log", [](auto) {});
  std::vector<std::jthread> threads;
  threads.emplace_back([&log] {
    for (int i = 1; i <= 100; ++i) {
      log.append(bytes("record"));
      if (i % 10 == 0) {
        log.sync();
        log.clear();
      }
    }
  });
  for (int t = 0; t < 2; ++t) {
    threads.emplace_back([&log] {
      std::uint64_t last = 0;
      for (int i = 0; i < 200; ++i) {
        const std::uint64_t position = log.position();
        EXPECT_GE(position, last);
        last = position;
        log.sync(position);
        EXPECT_GE(log.size(), 8u);
        log.require_healthy();
      }
    });
  }
}

TEST(ConcurrencyTest, TreeFunctionsCanOverlap) {
  const TempDir dir;
  PosixDirectory directory(dir.path());
  BTree tree(directory, "tree", 4);
  std::vector<std::jthread> threads;
  threads.emplace_back([&tree] {
    for (int i = 0; i < 100; ++i) tree.put(std::to_string(i % 20), std::string(500, 'x'));
  });
  threads.emplace_back([&tree] {
    for (int i = 0; i < 100; ++i) tree.remove(std::to_string(i % 20));
  });
  threads.emplace_back([&tree] {
    for (int i = 0; i < 100; ++i) tree.get(std::to_string(i % 20));
  });
  threads.emplace_back([&tree] {
    for (int i = 0; i < 100; ++i) EXPECT_LE(tree.size(), 20u);
  });
  threads.emplace_back([&tree] {
    for (int i = 0; i < 100; ++i) tree.check();
  });
  threads.emplace_back([&tree] {
    for (int i = 0; i < 20; ++i) tree.checkpoint();
  });
}

// Threads move money between accounts while others add everything up. Nobody may ever see a
// transfer that is half done. With one page of cache and a small log, pages are evicted and
// checkpoints happen while other threads still wait for their commits.
TEST(ConcurrencyTest, NobodySeesHalfATransaction) {
  constexpr int kAccounts = 60;
  constexpr int kStart = 100;
  const TempDir dir;
  PosixDirectory directory(dir.path());
  // Long keys spread the accounts over many pages.
  const auto account = [](unsigned i) { return std::to_string(1000 + i) + std::string(500, 'k'); };
  const auto total = [](const BTree& tree) {
    int sum = 0;
    tree.scan("", [&](std::string_view, std::string_view value) {
      sum += std::stoi(std::string(value));
      return true;
    });
    return sum;
  };
  {
    BTree tree(directory, "tree", 1, 64 * 1024);
    {
      BTree::Transaction setup = tree.begin();
      for (unsigned i = 0; i < kAccounts; ++i) setup.put(account(i), std::to_string(kStart));
      setup.commit();
    }
    std::vector<std::jthread> threads;
    for (unsigned t = 0; t < 4; ++t) {
      threads.emplace_back([&, t] {
        std::mt19937 random(t);
        for (int i = 0; i < 150; ++i) {
          const std::string from = account(static_cast<unsigned>(random() % kAccounts));
          const std::string to = account(static_cast<unsigned>(random() % kAccounts));
          BTree::Transaction transfer = tree.begin();
          transfer.put(from, std::to_string(std::stoi(*tree.get(from)) - 1));
          transfer.put(to, std::to_string(std::stoi(*tree.get(to)) + 1));
          if (random() % 5 > 0) transfer.commit();
        }
      });
    }
    for (int t = 0; t < 2; ++t) {
      threads.emplace_back([&] {
        for (int i = 0; i < 100; ++i) EXPECT_EQ(total(tree), kAccounts * kStart);
      });
    }
    threads.clear();
    tree.check();
  }
  const BTree tree(directory, "tree", 1);
  EXPECT_EQ(total(tree), kAccounts * kStart);
}

// When a sync fails, every thread that was waiting has to be told. Commits that were reported as
// saved must still be there afterwards.
TEST(ConcurrencyTest, AFailedSyncStopsAllThreads) {
  constexpr int kThreads = 6;
  const TempDir dir;
  std::atomic<int> syncs = 0;
  std::vector<int> saved(kThreads, 0);
  {
    HookedDirectory directory(dir, [&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      if (++syncs == 20) throw std::system_error(EIO, std::generic_category(), "fsync");
    });
    BTree tree(directory, "tree", 16);
    std::vector<std::jthread> threads;
    for (int t = 0; t < kThreads; ++t) {
      threads.emplace_back([&tree, &count = saved[static_cast<std::size_t>(t)], t] {
        EXPECT_THROW(
            {
              for (int i = 0; i < 10000; ++i) {
                tree.put(std::to_string(t) + "/" + std::to_string(i), "x");
                ++count;
              }
            },
            std::runtime_error);
      });
    }
    threads.clear();
  }
  PosixDirectory directory(dir.path());
  const BTree tree(directory, "tree", 16);
  tree.check();
  for (int t = 0; t < kThreads; ++t) {
    EXPECT_GT(saved[static_cast<std::size_t>(t)], 0);
    for (int i = 0; i < saved[static_cast<std::size_t>(t)]; ++i) {
      ASSERT_TRUE(tree.get(std::to_string(t) + "/" + std::to_string(i)).has_value());
    }
  }
}

}  // namespace
}  // namespace blackout
