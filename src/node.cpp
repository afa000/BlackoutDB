#include "node.h"

#include <cassert>
#include <cstring>

namespace blackout {

std::size_t NodeView::lower_bound(std::string_view wanted) const {
  std::size_t low = 0;
  std::size_t high = count();
  while (low < high) {
    const std::size_t middle = low + (high - low) / 2;
    if (key(middle) < wanted) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }
  return low;
}

PageId NodeView::child(std::size_t i) const {
  assert(type() == NodeType::kInner);
  if (i == 0) return link();
  return read_u32(std::as_bytes(std::span(value(i - 1))).first<4>());
}

std::size_t NodeView::child_index(std::string_view wanted) const {
  const std::size_t i = lower_bound(wanted);
  // An entry's child includes the entry's own key.
  return i < count() && key(i) == wanted ? i + 1 : i;
}

void Node::reset(NodeType type, PageId link) {
  page_[4] = static_cast<std::byte>(type);
  page_[5] = std::byte{0};
  set_u16(6, 0);
  set_u16(8, kPageSize);
  set_u16(10, 0);
  set_link(link);
}

void Node::insert(std::size_t i, std::string_view key, std::string_view value) {
  assert(i <= count());
  assert(fits(space_for(key, value)));

  const std::size_t start = data_start() - (4 + key.size() + value.size());
  set_u16(start, key.size());
  set_u16(start + 2, value.size());
  std::byte* const data = page_.data() + start + 4;
  if (!key.empty()) std::memcpy(data, key.data(), key.size());
  if (!value.empty()) std::memcpy(data + key.size(), value.data(), value.size());

  std::byte* const slot_position = page_.data() + kHeaderSize + 2 * i;
  std::memmove(slot_position + 2, slot_position, 2 * (count() - i));
  set_u16(kHeaderSize + 2 * i, start);
  set_u16(6, count() + 1);
  set_u16(8, start);
}

void Node::erase(std::size_t i) {
  assert(i < count());
  const std::size_t removed = slot(i);
  const std::size_t size = 4 + key(i).size() + value(i).size();
  const std::size_t start = data_start();

  // Close the gap right away, so that all free space is always in one piece.
  std::memmove(page_.data() + start + size, page_.data() + start, removed - start);
  for (std::size_t j = 0; j < count(); ++j) {
    if (slot(j) < removed) set_u16(kHeaderSize + 2 * j, slot(j) + size);
  }

  std::byte* const slot_position = page_.data() + kHeaderSize + 2 * i;
  std::memmove(slot_position, slot_position + 2, 2 * (count() - i - 1));
  set_u16(6, count() - 1);
  set_u16(8, start + size);
}

}  // namespace blackout
