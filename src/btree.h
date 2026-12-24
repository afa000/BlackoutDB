#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "buffer_pool.h"
#include "file.h"

namespace blackout {

// A sorted key-value map kept in 4 KB pages on disk, for data larger than memory.
//
// All entries are in the leaves, and each leaf links to the next one, so reading a range of keys
// does not go back up the tree.
//
// Changes are made in transactions. After a power failure, a transaction is there completely or not
// at all, and it is certainly there if commit() returned.
//
// Only one BTree may use a file at a time. Not safe to use from several threads at once.
class BTree {
 public:
  // The largest key and value together. A quarter of a page, so that a split always works.
  static constexpr std::size_t kMaxEntrySize = 1000;
  static constexpr std::uint64_t kDefaultLogLimit = 4 * 1024 * 1024;

  // Opens or creates the tree kept in the files `name` and `name`.log. `capacity` is how many pages
  // to keep in memory. Once the log is larger than `log_limit` bytes, the next transaction begins
  // with a checkpoint. Throws std::runtime_error, leaving the main file unchanged, if it is not a
  // BlackoutDB tree.
  BTree(Directory& directory, std::string_view name, std::size_t capacity,
        std::uint64_t log_limit = kDefaultLogLimit);

  // A group of changes. Destroying it without a successful commit() undoes all of them.
  class Transaction {
   public:
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;
    ~Transaction();

    // If put() or remove() fails partway, for example because a page cannot be read, the
    // transaction cannot be used or committed anymore.
    void put(std::string_view key, std::string_view value);
    bool remove(std::string_view key);  // Returns false if the key does not exist.

    // When this returns, the changes are on the storage device. If it throws, they are undone here,
    // but after a file error they may still appear when the tree is opened again.
    void commit();

   private:
    friend class BTree;
    explicit Transaction(BTree& tree) : tree_(&tree) {}
    void require_usable() const;

    BTree* tree_;  // Null once committed.
    bool failed_ = false;
  };

  // Only one transaction can be open at a time. Until it ends, its changes are visible through the
  // tree's reading functions.
  Transaction begin();

  // One change in a transaction of its own.
  void put(std::string_view key, std::string_view value);
  bool remove(std::string_view key);

  std::optional<std::string> get(std::string_view key) const;

  // Calls `visit` for each entry from `first_key` on, in key order, until it returns false. The
  // views are valid only during the call, and `visit` must not change the tree.
  using Visitor = std::function<bool(std::string_view key, std::string_view value)>;
  void scan(std::string_view first_key, const Visitor& visit) const;

  // Copies all committed changes from the log to the main file, and clears the log. This happens by
  // itself when needed. Closing the tree does not require it.
  void checkpoint();

  std::uint64_t size() const { return meta_.entries; }

  struct Shape {
    std::size_t height = 0;  // 1 if the root is a leaf.
    std::size_t pages = 0;   // Including page 0 and free pages.
    std::size_t free_pages = 0;
  };
  // Reads the whole tree and throws std::logic_error if any rule about its structure is broken.
  Shape check() const;

 private:
  // Stored in page 0.
  struct Meta {
    PageId root = 0;
    PageId pages = 0;
    PageId first_free = 0;  // Free pages form a list through their links. 0 means none.
    std::uint64_t entries = 0;
  };

  // An inner node on the way down to a leaf, and which of its children was followed.
  struct Step {
    PageId page = 0;
    std::size_t child = 0;
  };

  class Checker;

  void load_meta();
  void save_meta();
  void require_no_transaction() const;
  void put_entry(std::string_view key, std::string_view value);
  bool remove_entry(std::string_view key);
  void commit();
  void rollback() noexcept;

  PageId find_leaf(std::string_view key, std::vector<Step>* path = nullptr) const;
  void insert(std::vector<Step> path, PageId page, std::size_t position, std::string key,
              std::string value);
  void merge_small_nodes(std::vector<Step> path, PageId page);
  bool try_merge(BufferPool::Page& parent, std::size_t left_child);

  BufferPool::Page allocate_page();
  void free_page(BufferPool::Page page);

  mutable BufferPool pool_;  // Reading can load pages, which does not change the tree.
  std::uint64_t log_limit_;
  Meta meta_;
  Meta committed_meta_;  // For rollback().
  bool in_transaction_ = false;
};

}  // namespace blackout
