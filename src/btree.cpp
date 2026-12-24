#include "btree.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <stdexcept>
#include <utility>

#include "encoding.h"
#include "node.h"

namespace blackout {
namespace {

constexpr std::string_view kMagic = "BLKTREE1";
constexpr std::size_t kMagicOffset = 4;  // After the page checksum.
constexpr PageId kMetaPage = 0;

std::string encode_child(PageId id) {
  std::array<std::byte, 4> data{};
  write_u32(data, id);
  return {reinterpret_cast<const char*>(data.data()), data.size()};
}

}  // namespace

BTree::BTree(Directory& directory, std::string_view name, std::size_t capacity,
             std::uint64_t log_limit)
    : pool_(directory, name, capacity), log_limit_(log_limit) {
  if (pool_.file_empty()) {
    meta_ = {.root = 1, .pages = 2};
    Node(pool_.create(meta_.root).edit()).reset(NodeType::kLeaf, 0);
    sync(commit());
  } else {
    load_meta();
  }
}

BTree::Transaction::~Transaction() {
  if (tree_ != nullptr) tree_->rollback();
}

void BTree::Transaction::require_usable() const {
  if (tree_ == nullptr) throw std::logic_error("transaction is already committed");
  if (failed_) throw std::logic_error("transaction failed earlier and can only be undone");
}

void BTree::Transaction::put(std::string_view key, std::string_view value) {
  require_usable();
  // Checked separately so that adding the sizes cannot overflow.
  if (key.size() > kMaxEntrySize || value.size() > kMaxEntrySize - key.size()) {
    throw std::length_error("key and value are too large");
  }
  failed_ = true;  // Stays set if the change throws.
  tree_->put_entry(key, value);
  failed_ = false;
}

bool BTree::Transaction::remove(std::string_view key) {
  require_usable();
  failed_ = true;  // Stays set if the change throws.
  const bool removed = tree_->remove_entry(key);
  failed_ = false;
  return removed;
}

std::uint64_t BTree::Transaction::commit_without_sync() {
  require_usable();
  failed_ = true;  // Stays set if the commit throws.
  const std::uint64_t position = tree_->commit();
  tree_ = nullptr;
  lock_.unlock();
  return position;
}

void BTree::Transaction::commit() {
  require_usable();
  BTree& tree = *tree_;
  // The tree is unlocked during the sync. That is what lets commits of several threads share one.
  tree.sync(commit_without_sync());
}

// Waits for other threads and locks the tree.
std::unique_lock<std::recursive_mutex> BTree::lock() const {
  std::unique_lock lock(mutex_);
  pool_.require_healthy();
  return lock;
}

BTree::Transaction BTree::begin() {
  std::unique_lock guard = lock();
  require_no_transaction();
  // Done here and not at the end of a commit, so that a commit never throws after its changes are
  // already safe.
  if (pool_.log_size() > log_limit_) pool_.checkpoint();
  in_transaction_ = true;
  return Transaction(*this, std::move(guard));
}

void BTree::put(std::string_view key, std::string_view value) {
  Transaction transaction = begin();
  transaction.put(key, value);
  transaction.commit();
}

bool BTree::remove(std::string_view key) {
  Transaction transaction = begin();
  const bool removed = transaction.remove(key);
  transaction.commit();
  return removed;
}

void BTree::checkpoint() {
  const std::unique_lock guard = lock();
  require_no_transaction();
  pool_.checkpoint();
}

void BTree::require_no_transaction() const {
  if (in_transaction_) throw std::logic_error("a transaction is still open");
}

// Returns the log position that has to be synced to make the commit safe. If nothing changed, that
// still covers whatever the transaction has read.
std::uint64_t BTree::commit() {
  if (pool_.has_changes()) {
    save_meta();
    pool_.commit();
  }
  committed_meta_ = meta_;
  in_transaction_ = false;
  return pool_.log_position();
}

void BTree::rollback() noexcept {
  pool_.rollback();
  meta_ = committed_meta_;
  in_transaction_ = false;
}

void BTree::load_meta() {
  const BufferPool::Page page = pool_.fetch(kMetaPage);
  const auto data = page.data();
  if (!std::ranges::equal(data.subspan<kMagicOffset, kMagic.size()>(),
                          std::as_bytes(std::span(kMagic)))) {
    throw std::runtime_error("not a BlackoutDB tree");
  }
  meta_.root = read_u32(data.subspan<12, 4>());
  meta_.pages = read_u32(data.subspan<16, 4>());
  meta_.first_free = read_u32(data.subspan<20, 4>());
  meta_.entries = read_u32(data.subspan<24, 4>()) | std::uint64_t{read_u32(data.subspan<28, 4>())}
                                                        << 32;
  committed_meta_ = meta_;
}

void BTree::save_meta() {
  BufferPool::Page page = pool_.create(kMetaPage);
  const auto data = page.edit();
  std::ranges::copy(std::as_bytes(std::span(kMagic)), data.begin() + kMagicOffset);
  write_u32(data.subspan<12, 4>(), meta_.root);
  write_u32(data.subspan<16, 4>(), meta_.pages);
  write_u32(data.subspan<20, 4>(), meta_.first_free);
  write_u32(data.subspan<24, 4>(), static_cast<std::uint32_t>(meta_.entries));
  write_u32(data.subspan<28, 4>(), static_cast<std::uint32_t>(meta_.entries >> 32));
}

// Goes down from the root to the leaf where `key` belongs. If `path` is given, it receives the
// inner nodes passed on the way, starting with the root.
PageId BTree::find_leaf(std::string_view key, std::vector<Step>* path) const {
  PageId id = meta_.root;
  while (true) {
    const BufferPool::Page page = pool_.fetch(id);
    const NodeView node(page.data());
    if (node.type() == NodeType::kLeaf) return id;
    const std::size_t child = node.child_index(key);
    if (path != nullptr) path->push_back({id, child});
    id = node.child(child);
  }
}

std::uint64_t BTree::size() const {
  const std::unique_lock guard = lock();
  return meta_.entries;
}

std::optional<std::string> BTree::get(std::string_view key) const {
  const std::unique_lock guard = lock();
  const BufferPool::Page page = pool_.fetch(find_leaf(key));
  const NodeView leaf(page.data());
  const std::size_t i = leaf.lower_bound(key);
  if (i == leaf.count() || leaf.key(i) != key) return std::nullopt;
  return std::string(leaf.value(i));
}

void BTree::scan(std::string_view first_key, const Visitor& visit) const {
  const std::unique_lock guard = lock();
  PageId id = find_leaf(first_key);
  std::size_t i = NodeView(pool_.fetch(id).data()).lower_bound(first_key);
  while (id != 0) {
    const BufferPool::Page page = pool_.fetch(id);
    const NodeView leaf(page.data());
    for (; i < leaf.count(); ++i) {
      if (!visit(leaf.key(i), leaf.value(i))) return;
    }
    id = leaf.link();
    i = 0;
  }
}

void BTree::put_entry(std::string_view key, std::string_view value) {
  std::vector<Step> path;
  const PageId leaf_id = find_leaf(key, &path);
  std::size_t position = 0;
  {
    BufferPool::Page page = pool_.fetch(leaf_id);
    const NodeView leaf(page.data());
    position = leaf.lower_bound(key);
    if (position < leaf.count() && leaf.key(position) == key) {
      Node(page.edit()).erase(position);  // Replaced below with the new value.
    } else {
      ++meta_.entries;
    }
  }
  insert(std::move(path), leaf_id, position, std::string(key), std::string(value));
}

// Inserts an entry into a node. If it does not fit, splits the node in two and inserts an entry for
// the new node into the parent, which may have to split as well, and so on up to the root.
void BTree::insert(std::vector<Step> path, PageId id, std::size_t position, std::string key,
                   std::string value) {
  while (true) {
    BufferPool::Page page = pool_.fetch(id);
    if (NodeView(page.data()).fits(NodeView::space_for(key, value))) {
      Node(page.edit()).insert(position, key, value);
      return;
    }

    // Copy out all entries, with the new one in its place.
    Node left(page.edit());
    std::vector<std::pair<std::string, std::string>> entries;
    std::size_t total = 0;
    for (std::size_t i = 0; i <= left.count(); ++i) {
      if (i == position) entries.emplace_back(std::move(key), std::move(value));
      if (i < left.count()) entries.emplace_back(left.key(i), left.value(i));
    }
    for (const auto& [k, v] : entries) total += NodeView::space_for(k, v);

    // Divide by size, not by count, because entries can have very different sizes. No entry takes
    // more than about a quarter of a page, so both halves are sure to fit.
    std::size_t middle = 0;
    for (std::size_t size = 0; size < total / 2; ++middle) {
      size += NodeView::space_for(entries[middle].first, entries[middle].second);
    }

    BufferPool::Page right_page = allocate_page();
    Node right(right_page.edit());
    std::string separator = entries[middle].first;
    std::size_t first_right = middle;
    if (left.type() == NodeType::kLeaf) {
      right.reset(NodeType::kLeaf, left.link());
      left.reset(NodeType::kLeaf, right_page.id());
    } else {
      // In an inner node the middle entry moves up instead of being copied. Its child becomes the
      // first child of the new node.
      right.reset(NodeType::kInner,
                  read_u32(std::as_bytes(std::span(entries[middle].second)).first<4>()));
      left.reset(NodeType::kInner, left.link());
      ++first_right;
    }
    for (std::size_t i = 0; i < middle; ++i) {
      left.insert(i, entries[i].first, entries[i].second);
    }
    for (std::size_t i = first_right; i < entries.size(); ++i) {
      right.insert(i - first_right, entries[i].first, entries[i].second);
    }

    key = std::move(separator);
    value = encode_child(right_page.id());
    if (path.empty()) {
      // The root was split, so the tree gets a new root and becomes one level taller.
      BufferPool::Page root = allocate_page();
      Node node(root.edit());
      node.reset(NodeType::kInner, id);
      node.insert(0, key, value);
      meta_.root = root.id();
      return;
    }
    id = path.back().page;
    position = path.back().child;
    path.pop_back();
  }
}

bool BTree::remove_entry(std::string_view key) {
  std::vector<Step> path;
  const PageId leaf_id = find_leaf(key, &path);
  {
    BufferPool::Page page = pool_.fetch(leaf_id);
    const NodeView leaf(page.data());
    const std::size_t i = leaf.lower_bound(key);
    if (i == leaf.count() || leaf.key(i) != key) return false;
    Node(page.edit()).erase(i);
  }
  --meta_.entries;

  merge_small_nodes(std::move(path), leaf_id);
  return true;
}

// Goes up from a node that just lost an entry. While a node is less than half full, tries to merge
// it with a neighbor. A merge removes an entry from the parent, which may then be small as well.
//
// If neither neighbor has room, the node stays small. Many B+ trees move entries over from the
// neighbor instead, but with entries of different sizes that can make the parent overflow.
void BTree::merge_small_nodes(std::vector<Step> path, PageId id) {
  while (!path.empty()) {
    if (NodeView(pool_.fetch(id).data()).used() >= NodeView::kCapacity / 2) return;

    const Step step = path.back();
    path.pop_back();
    BufferPool::Page parent = pool_.fetch(step.page);
    const bool merged =
        (step.child > 0 && try_merge(parent, step.child - 1)) ||
        (step.child < NodeView(parent.data()).count() && try_merge(parent, step.child));
    if (!merged) return;

    if (path.empty() && NodeView(parent.data()).count() == 0) {
      // The root has only one child left, so that child becomes the root.
      meta_.root = NodeView(parent.data()).link();
      free_page(std::move(parent));
      return;
    }
    id = step.page;
  }
}

// Merges two neighboring children of `parent` into the left one, if everything fits in one page.
bool BTree::try_merge(BufferPool::Page& parent, std::size_t left_child) {
  const NodeView parent_view(parent.data());
  BufferPool::Page left_page = pool_.fetch(parent_view.child(left_child));
  BufferPool::Page right_page = pool_.fetch(parent_view.child(left_child + 1));
  const NodeView left_view(left_page.data());
  const NodeView right(right_page.data());

  const bool is_leaf = left_view.type() == NodeType::kLeaf;
  const std::string separator(parent_view.key(left_child));
  const std::string right_link = encode_child(right.link());
  const std::size_t separator_space = is_leaf ? 0 : NodeView::space_for(separator, right_link);
  if (!left_view.fits(right.used() + separator_space)) return false;

  Node left(left_page.edit());
  if (is_leaf) {
    left.set_link(right.link());
  } else {
    // The separator comes back down, to stand before the right node's first child.
    left.insert(left.count(), separator, right_link);
  }
  for (std::size_t i = 0; i < right.count(); ++i) {
    left.insert(left.count(), right.key(i), right.value(i));
  }
  Node(parent.edit()).erase(left_child);
  free_page(std::move(right_page));
  return true;
}

BufferPool::Page BTree::allocate_page() {
  if (meta_.first_free == 0) return pool_.create(meta_.pages++);
  BufferPool::Page page = pool_.fetch(meta_.first_free);
  meta_.first_free = NodeView(page.data()).link();
  return page;
}

void BTree::free_page(BufferPool::Page page) {
  Node(page.edit()).reset(NodeType::kFree, meta_.first_free);
  meta_.first_free = page.id();
}

// Verifies the rules the rest of the code depends on.
class BTree::Checker {
 public:
  explicit Checker(const BTree& tree) : tree_(tree), seen_(tree.meta_.pages, false) {}

