#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "file.h"
#include "page_file.h"

namespace blackout {

// Keeps recently used pages in memory. When a page is needed and there is no room, the page that
// has gone unused the longest is evicted.
//
// Changes to pages are temporary until commit() makes all of them permanent or rollback() undoes
// all of them. Until then they exist only in memory.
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

    // Like data(), but allows changes. The first 4 bytes are reserved for PageFile.
    std::span<std::byte, kPageSize> edit();

   private:
    friend class BufferPool;
    Page(BufferPool* pool, std::size_t frame) : pool_(pool), frame_(frame) {}

    BufferPool* pool_;
    std::size_t frame_;
  };

  // `capacity` is the number of pages to keep in memory. Pinned pages and uncommitted changes have
  // to stay in memory, so the pool grows if they alone need more room than that.
  BufferPool(Directory& directory, std::string_view name, std::size_t capacity);
  BufferPool(const BufferPool&) = delete;
  BufferPool& operator=(const BufferPool&) = delete;

  // Throws std::runtime_error if the page on disk is damaged.
  Page fetch(PageId id);

  // Returns a page filled with zeros, without reading the file. For pages about to be overwritten.
  Page create(PageId id);

  // Turns all changes into a commit. It is safe from a power failure once sync(log_position())
  // returns. If commit() throws, the changes are still uncommitted. No page may be pinned during
  // commit() or rollback().
  void commit();
  std::uint64_t log_position() const { return file_.log_position(); }

  // Waits until all commits up to a log position are safe. Unlike everything else here, this may be
  // called while other threads use the pool.
  void sync(std::uint64_t log_position) { file_.sync(log_position); }

  // Undoes all changes since the last commit.
  void rollback() noexcept;

  // Moves everything committed so far from the log to the main file, and clears the log. There must
  // be no uncommitted changes.
  void checkpoint();

  bool has_changes() const { return !changed_.empty(); }
  bool file_empty() const { return file_.empty(); }
  std::uint64_t log_size() const { return file_.log_size(); }
  void require_healthy() const { file_.require_healthy(); }

 private:
  // A place in memory for one page. Its position is always in exactly one of the four lists below.
  struct Frame {
    PageId id = 0;
    std::size_t pins = 0;
    bool uncommitted = false;  // Changed since the last commit.
    bool unwritten = false;    // The committed version is in the log, but not in the main file yet.
    std::uint64_t log_position = 0;  // If unwritten, the position after that commit.
    std::vector<std::byte> data;
    // The committed version, for rollback(). Kept only if the page is both uncommitted and
    // unwritten. Otherwise the main file has it.
    std::vector<std::byte> committed;
    std::list<std::size_t>::iterator position;
  };

  std::span<std::byte, kPageSize> bytes(std::size_t frame);
  Page pin(std::size_t frame);
  void unpin(std::size_t frame) noexcept;
  std::size_t take_frame();
  void assign(std::size_t frame, PageId id);
  void write(std::size_t frame);

  PageFile file_;
  std::size_t capacity_;
  std::vector<Frame> frames_;
  std::unordered_map<PageId, std::size_t> frame_of_;

  std::list<std::size_t> empty_;
  std::list<std::size_t> pinned_;
  std::list<std::size_t> changed_;  // Not pinned, uncommitted.
  std::list<std::size_t> idle_;  // Not pinned, no uncommitted changes, least recently used first.
};

}  // namespace blackout
