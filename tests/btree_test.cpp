#include "btree.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "posix_file.h"
#include "test_util.h"

namespace blackout {
namespace {

using Map = std::map<std::string, std::string>;

std::unique_ptr<BTree> open(const std::shared_ptr<MemoryDisk>& disk,
                            std::size_t capacity = BTree::kMinCapacity) {
  MemoryDirectory directory(disk);
  return std::make_unique<BTree>(directory, "tree", capacity);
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
  const auto tree = open(std::make_shared<MemoryDisk>());
  EXPECT_EQ(tree->get("a"), std::nullopt);
  EXPECT_FALSE(tree->remove("a"));
  EXPECT_EQ(scan_from(*tree, ""), Map{});
  EXPECT_EQ(tree->size(), 0u);
  EXPECT_EQ(tree->check().height, 1u);
}

TEST(BTreeTest, PutReplaceAndRemove) {
  const auto tree = open(std::make_shared<MemoryDisk>());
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

  const auto tree = open(std::make_shared<MemoryDisk>());
  std::size_t most_pages = 0;
  for (const auto& [insert_order, remove_order] :
       {std::pair{ascending, ascending}, std::pair{descending, shuffled},
        std::pair{shuffled, descending}, std::pair{ascending, shuffled}}) {
    for (const int i : insert_order) tree->put(number(i), "value " + number(i));
    const BTree::Shape full = tree->check();
    EXPECT_GE(full.height, 2u);
    EXPECT_EQ(tree->size(), static_cast<std::size_t>(kCount));
    for (const int i : ascending) ASSERT_EQ(tree->get(number(i)), "value " + number(i));

    for (const int i : remove_order) ASSERT_TRUE(tree->remove(number(i)));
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
  const auto tree = open(std::make_shared<MemoryDisk>());
  for (int i = 0; i < 200; ++i) tree->put(number(i), std::string(50, 'x'));
  ASSERT_EQ(tree->check().free_pages, 0u);
  for (int i = 0; i < 25; ++i) tree->remove(number(i));
  EXPECT_GE(tree->check().free_pages, 1u);
}

TEST(BTreeTest, ScanStartsAndStopsAnywhere) {
  const auto tree = open(std::make_shared<MemoryDisk>());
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
// between mostly adding and mostly removing, so the tree keeps growing and shrinking.
TEST_P(BTreeWorkloadTest, MatchesAReferenceMap) {
  const Workload& workload = GetParam();
  std::mt19937 random(workload.seed);
  std::vector<std::string> keys;
  for (int i = 0; i < workload.keys; ++i) {
    const std::size_t padding = random() % (workload.max_padding + 1);
    keys.push_back(number(static_cast<int>(random() % 1000000)) + std::string(padding, 'k'));
  }

  const auto disk = std::make_shared<MemoryDisk>();
  auto tree = open(disk);
  Map expected;
  std::size_t tallest = 0;
  for (int step = 1; step <= 40000; ++step) {
    const std::string& key = keys[random() % keys.size()];
    const bool growing = step / 5000 % 2 == 0;
    if (random() % 100 < (growing ? 80 : 20)) {
      const std::size_t limit = std::min(workload.max_value, BTree::kMaxEntrySize - key.size());
      const std::string value(random() % (limit + 1), static_cast<char>('a' + random() % 26));
      tree->put(key, value);
      expected[key] = value;
    } else {
      ASSERT_EQ(tree->remove(key), expected.erase(key) == 1);
    }

    const std::string& probe = keys[random() % keys.size()];
    const auto found = expected.find(probe);
    ASSERT_EQ(tree->get(probe),
              found == expected.end() ? std::nullopt : std::optional(found->second));

    if (step % 1000 == 0) {
      tallest = std::max(tallest, tree->check().height);
      ASSERT_EQ(tree->size(), expected.size());
      ASSERT_EQ(scan_from(*tree, ""), expected);
      if (step % 4000 == 0) {
        tree->flush();
        tree = open(disk, BTree::kMinCapacity + random() % 20);
      }
    }
  }
  EXPECT_GE(tallest, 2u);

  for (const auto& [key, value] : expected) ASSERT_TRUE(tree->remove(key));
  tree->check();
  EXPECT_EQ(scan_from(*tree, ""), Map{});
}

TEST(BTreeTest, KeepsDataAfterReopeningARealFile) {
  const TempDir dir;
  PosixDirectory directory(dir.path());
  {
    BTree tree(directory, "tree", 8);
    for (int i = 0; i < 2000; ++i) tree.put(number(i), "v");
    tree.flush();
  }
  const BTree tree(directory, "tree", 8);
  EXPECT_EQ(tree.size(), 2000u);
  EXPECT_EQ(tree.get(number(1234)), "v");
  tree.check();
}

TEST(BTreeTest, LimitsEntrySize) {
  const auto tree = open(std::make_shared<MemoryDisk>());
  const std::string half(BTree::kMaxEntrySize / 2, 'x');
  EXPECT_THROW(tree->put(half, half + "x"), std::length_error);
  EXPECT_THROW(tree->put(std::string(BTree::kMaxEntrySize + 1, 'x'), ""), std::length_error);
  tree->put(half, half);  // Still usable, and this fits exactly.
  EXPECT_EQ(tree->get(half), half);
}

TEST(BTreeTest, RefusesAndPreservesOtherFiles) {
  for (const std::string& other : {std::string("hi"), std::string(2 * kPageSize, 'x')}) {
    const auto disk = std::make_shared<MemoryDisk>();
    disk->data.assign(bytes(other).begin(), bytes(other).end());
    EXPECT_THROW(open(disk), std::runtime_error);
    EXPECT_EQ(text(disk->data), other);
  }
}

TEST(BTreeTest, RefusesTooLittleMemory) {
  EXPECT_THROW(open(std::make_shared<MemoryDisk>(), BTree::kMinCapacity - 1),
               std::invalid_argument);
}

TEST(BTreeTest, StopsAfterAFileError) {
  const auto disk = std::make_shared<MemoryDisk>();
  const auto tree = open(disk);
  disk->fail_writes = true;
  EXPECT_THROW(
      {
        for (int i = 0; i < 10000; ++i) tree->put(number(i), "value");
      },
      std::system_error);
  disk->fail_writes = false;
  EXPECT_THROW(tree->put("a", "b"), std::logic_error);
  EXPECT_THROW(tree->remove(number(0)), std::logic_error);
  EXPECT_THROW(tree->flush(), std::logic_error);
}

}  // namespace
}  // namespace blackout
