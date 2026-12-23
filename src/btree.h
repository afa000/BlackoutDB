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

// A sorted key-value map kept in 4 KB pages on disk, with a fixed number of pages in memory.
//
// All entries are in the leaves, and each leaf links to the next one, so reading a range of keys
// does not go back up the tree.
//
// NOT safe from crashes yet. Changes reach the file when flush() is called or when a page is
// evicted, and a crash in between can leave the file damaged. Use Store for data that must survive.
//
// Not safe to use from several threads at once.
class BTree {
 public:
  // The largest key and value together. A quarter of a page, so that a split always works.
  static constexpr std::size_t kMaxEntrySize = 1000;
  static constexpr std::size_t kMinCapacity = 4;

  // Opens or creates the tree kept in the file `name`. `capacity` is how many pages to keep in
  // memory. Throws std::runtime_error, leaving the file unchanged, if it is not a BlackoutDB tree.
  BTree(Directory& directory, std::string_view name, std::size_t capacity);

  std::optional<std::string> get(std::string_view key) const;

  // If put() or remove() throws because of a file error, the change may be half done, so every
  // later change and flush() throws too.
  void put(std::string_view key, std::string_view value);
  bool remove(std::string_view key);  // Returns false if the key does not exist.

  // Calls `visit` for each entry from `first_key` on, in key order, until it returns false. The
  // views are valid only during the call, and `visit` must not change the tree.
  using Visitor = std::function<bool(std::string_view key, std::string_view value)>;
  void scan(std::string_view first_key, const Visitor& visit) const;

  // Writes all changes to the file. Not done automatically when a BTree is destroyed, because a
  // destructor has no good way to report a failure.
  void flush();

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
  void require_healthy() const;

  PageId find_leaf(std::string_view key, std::vector<Step>* path = nullptr) const;
  void insert(std::vector<Step> path, PageId page, std::size_t position, std::string key,
              std::string value);
  void merge_small_nodes(std::vector<Step> path, PageId page);
  bool try_merge(BufferPool::Page& parent, std::size_t left_child);

  BufferPool::Page allocate_page();
  void free_page(BufferPool::Page page);

  mutable BufferPool pool_;  // Reading can load pages, which does not change the tree.
  Meta meta_;
  bool failed_ = false;
};

}  // namespace blackout
