#include "log.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "crc32c.h"
#include "encoding.h"

namespace blackout {
namespace {

constexpr std::string_view kMagic = "BLKOUT01";
constexpr std::size_t kChecksumSize = 4;
constexpr std::size_t kRecordHeaderSize = kChecksumSize + 4;

}  // namespace

Log::Log(Directory& directory, std::string_view name, const RecordHandler& on_record)
    : file_(directory.open(name)) {
  // Even if the file already existed: an earlier process may have died before syncing its name.
  directory.sync();
  create_or_check_header();
  recover(on_record);
}

void Log::create_or_check_header() {
  const auto magic = std::as_bytes(std::span(kMagic));
  std::array<std::byte, kMagic.size()> found{};
  const std::size_t length = file_->read_at(0, found);
  if (length == magic.size() && std::ranges::equal(found, magic)) return;

  // A blackout while the log was being created can leave anything in place of the header, but no
  // record existed yet, so it is safe to start again. A longer file with the wrong header is not
  // ours, and recovery must not cut it short.
  if (file_->size() > magic.size()) throw std::runtime_error("not a BlackoutDB log");

  file_->write_at(0, magic);  // recover() syncs this before any record can be added.
}

void Log::recover(const RecordHandler& on_record) {
  const std::uint64_t file_size = file_->size();
  end_ = kMagic.size();

  std::vector<std::byte> record;
  while (file_size - end_ >= kRecordHeaderSize) {
    record.resize(kRecordHeaderSize);
    if (file_->read_at(end_, record) != record.size()) break;
    const std::uint32_t checksum = read_u32(std::span(record).first<4>());
    const std::uint32_t length = read_u32(std::span(record).subspan<4, 4>());

    // The length may be damaged too, so limit how much memory it can make us allocate.
    if (length > kMaxPayload) break;
    record.resize(kRecordHeaderSize + length);
    if (file_->read_at(end_, record) != record.size()) break;
    if (crc32c(std::span(record).subspan(kChecksumSize)) != checksum) break;

    on_record(std::span(record).subspan(kRecordHeaderSize));
    end_ += record.size();
  }

  // Remove the rest instead of just writing over it. Otherwise an intact old record sitting beyond
  // the damaged one could line up with the end of a new record and come back to life.
  discarded_bytes_ = file_size - end_;
  if (discarded_bytes_ > 0) file_->truncate(end_);

  // Always sync, even if nothing was removed. The records just read may exist only in the operating
  // system's memory, if the last process died before syncing them. The caller is about to rely on
  // them, so they have to be safe first.
  file_->sync();
  synced_ = end_;
}

void Log::check_failed() const {
  if (failed_) throw std::runtime_error("log failed earlier; open it again to recover");
}

void Log::require_healthy() const {
  const std::lock_guard lock(mutex_);
  check_failed();
}

std::uint64_t Log::position() const {
  const std::lock_guard lock(mutex_);
  return cleared_ + end_;
}

std::uint64_t Log::size() const {
  const std::lock_guard lock(mutex_);
  return end_;
}

void Log::append(std::span<const std::byte> payload) {
  if (payload.size() > kMaxPayload) throw std::length_error("log record is too large");

  std::vector<std::byte> body;
  body.reserve(kRecordHeaderSize - kChecksumSize + payload.size());
  append_u32(body, static_cast<std::uint32_t>(payload.size()));
  body.insert(body.end(), payload.begin(), payload.end());

  std::vector<std::byte> record;
  record.reserve(kChecksumSize + body.size());
  append_u32(record, crc32c(body));
  record.insert(record.end(), body.begin(), body.end());

  const std::lock_guard lock(mutex_);
  check_failed();
  failed_ = true;  // Stays set if the write throws.
  file_->write_at(end_, record);
  failed_ = false;
  end_ += record.size();
}

void Log::sync(std::uint64_t position) {
  std::unique_lock lock(mutex_);
  assert(position <= cleared_ + end_);
  while (synced_ < position) {
    check_failed();
    if (syncing_) {
      sync_finished_.wait(lock);
      continue;
    }

    // Nobody is syncing, so this thread does it, for every record that is in the log by now.
    // Records added after this point have to wait for the next sync, because this one may miss
    // them.
    const std::uint64_t target = cleared_ + end_;
    syncing_ = true;
    lock.unlock();  // Lets other threads add records in the meantime.
    try {
      file_->sync();
    } catch (...) {
      lock.lock();
      failed_ = true;
      syncing_ = false;
      sync_finished_.notify_all();
      throw;
    }
    lock.lock();
    synced_ = target;
    syncing_ = false;
    sync_finished_.notify_all();
  }
}

void Log::clear() {
  const std::lock_guard lock(mutex_);
  check_failed();
  assert(synced_ == cleared_ + end_);  // So no sync is running either.
  failed_ = true;
  file_->truncate(kMagic.size());
  // Without this sync, a power failure could undo the truncate but keep newer records. The new ones
  // would then be followed by whichever old records happen to line up with them.
  file_->sync();
  failed_ = false;
  cleared_ += end_ - kMagic.size();
  end_ = kMagic.size();
}

}  // namespace blackout
