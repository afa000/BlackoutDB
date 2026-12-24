#include "buffer_pool.h"

#include <algorithm>
#include <cassert>
#include <utility>

namespace blackout {

BufferPool::Page::Page(Page&& other) noexcept
    : pool_(std::exchange(other.pool_, nullptr)), frame_(other.frame_) {}

BufferPool::Page& BufferPool::Page::operator=(Page&& other) noexcept {
  // After the swap, `other` holds our old page and unpins it when it is destroyed.
  std::swap(pool_, other.pool_);
  std::swap(frame_, other.frame_);
  return *this;
}

BufferPool::Page::~Page() {
  if (pool_ != nullptr) pool_->unpin(frame_);
}

PageId BufferPool::Page::id() const { return pool_->frames_[frame_].id; }

std::span<const std::byte, kPageSize> BufferPool::Page::data() const {
  return pool_->bytes(frame_);
}

std::span<std::byte, kPageSize> BufferPool::Page::edit() {
  Frame& f = pool_->frames_[frame_];
  if (!f.uncommitted) {
    if (f.unwritten) f.committed = f.data;
    f.uncommitted = true;
  }
  return pool_->bytes(frame_);
}

BufferPool::BufferPool(Directory& directory, std::string_view name, std::size_t capacity)
    : file_(directory, name), capacity_(capacity) {}

BufferPool::Page BufferPool::fetch(PageId id) {
  if (const auto found = frame_of_.find(id); found != frame_of_.end()) return pin(found->second);

  const std::size_t frame = take_frame();
  file_.read(id, bytes(frame));  // If this throws, the frame is still in empty_.
  assign(frame, id);
  return pin(frame);
}

BufferPool::Page BufferPool::create(PageId id) {
  std::size_t frame = 0;
  if (const auto found = frame_of_.find(id); found != frame_of_.end()) {
    frame = found->second;
  } else {
    frame = take_frame();
    assign(frame, id);
  }
  Page page = pin(frame);
  std::ranges::fill(page.edit(), std::byte{0});
  return page;
}

void BufferPool::commit() {
  assert(pinned_.empty());
  PageFile::Pages pages;
  for (const std::size_t frame : changed_) pages.emplace(frames_[frame].id, bytes(frame));
  file_.commit(pages);

  for (const std::size_t frame : changed_) {
    frames_[frame].uncommitted = false;
    frames_[frame].unwritten = true;
    frames_[frame].log_position = file_.log_position();
    frames_[frame].committed.clear();
  }
  idle_.splice(idle_.end(), changed_);
}

void BufferPool::rollback() noexcept {
  assert(pinned_.empty());
  while (!changed_.empty()) {
    Frame& f = frames_[changed_.front()];
    f.uncommitted = false;
    if (f.unwritten) {
      std::swap(f.data, f.committed);
      f.committed.clear();
      idle_.splice(idle_.end(), changed_, f.position);
    } else {
      // The main file has the committed version, unless the page is new and has none.
      frame_of_.erase(f.id);
      empty_.splice(empty_.end(), changed_, f.position);
    }
  }
}

void BufferPool::checkpoint() {
  assert(changed_.empty());
  for (std::size_t frame = 0; frame < frames_.size(); ++frame) {
    if (frames_[frame].unwritten) write(frame);
  }
  file_.checkpoint();
}

std::span<std::byte, kPageSize> BufferPool::bytes(std::size_t frame) {
  return std::span(frames_[frame].data).first<kPageSize>();
}

// Moving a list entry with splice() never allocates memory, so unpin() and rollback() cannot fail.
// That matters because they run in destructors.
BufferPool::Page BufferPool::pin(std::size_t frame) {
  Frame& f = frames_[frame];
  if (f.pins == 0) pinned_.splice(pinned_.end(), f.uncommitted ? changed_ : idle_, f.position);
  ++f.pins;
  return Page(this, frame);
}

void BufferPool::unpin(std::size_t frame) noexcept {
  Frame& f = frames_[frame];
  if (--f.pins > 0) return;
  std::list<std::size_t>& list = f.uncommitted ? changed_ : idle_;
  list.splice(list.end(), pinned_, f.position);
}

// Returns a frame from empty_, evicting a page or growing the pool if there is none.
std::size_t BufferPool::take_frame() {
  if (!empty_.empty()) return empty_.front();
  if (frames_.size() >= capacity_ && !idle_.empty()) {
    const std::size_t oldest = idle_.front();
    if (frames_[oldest].unwritten) write(oldest);
    frame_of_.erase(frames_[oldest].id);
    empty_.splice(empty_.end(), idle_, frames_[oldest].position);
  } else {
    const std::size_t frame = frames_.size();
    frames_.push_back({.data = std::vector<std::byte>(kPageSize), .committed = {}, .position = {}});
    frames_[frame].position = empty_.insert(empty_.end(), frame);
  }
  return empty_.front();
}

// Records that a frame from empty_ now holds page `id`.
void BufferPool::assign(std::size_t frame, PageId id) {
  frame_of_.emplace(id, frame);
  frames_[frame].id = id;
  idle_.splice(idle_.end(), empty_, frames_[frame].position);
}

// Writes a committed page to the main file.
void BufferPool::write(std::size_t frame) {
  assert(!frames_[frame].uncommitted);
  file_.write(frames_[frame].id, bytes(frame), frames_[frame].log_position);
  frames_[frame].unwritten = false;
}

}  // namespace blackout
