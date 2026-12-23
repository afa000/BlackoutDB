#include "node.h"

#include <gtest/gtest.h>

#include <array>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace blackout {
namespace {

TEST(NodeTest, FindsEntriesAndChildren) {
  std::array<std::byte, kPageSize> page{};
  Node node(page);
  node.reset(NodeType::kInner, 7);
  const auto child = [](char id) { return std::string{id, 0, 0, 0}; };
  node.insert(0, "m", child(9));
  node.insert(0, "f", child(8));

  EXPECT_EQ(node.lower_bound("a"), 0u);
  EXPECT_EQ(node.lower_bound("f"), 0u);
  EXPECT_EQ(node.lower_bound("g"), 1u);
  EXPECT_EQ(node.lower_bound("z"), 2u);

  EXPECT_EQ(node.child(node.child_index("a")), 7u);
  EXPECT_EQ(node.child(node.child_index("f")), 8u);  // A child includes its own key.
  EXPECT_EQ(node.child(node.child_index("g")), 8u);
  EXPECT_EQ(node.child(node.child_index("z")), 9u);
}

TEST(NodeTest, CanBeFilledCompletely) {
  std::array<std::byte, kPageSize> page{};
  Node node(page);
  node.reset(NodeType::kLeaf, 0);
  // Four entries that use every byte after the header.
  const std::string value(NodeView::kCapacity / 4 - 2 - 4 - 1, 'v');
  for (const char* key : {"a", "b", "c", "d"}) {
    ASSERT_TRUE(node.fits(NodeView::space_for(key, value)));
    node.insert(node.count(), key, value);
  }
  EXPECT_EQ(node.used(), NodeView::kCapacity);
  EXPECT_FALSE(node.fits(1));
  for (std::size_t i = 0; i < 4; ++i) EXPECT_EQ(node.value(i), value);
}

// Inserts and erases entries of random sizes, comparing with a plain vector after every change.
TEST(NodeTest, MatchesAReferenceVector) {
  std::mt19937 random(1);
  std::array<std::byte, kPageSize> page{};
  Node node(page);
  node.reset(NodeType::kLeaf, 42);
  std::vector<std::pair<std::string, std::string>> expected;

  for (int step = 0; step < 20000; ++step) {
    const std::string key(random() % 60, static_cast<char>('a' + random() % 26));
    const std::string value(random() % 300, static_cast<char>('A' + random() % 26));
    const std::size_t space = NodeView::space_for(key, value);
    if (random() % 2 == 0 && node.fits(space)) {
      const std::size_t i = random() % (expected.size() + 1);
      node.insert(i, key, value);
      expected.insert(expected.begin() + static_cast<std::ptrdiff_t>(i), {key, value});
    } else if (!expected.empty()) {
      const std::size_t i = random() % expected.size();
      node.erase(i);
      expected.erase(expected.begin() + static_cast<std::ptrdiff_t>(i));
    }

    std::size_t used = 0;
    ASSERT_EQ(node.count(), expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
      ASSERT_EQ(node.key(i), expected[i].first);
      ASSERT_EQ(node.value(i), expected[i].second);
      used += NodeView::space_for(expected[i].first, expected[i].second);
    }
    ASSERT_EQ(node.used(), used);
    ASSERT_EQ(node.link(), 42u);
  }
}

}  // namespace
}  // namespace blackout
