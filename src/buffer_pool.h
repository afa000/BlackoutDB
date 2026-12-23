#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

#include "file.h"

namespace blackout {

inline constexpr std::size_t kPageSize = 4096;

// Page N is stored at byte N * kPageSize of the file.
using PageId = std::uint32_t;

// Keeps a fixed number of pages in memory. When a page is needed and there is no room, the page
// that has gone unused the longest is evicted, and written to the file first if it was changed.
//
// The first 4 bytes of every page belong to the pool. They hold a checksum, set when the page is
// written and verified when it is read.
class BufferPool {
 public:
  // Access to one page. The page is pinned, meaning it cannot be evicted, until this is destroyed.
  class Page {
   public:
    Page(Page&& other) noexcept;
    Page& operator=(Page&& other) noexcept;
    Page(const Page&) = delete;
    Page& operator=(const Page&) = delete;
    ~Page();

    PageId id() const;
    std::span<const std::byte, kPageSize> data() const;

    // Like data(), but allows changes and remembers that the page must be written back.
    std::span<std::byte, kPageSize> edit();

   private:
    friend class BufferPool;
    Page(BufferPool* pool, std::size_t frame) : pool_(pool), frame_(frame) {}

    BufferPool* pool_;
    std::size_t frame_;
  };

  // `capacity` is the number of pages to keep in memory. The pool must outlive its pages.
  BufferPool(std::unique_ptr<File> file, std::size_t capacity);
  BufferPool(const BufferPool&) = delete;
  BufferPool& operator=(const BufferPool&) = delete;

  // Throws std::runtime_error if the page on disk is damaged or if every page in memory is pinned.
  Page fetch(PageId id);

  // Returns a page filled with zeros, without reading the file. For pages about to be overwritten.
  Page create(PageId id);

  // Writes every changed page and syncs the file. The pages are written in no particular order, so
  // a power failure during flush() can leave a mix of old and new pages.
  void flush();

  std::uint64_t file_size() const { return file_->size(); }

 private:
  // A place in memory for one page. Its position is always in exactly one of the three lists below.
  struct Frame {
    PageId id = 0;
    std::size_t pins = 0;
    bool changed = false;
    std::list<std::size_t>::iterator position;
  };

  std::span<std::byte, kPageSize> bytes(std::size_t frame);
  Page pin(std::size_t frame);
  void unpin(std::size_t frame) noexcept;
  std::size_t take_frame();
  void assign(std::size_t frame, PageId id);
  void read(std::size_t frame, PageId id);
  void write(std::size_t frame);

  std::unique_ptr<File> file_;
  std::vector<std::byte> memory_;
  std::vector<Frame> frames_;
  std::unordered_map<PageId, std::size_t> frame_of_;

  std::list<std::size_t> empty_;
  std::list<std::size_t> pinned_;
  std::list<std::size_t> idle_;  // Not pinned, least recently used first.
};

}  // namespace blackout