  Shape run() {
    mark(kMetaPage);
    check_node(tree_.meta_.root, 1, std::nullopt, std::nullopt);
    require(entries_ == tree_.meta_.entries, "the entry count is wrong");

    for (std::size_t i = 0; i < leaves_.size(); ++i) {
      const PageId next = i + 1 < leaves_.size() ? leaves_[i + 1].first : 0;
      require(leaves_[i].second == next, "a leaf does not link to the next one");
    }

    Shape shape{.height = height_, .pages = tree_.meta_.pages, .free_pages = 0};
    for (PageId id = tree_.meta_.first_free; id != 0; ++shape.free_pages) {
      mark(id);
      const BufferPool::Page page = tree_.pool_.fetch(id);
      require(NodeView(page.data()).type() == NodeType::kFree, "a page in the free list is in use");
      id = NodeView(page.data()).link();
    }
    require(std::ranges::find(seen_, false) == seen_.end(), "a page is neither used nor free");
    return shape;
  }

 private:
  using Bound = std::optional<std::string>;

  static void require(bool condition, const char* message) {
    if (!condition) throw std::logic_error(message);
  }

  void mark(PageId id) {
    require(id < seen_.size(), "a link leads outside the file");
    require(!seen_[id], "a page is used twice");
    seen_[id] = true;
  }

