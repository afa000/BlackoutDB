#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "file.h"
#include "log.h"

namespace blackout {

inline constexpr std::size_t kPageSize = 4096;

// Page N is stored at byte N * kPageSize of the main file.
using PageId = std::uint32_t;

// Stores pages so that a group of them changes completely or not at all, even in a power failure.
//
// There are two files: the main file, and a log with the pages of recent commits. Two rules keep
// every committed page intact in at least one of them:
//
//   1. A page is written to the main file only after the log that contains it was synced. If the
//      power fails during the write, the log still has the page.
//   2. The log is cleared only after the main file was synced.
//
// The first 4 bytes of every page are reserved for a checksum. It is set when the page is written
// to the main file and verified when it is read from there.
class PageFile {
 public:
  // The most pages in one commit, because a commit is a single log record.
  static constexpr std::size_t kMaxCommitPages = Log::kMaxPayload / (sizeof(PageId) + kPageSize);

  // Opens or creates the main file `name` and its log, `name`.log. If the log contains commits,
  // they are copied to the main file first.
  PageFile(Directory& directory, std::string_view name);

  // Whether nothing was ever committed. Meaningful only right after opening.
  bool empty() const { return file_->size() == 0; }

  // Reads a page from the main file. Throws std::runtime_error if it is missing or damaged.
  void read(PageId id, std::span<std::byte, kPageSize> page) const;

  // Saves new versions of pages. They are safe once sync(log_position()) returns. Until then,
  // either all or none of them survive a power failure. Throws std::length_error if there are more
  // than kMaxCommitPages.
  //
  // After a file error, nothing in memory can be trusted to be on the disk. Every later commit()
  // and checkpoint() then throws std::runtime_error, and so does require_healthy().
  using Pages = std::map<PageId, std::span<const std::byte, kPageSize>>;
  void commit(const Pages& pages);
  std::uint64_t log_position() const { return log_.position(); }

  // Waits until all commits up to a log position are safe. Unlike everything else here, this may be
  // called while other threads use the file.
  void sync(std::uint64_t log_position) { log_.sync(log_position); }

  // Writes a page to the main file. Only for the latest committed version of a page. `log_position`
  // is the position after that commit. The log is synced up to there first, to follow rule 1.
  void write(PageId id, std::span<std::byte, kPageSize> page, std::uint64_t log_position);

  // Clears the log. Every committed page must have been passed to write() first.
  void checkpoint();

  std::uint64_t log_size() const { return log_.size(); }
  void require_healthy() const;

 private:
  using SavedPages = std::map<PageId, std::vector<std::byte>>;
  PageFile(Directory& directory, std::string_view name, SavedPages recovered);

  std::unique_ptr<File> file_;
  Log log_;
  bool failed_ = false;
};

}  // namespace blackout
