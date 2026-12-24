#include "page_file.h"

#include <stdexcept>
#include <string>
#include <utility>

#include "crc32c.h"
#include "encoding.h"

namespace blackout {
namespace {

constexpr std::size_t kChecksumSize = 4;
constexpr std::size_t kIdSize = sizeof(PageId);

std::uint64_t position_of(PageId id) { return std::uint64_t{id} * kPageSize; }

}  // namespace

PageFile::PageFile(Directory& directory, std::string_view name)
    : PageFile(directory, name, SavedPages{}) {}

// Opening the log syncs the directory, which makes the names of both files safe. That is why the
// main file has to be opened first.
PageFile::PageFile(Directory& directory, std::string_view name, SavedPages recovered)
    : file_(directory.open(name)),
      log_(directory, std::string(name) + ".log", [&](std::span<const std::byte> record) {
        // A log record is one commit: a page number and a page, repeated.
        constexpr std::size_t kEntrySize = kIdSize + kPageSize;
        if (record.empty() || record.size() % kEntrySize != 0) {
          throw std::runtime_error("unreadable record in log");
        }
        for (; !record.empty(); record = record.subspan(kEntrySize)) {
          const auto page = record.subspan(kIdSize, kPageSize);
          recovered[read_u32(record.first<kIdSize>())].assign(page.begin(), page.end());
        }
      }) {
  // The pages were only collected above, because the log is not certain to be safe until it is
  // completely open. Writing them earlier would break rule 1.
  if (recovered.empty()) return;
  for (auto& [id, page] : recovered) write(id, std::span(page).first<kPageSize>(), log_position());
  checkpoint();
}

void PageFile::read(PageId id, std::span<std::byte, kPageSize> page) const {
  const bool complete = file_->read_at(position_of(id), page) == page.size();
  if (!complete || read_u32(page.first<kChecksumSize>()) != crc32c(page.subspan(kChecksumSize))) {
    throw std::runtime_error("page " + std::to_string(id) + " is damaged");
  }
}

void PageFile::commit(const Pages& pages) {
  require_healthy();

  std::vector<std::byte> record;
  record.reserve(pages.size() * (kIdSize + kPageSize));
  for (const auto& [id, page] : pages) {
    append_u32(record, id);
    record.insert(record.end(), page.begin(), page.end());
  }
  log_.append(record);
}

void PageFile::require_healthy() const {
  if (failed_) throw std::runtime_error("file failed earlier; open it again to recover");
  log_.require_healthy();
}

void PageFile::write(PageId id, std::span<std::byte, kPageSize> page, std::uint64_t log_position) {
  log_.sync(log_position);
  write_u32(page.first<kChecksumSize>(), crc32c(page.subspan(kChecksumSize)));
  file_->write_at(position_of(id), page);
}

void PageFile::checkpoint() {
  require_healthy();
  // If the sync fails, trying again could succeed even though pages were lost, and the log would be
  // cleared by mistake. Opening the file again is safe, because that writes every page again.
  failed_ = true;
  file_->sync();
  failed_ = false;
  log_.clear();
}

}  // namespace blackout