  // Every key must be at least `low` and less than `high`.
  void check_node(PageId id, std::size_t depth, const Bound& low, const Bound& high) {
    mark(id);
    std::vector<std::string> keys;
    std::vector<PageId> children;
    {
      // Unpin the page before going deeper, so that a tall tree does not fill the buffer pool.
      const BufferPool::Page page = tree_.pool_.fetch(id);
      const NodeView node(page.data());
      require(node.type() == NodeType::kLeaf || node.type() == NodeType::kInner, "bad node type");
      for (std::size_t i = 0; i < node.count(); ++i) keys.emplace_back(node.key(i));
      if (node.type() == NodeType::kInner) {
        for (std::size_t i = 0; i <= node.count(); ++i) children.push_back(node.child(i));
      } else {
        leaves_.emplace_back(id, node.link());
        entries_ += node.count();
      }
    }

    for (std::size_t i = 0; i < keys.size(); ++i) {
      require(i == 0 || keys[i - 1] < keys[i], "keys are out of order");
      require(!low || *low <= keys[i], "a key is too small for its node");
      require(!high || keys[i] < *high, "a key is too large for its node");
    }
    if (children.empty()) {
      require(height_ == 0 || height_ == depth, "leaves are at different depths");
      height_ = depth;
    }
    for (std::size_t i = 0; i < children.size(); ++i) {
      check_node(children[i], depth + 1, i == 0 ? low : Bound(keys[i - 1]),
                 i == keys.size() ? high : Bound(keys[i]));
    }
  }

  const BTree& tree_;
  std::vector<bool> seen_;
  std::vector<std::pair<PageId, PageId>> leaves_;  // Page and link, in key order.
  std::uint64_t entries_ = 0;
  std::size_t height_ = 0;
};

BTree::Shape BTree::check() const {
  const std::unique_lock guard = lock();
  return Checker(*this).run();
}

}  // namespace blackout
