#include "btree.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "node.h"
#include "page_file.h"
#include "posix_file.h"
#include "test_util.h"

namespace blackout {
namespace {

using Map = std::map<std::string, std::string>;

struct Disks {
  std::shared_ptr<MemoryDisk> main = std::make_shared<MemoryDisk>();
  std::shared_ptr<MemoryDisk> log = std::make_shared<MemoryDisk>();
};

std::unique_ptr<BTree> open(const Disks& disks, std::size_t capacity = 4,
                            std::uint64_t log_limit = BTree::kDefaultLogLimit) {
  MemoryDirectory directory(disks.main, disks.log);
  return std::make_unique<BTree>(directory, "tree", capacity, log_limit);
}

// Calls change(transaction, item) for every item, in transactions of 100 changes.
void in_batches(BTree& tree, const std::vector<int>& items, const auto& change) {
  for (std::size_t i = 0; i < items.size();) {
    BTree::Transaction transaction = tree.begin();
    for (const std::size_t end = std::min(i + 100, items.size()); i < end; ++i) {
      change(transaction, items[i]);
    }
    transaction.commit();
  }
}

Map scan_from(const BTree& tree, std::string_view first) {
  Map found;
  tree.scan(first, [&](std::string_view key, std::string_view value) {
    EXPECT_TRUE(found.empty() || found.rbegin()->first < key);
    found.emplace(key, value);
    return true;
  });
  return found;
}

std::string number(int i) {
  const std::string digits = std::to_string(i);
  return std::string(6 - digits.size(), '0') + digits;
}

TEST(BTreeTest, EmptyTree) {
  const auto tree = open(Disks{});
  EXPECT_EQ(tree->get("a"), std::nullopt);
  EXPECT_FALSE(tree->remove("a"));
  EXPECT_EQ(scan_from(*tree, ""), Map{});
  EXPECT_EQ(tree->size(), 0u);
  EXPECT_EQ(tree->check().height, 1u);
}

TEST(BTreeTest, PutReplaceAndRemove) {
  const auto tree = open(Disks{});
  tree->put("a", "1");
  tree->put("b", "2");
  tree->put("a", "a longer value");
  tree->put("", "");
  EXPECT_EQ(tree->size(), 3u);
  EXPECT_EQ(tree->get("a"), "a longer value");
  EXPECT_EQ(tree->get(""), "");
  EXPECT_TRUE(tree->remove("a"));
  EXPECT_FALSE(tree->remove("a"));
  EXPECT_EQ(scan_from(*tree, ""), (Map{{"", ""}, {"b", "2"}}));
}

// Fills the tree in different orders, reads everything back, then removes it all. A tree that
// shrinks properly ends as a single empty leaf, with every other page free to use again.
TEST(BTreeTest, GrowsAndShrinksCompletely) {
  constexpr int kCount = 5000;
  std::vector<int> ascending(kCount);
  for (int i = 0; i < kCount; ++i) ascending[static_cast<std::size_t>(i)] = i;
  std::vector<int> descending(ascending.rbegin(), ascending.rend());
  std::vector<int> shuffled = ascending;
  std::ranges::shuffle(shuffled, std::mt19937(7));

  const auto tree = open(Disks{});
  std::size_t most_pages = 0;
  for (const auto& [insert_order, remove_order] :
       {std::pair{ascending, ascending}, std::pair{descending, shuffled},
        std::pair{shuffled, descending}, std::pair{ascending, shuffled}}) {
    in_batches(*tree, insert_order, [](BTree::Transaction& transaction, int i) {
      transaction.put(number(i), "value " + number(i));
    });
    const BTree::Shape full = tree->check();
    EXPECT_GE(full.height, 2u);
    EXPECT_EQ(tree->size(), static_cast<std::size_t>(kCount));
    for (const int i : ascending) ASSERT_EQ(tree->get(number(i)), "value " + number(i));

    in_batches(*tree, remove_order, [](BTree::Transaction& transaction, int i) {
      ASSERT_TRUE(transaction.remove(number(i)));
    });
    const BTree::Shape empty = tree->check();
    EXPECT_EQ(empty.height, 1u);
    EXPECT_EQ(empty.free_pages, empty.pages - 2);
    if (most_pages != 0) {
      EXPECT_LE(empty.pages, most_pages * 3 / 2);  // Freed pages are reused.
    }
    most_pages = std::max(most_pages, empty.pages);
  }
}

// The first leaf has no left neighbor, so it must be able to merge with the one on its right.
TEST(BTreeTest, SmallFirstLeafMergesToTheRight) {
  const auto tree = open(Disks{});
  for (int i = 0; i < 200; ++i) tree->put(number(i), std::string(50, 'x'));
  ASSERT_EQ(tree->check().free_pages, 0u);
  for (int i = 0; i < 25; ++i) tree->remove(number(i));
  EXPECT_GE(tree->check().free_pages, 1u);
}

TEST(BTreeTest, ScanStartsAndStopsAnywhere) {
  const auto tree = open(Disks{});
  Map expected;
  const std::string value(50, 'x');  // Large enough to need several leaves.
  for (int i = 0; i < 300; ++i) {
    tree->put(number(2 * i), value);
    expected[number(2 * i)] = value;
  }
  for (int first = 0; first <= 601; ++first) {
    ASSERT_EQ(scan_from(*tree, number(first)),
              Map(expected.lower_bound(number(first)), expected.end()));
  }
  int visited = 0;
  tree->scan("", [&](auto, auto) { return ++visited < 200; });
  EXPECT_EQ(visited, 200);
}

struct Workload {
  const char* name;
  unsigned seed;
  int keys;                 // How many different keys there are.
  std::size_t max_padding;  // Extra random key length.
  std::size_t max_value;
};

class BTreeWorkloadTest : public ::testing::TestWithParam<Workload> {};

INSTANTIATE_TEST_SUITE_P(Sizes, BTreeWorkloadTest,
                         ::testing::Values(Workload{"SmallEntries", 1, 3000, 0, 20},
                                           Workload{"LargeValues", 2, 1000, 0, 990},
                                           Workload{"LargeKeys", 3, 1000, 990, 4},
                                           Workload{"MixedSizes", 4, 2000, 400, 500}),
                         [](const auto& test) { return test.param.name; });

// Does long random work with almost no memory, comparing the tree with a std::map. The mix switches
// between mostly adding and mostly removing, so the tree keeps growing and shrinking. Some
// transactions are undone, and reopening has to recover whatever is still in the log.
TEST_P(BTreeWorkloadTest, MatchesAReferenceMap) {
  const Workload& workload = GetParam();
  std::mt19937 random(workload.seed);
  std::vector<std::string> keys;
  for (int i = 0; i < workload.keys; ++i) {
    const std::size_t padding = random() % (workload.max_padding + 1);
    keys.push_back(number(static_cast<int>(random() % 1000000)) + std::string(padding, 'k'));
  }

  constexpr std::uint64_t kLogLimit = 256 * 1024;
  const Disks disks;
  auto tree = open(disks, 4, kLogLimit);
  Map expected;
  std::size_t tallest = 0;
  int step = 0;
  for (int round = 1; round <= 4000; ++round) {
    std::vector<std::pair<std::string, std::optional<std::string>>> old_values;
    {
      BTree::Transaction transaction = tree->begin();
      for (int i = 0; i < 10; ++i, ++step) {
        const std::string& key = keys[random() % keys.size()];
        const auto old = expected.find(key);
        old_values.emplace_back(key,
                                old == expected.end() ? std::nullopt : std::optional(old->second));

        const bool growing = step / 5000 % 2 == 0;
        if (random() % 100 < (growing ? 80 : 20)) {
          const std::size_t limit = std::min(workload.max_value, BTree::kMaxEntrySize - key.size());
          const std::string value(random() % (limit + 1), static_cast<char>('a' + random() % 26));
          transaction.put(key, value);
          expected[key] = value;
        } else {
          ASSERT_EQ(transaction.remove(key), expected.erase(key) == 1);
        }
        const std::string& probe = keys[random() % keys.size()];
        const auto found = expected.find(probe);
        ASSERT_EQ(tree->get(probe),
                  found == expected.end() ? std::nullopt : std::optional(found->second));
      }
      if (random() % 5 > 0) {
        transaction.commit();
        old_values.clear();
      }
    }
    for (; !old_values.empty(); old_values.pop_back()) {
      const auto& [key, value] = old_values.back();
      if (value) {
        expected[key] = *value;
      } else {
        expected.erase(key);
      }
    }

    if (round % 100 == 0) {
      if (round % 300 == 0) tree = open(disks, 1 + random() % 20, kLogLimit);
      tallest = std::max(tallest, tree->check().height);
      ASSERT_EQ(tree->size(), expected.size());
      ASSERT_EQ(scan_from(*tree, ""), expected);
    }
  }
  EXPECT_GE(tallest, 2u);
  EXPECT_LT(disks.log->data.size(), 2 * kLogLimit);

  for (const auto& [key, value] : expected) ASSERT_TRUE(tree->remove(key));
  tree->check();
  EXPECT_EQ(scan_from(*tree, ""), Map{});
}

TEST(BTreeTest, CommitsOrUndoesTransactions) {
  const Disks disks;
  {
    const auto tree = open(disks);
    tree->put("a", "1");
    {
      BTree::Transaction transaction = tree->begin();
      transaction.put("a", "2");
      transaction.put("b", "2");
      EXPECT_EQ(tree->get("b"), "2");
      EXPECT_EQ(tree->size(), 2u);
      EXPECT_THROW(tree->begin(), std::logic_error);
      EXPECT_THROW(tree->checkpoint(), std::logic_error);
    }  // Never committed.
    EXPECT_EQ(scan_from(*tree, ""), (Map{{"a", "1"}}));
    EXPECT_EQ(tree->size(), 1u);

    BTree::Transaction transaction = tree->begin();
    transaction.remove("a");
    transaction.put("c", "3");
    transaction.commit();
    EXPECT_FALSE(disks.log->unsynced_changes);
    EXPECT_THROW(transaction.put("d", "4"), std::logic_error);
    EXPECT_THROW(transaction.commit(), std::logic_error);
    tree->put("e", "5");  // The committed transaction is no longer in the way.
  }
  EXPECT_EQ(scan_from(*open(disks), ""), (Map{{"c", "3"}, {"e", "5"}}));
}

TEST(BTreeTest, DestroyingACommittedTransactionDoesNotUndoTheNextOne) {
  const auto tree = open(Disks{});
  auto first = std::unique_ptr<BTree::Transaction>(new BTree::Transaction(tree->begin()));
  first->put("a", "1");
  first->commit();
  BTree::Transaction second = tree->begin();
  second.put("b", "2");
  first.reset();
  second.commit();
  EXPECT_EQ(scan_from(*tree, ""), (Map{{"a", "1"}, {"b", "2"}}));
}

TEST(BTreeTest, CommitWithoutSyncIsSavedByALaterSync) {
  const Disks disks;
  const auto tree = open(disks);
  BTree::Transaction first = tree->begin();
  first.put("a", "1");
  const std::uint64_t position = first.commit_without_sync();
  EXPECT_TRUE(disks.log->unsynced_changes);
  EXPECT_EQ(tree->get("a"), "1");
  tree->sync(position);
  EXPECT_FALSE(disks.log->unsynced_changes);

  // Committing a transaction that only reads also saves what it could have read.
  BTree::Transaction second = tree->begin();
  second.put("b", "2");
  second.commit_without_sync();
  BTree::Transaction reader = tree->begin();
  EXPECT_EQ(tree->get("b"), "2");
  EXPECT_TRUE(disks.log->unsynced_changes);
  reader.commit();
  EXPECT_FALSE(disks.log->unsynced_changes);
}

TEST(BTreeTest, WritesNothingIfNothingChanged) {
  const Disks disks;
  const auto tree = open(disks);
  const std::size_t writes = disks.log->writes;
  EXPECT_FALSE(tree->remove("a"));
  EXPECT_EQ(disks.log->writes, writes);
}

TEST(BTreeTest, RefusesATransactionThatIsTooLarge) {
  const Disks disks;
  const auto tree = open(disks);
  tree->put("a", "1");
  {
    BTree::Transaction transaction = tree->begin();
    const std::string value(BTree::kMaxEntrySize - 6, 'x');  // At most 4 entries per page.
    for (int i = 0; i < 4 * static_cast<int>(PageFile::kMaxCommitPages); ++i) {
      transaction.put(number(i), value);
    }
    EXPECT_THROW(transaction.commit(), std::length_error);
  }
  tree->put("b", "2");
  EXPECT_EQ(scan_from(*tree, ""), (Map{{"a", "1"}, {"b", "2"}}));
  EXPECT_EQ(scan_from(*open(disks), ""), (Map{{"a", "1"}, {"b", "2"}}));
}

TEST(BTreeTest, KeepsDataAfterReopeningARealFile) {
  const TempDir dir;
  PosixDirectory directory(dir.path());
  {
    BTree tree(directory, "tree", 8);
    BTree::Transaction transaction = tree.begin();
    for (int i = 0; i < 2000; ++i) transaction.put(number(i), "v");
    transaction.commit();
  }
  const BTree tree(directory, "tree", 8);
  EXPECT_EQ(tree.size(), 2000u);
  EXPECT_EQ(tree.get(number(1234)), "v");
  tree.check();
}

TEST(BTreeTest, LimitsEntrySize) {
  const auto tree = open(Disks{});
  const std::string half(BTree::kMaxEntrySize / 2, 'x');
  EXPECT_THROW(tree->put(half, half + "x"), std::length_error);
  EXPECT_THROW(tree->put(std::string(BTree::kMaxEntrySize + 1, 'x'), ""), std::length_error);
  tree->put(half, half);  // Still usable, and this fits exactly.
  EXPECT_EQ(tree->get(half), half);
}

TEST(BTreeTest, RefusesAndPreservesOtherFiles) {
  for (const std::string& other : {std::string("hi"), std::string(2 * kPageSize, 'x')}) {
    const Disks disks;
    disks.main->data.assign(bytes(other).begin(), bytes(other).end());
    EXPECT_THROW(open(disks), std::runtime_error);
    EXPECT_EQ(text(disks.main->data), other);
  }

  // Intact pages, but not of a tree.
  const Disks disks;
  MemoryDirectory directory(disks.main, disks.log);
  BufferPool pool(directory, "tree", 1);
  pool.create(0).edit()[4] = std::byte{1};
  pool.commit();
  EXPECT_THROW(open(disks), std::runtime_error);
}

// If the log cannot be written, the tree cannot tell what is on the disk, so it stops working.
TEST(BTreeTest, StopsAfterAFailedCommit) {
  for (const bool fail_write : {true, false}) {
    const Disks disks;
    const auto tree = open(disks);
    tree->put("a", "old");
    (fail_write ? disks.log->fail_writes : disks.log->fail_syncs) = true;
    EXPECT_THROW(tree->put("a", "new"), std::system_error);
    disks.log->fail_writes = disks.log->fail_syncs = false;
    EXPECT_THROW(tree->put("a", "new"), std::runtime_error);
    EXPECT_THROW(tree->get("a"), std::runtime_error);
    EXPECT_THROW(scan_from(*tree, ""), std::runtime_error);

    const auto reopened = open(disks);
    if (fail_write) {
      EXPECT_EQ(reopened->get("a"), "old");  // Only half of the commit is there.
    }
    reopened->put("a", "newest");
    EXPECT_EQ(reopened->get("a"), "newest");
  }
}

// If the main file cannot be synced, the log is the only safe copy and must be kept.
TEST(BTreeTest, KeepsTheLogIfACheckpointFails) {
  const Disks disks;
  const auto tree = open(disks);
  tree->put("a", "1");
  const auto log = disks.log->data;
  disks.main->fail_syncs = true;
  EXPECT_THROW(tree->checkpoint(), std::system_error);
  disks.main->fail_syncs = false;
  EXPECT_THROW(tree->checkpoint(), std::runtime_error);
  EXPECT_THROW(tree->put("b", "2"), std::runtime_error);
  EXPECT_EQ(disks.log->data, log);

  disks.main->data.clear();  // The failed sync lost everything.
  EXPECT_EQ(open(disks)->get("a"), "1");
}

// A transaction that fails halfway can only be undone.
TEST(BTreeTest, UndoesAHalfFinishedChange) {
  const Disks disks;
  std::vector<int> items(400);
  for (std::size_t i = 0; i < items.size(); ++i) items[i] = static_cast<int>(i);
  {
    const auto tree = open(disks);
    in_batches(*tree, items, [](BTree::Transaction& transaction, int i) {
      transaction.put(number(i), std::string(50, 'x'));
    });
    tree->checkpoint();
  }
  // Damage the second leaf, which removing from the first one tries to merge with.
  const auto tree = open(disks);
  PageId second = 0;
  for (PageId id = 1; second == 0; ++id) {
    const auto page = std::span(disks.main->data).subspan(id * kPageSize).first<kPageSize>();
    const NodeView node(page);
    if (node.type() == NodeType::kLeaf && node.count() > 0 && node.key(0) == number(0)) {
      second = node.link();
    }
  }
  const auto second_page = std::span(disks.main->data).subspan(second * kPageSize);
  const std::string key_in_second(NodeView(second_page.first<kPageSize>()).key(0));
  second_page[2000] ^= std::byte{1};
  {
    BTree::Transaction transaction = tree->begin();
    transaction.put(number(0), "changed");
    EXPECT_THROW(transaction.put(key_in_second, "changed"), std::runtime_error);
    EXPECT_THROW(transaction.commit(), std::logic_error);
  }
  {
    BTree::Transaction transaction = tree->begin();
    EXPECT_THROW(
        {
          for (int i = 0; i < 100; ++i) transaction.remove(number(i));
        },
        std::runtime_error);
    EXPECT_THROW(transaction.put("a", "1"), std::logic_error);
    EXPECT_THROW(transaction.commit(), std::logic_error);
  }
  EXPECT_EQ(tree->size(), items.size());
  EXPECT_EQ(tree->get(number(0)), std::string(50, 'x'));
}

}  // namespace
}  // namespace blackout
