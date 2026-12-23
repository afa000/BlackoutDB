#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "buffer_pool.h"
#include "encoding.h"

namespace blackout {

// How one page stores a node of the B+ tree. Entries stay sorted by key.
//
//   bytes 0-3    checksum, managed by BufferPool
//   byte  4      node type
//   bytes 6-7    number of entries
//   bytes 8-9    where the entry data begins
//   bytes 12-15  link: the next leaf, or an inner node's first child
//   bytes 16-    one 2-byte slot per entry, in key order, giving the position of its data
//   ...          free space
//   end of page  entry data, added from the end toward the slots
//
//   entry data:  key length (2 bytes)  value length (2 bytes)  key  value
//
// Entries have different sizes, but slots do not. That allows binary search, and inserting in the
// middle moves only slots.
//
// In an inner node, each value is a child's page number. That child holds the keys from this
// entry's key up to the next one. Keys before the first entry are in the link child.

enum class NodeType : std::uint8_t { kLeaf = 1, kInner = 2, kFree = 3 };

// Reads a node.
class NodeView {
 public:
  static constexpr std::size_t kHeaderSize = 16;
  static constexpr std::size_t kCapacity = kPageSize - kHeaderSize;

  explicit NodeView(std::span<const std::byte, kPageSize> page) : page_(page) {}

  NodeType type() const { return static_cast<NodeType>(page_[4]); }
  std::size_t count() const { return u16(6); }
  PageId link() const { return read_u32(page_.subspan<12, 4>()); }

  std::string_view key(std::size_t i) const { return text(slot(i) + 4, u16(slot(i))); }
  std::string_view value(std::size_t i) const {
    return text(slot(i) + 4 + u16(slot(i)), u16(slot(i) + 2));
  }

  // The first entry whose key is not less than `key`, or count() if there is none.
  std::size_t lower_bound(std::string_view key) const;

  // Inner nodes only. Child 0 is the link, and child i comes from entry i - 1.
  PageId child(std::size_t i) const;
  // Which child holds `key`.
  std::size_t child_index(std::string_view key) const;

  // Space taken by an entry, including its slot.
  static std::size_t space_for(std::string_view key, std::string_view value) {
    return 2 + 4 + key.size() + value.size();
  }
  std::size_t used() const { return kCapacity - (data_start() - kHeaderSize - 2 * count()); }
  bool fits(std::size_t space) const { return used() + space <= kCapacity; }

 protected:
  std::uint16_t u16(std::size_t offset) const { return read_u16(page_.subspan(offset).first<2>()); }
  std::size_t slot(std::size_t i) const { return u16(kHeaderSize + 2 * i); }
  std::size_t data_start() const { return u16(8); }

 private:
  std::string_view text(std::size_t offset, std::size_t size) const {
    return {reinterpret_cast<const char*>(page_.data()) + offset, size};
  }

  std::span<const std::byte, kPageSize> page_;
};

// Reads and changes a node.
class Node : public NodeView {
 public:
  explicit Node(std::span<std::byte, kPageSize> page) : NodeView(page), page_(page) {}

  // Makes the page an empty node.
  void reset(NodeType type, PageId link);
  void set_link(PageId link) { write_u32(page_.subspan<12, 4>(), link); }

  // Adds an entry before entry i. It must fit, and must not refer to data in this page.
  void insert(std::size_t i, std::string_view key, std::string_view value);
  void erase(std::size_t i);

 private:
  void set_u16(std::size_t offset, std::size_t value) {
    write_u16(page_.subspan(offset).first<2>(), static_cast<std::uint16_t>(value));
  }

  std::span<std::byte, kPageSize> page_;
};

}  // namespace blackout
