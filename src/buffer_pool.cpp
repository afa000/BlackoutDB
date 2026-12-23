#include "buffer_pool.h"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <utility>

#include "crc32c.h"
#include "encoding.h"

namespace blackout {
namespace {

constexpr std::size_t kChecksumSize = 4;

std::uint64_t position_of(PageId id) { return std::uint64_t{id} * kPageSize; }

}  // namespace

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
  pool_->frames_[frame_].changed = true;
  return pool_->bytes(frame_);
}

BufferPool::BufferPool(std::unique_ptr<File> file, std::size_t capacity)
    : file_(std::move(file)), memory_(capacity * kPageSize), frames_(capacity) {
  for (std::size_t frame = 0; frame < capacity; ++frame) {
    frames_[frame].position = empty_.insert(empty_.end(), frame);
  }
}

BufferPool::Page BufferPool::fetch(PageId id) {
  if (const auto found = frame_of_.find(id); found != frame_of_.end()) return pin(found->second);

  const std::size_t frame = take_frame();
  read(frame, id);  // If this throws, the frame is still in empty_ and can be used again.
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

void BufferPool::flush() {
  for (std::size_t frame = 0; frame < frames_.size(); ++frame) {
    if (frames_[frame].changed) write(frame);
  }
  file_->sync();
}

std::span<std::byte, kPageSize> BufferPool::bytes(std::size_t frame) {
  return std::span(memory_).subspan(frame * kPageSize).first<kPageSize>();
}

// Moving a list entry with splice() never allocates memory, so unpin() cannot fail. That matters
// because it runs in a destructor.
BufferPool::Page BufferPool::pin(std::size_t frame) {
  Frame& f = frames_[frame];
  if (f.pins == 0) pinned_.splice(pinned_.end(), idle_, f.position);
  ++f.pins;
  return Page(this, frame);
}

void BufferPool::unpin(std::size_t frame) noexcept {
  Frame& f = frames_[frame];
  if (--f.pins == 0) idle_.splice(idle_.end(), pinned_, f.position);
}

// Returns a frame from empty_, evicting a page first if there is none.
std::size_t BufferPool::take_frame() {
  if (empty_.empty()) {
    if (idle_.empty()) throw std::runtime_error("every page in the buffer pool is in use");
    const std::size_t oldest = idle_.front();
    if (frames_[oldest].changed) write(oldest);
    frame_of_.erase(frames_[oldest].id);
    empty_.splice(empty_.end(), idle_, frames_[oldest].position);
  }
  return empty_.front();
}

// Records that a frame from empty_ now holds page `id`.
void BufferPool::assign(std::size_t frame, PageId id) {
  frame_of_.emplace(id, frame);
  frames_[frame].id = id;
  idle_.splice(idle_.end(), empty_, frames_[frame].position);
}

void BufferPool::read(std::size_t frame, PageId id) {
  const auto page = bytes(frame);
  const bool complete = file_->read_at(position_of(id), page) == page.size();
  if (!complete || read_u32(page.first<kChecksumSize>()) != crc32c(page.subspan(kChecksumSize))) {
    throw std::runtime_error("page " + std::to_string(id) + " is damaged");
  }
}

void BufferPool::write(std::size_t frame) {
  const auto page = bytes(frame);
  write_u32(page.first<kChecksumSize>(), crc32c(page.subspan(kChecksumSize)));
  file_->write_at(position_of(frames_[frame].id), page);
  frames_[frame].changed = false;
}

}  // namespace blackout
