#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>

#include "file.h"

namespace blackout {

// An append-only file of records that can tell a complete record from a half-written one.
//
//   file:    "BLKOUT01"  record  record  ...
//   record:  checksum (4 bytes)  payload length (4 bytes)  payload
//
// The checksum covers the length and the payload.
//
// One thread at a time may call append() and clear(). sync() may be called from any number of
// threads, also while another one appends.
class Log {
 public:
  using RecordHandler = std::function<void(std::span<const std::byte> payload)>;

  static constexpr std::size_t kMaxPayload = 16 * 1024 * 1024;

  // Opens or creates the log and recovers it: passes each intact record to `on_record`, oldest
  // first, stops at the first record that is incomplete or damaged, and removes everything from
  // there on.
  //
  // Throws std::runtime_error, leaving the file unchanged, if it is not a BlackoutDB log. A file of
  // 8 bytes or less is treated as a log whose creation was interrupted, and is started again.
  Log(Directory& directory, std::string_view name, const RecordHandler& on_record);

  // Adds a record. It is NOT safe from a power failure until it was synced.
  //
  // After a file error in any function, the end of the log is in an unknown state. From then on,
  // append() and clear() throw std::runtime_error, and so does sync(), unless the records it was
  // asked about were already safe. Open the log again to recover it.
  void append(std::span<const std::byte> payload);

  // Identifies the end of the last record. Later records always have higher positions, even if the
  // log was cleared in between.
  std::uint64_t position() const;

  // Waits until all records up to `position` are safe. If another thread is already syncing, waits
  // for that to finish. Then a single sync covers everyone who was waiting.
  void sync(std::uint64_t position);
  void sync() { sync(position()); }

  // Removes all records, which must have been synced. When this returns, they cannot come back
  // after a power failure.
  void clear();

  // Bytes used by the log.
  std::uint64_t size() const;

  // Throws std::runtime_error if there was a file error.
  void require_healthy() const;

  // Bytes removed during recovery. More than zero means the last write was interrupted or the file
  // was damaged. The log cannot tell which.
  std::uint64_t discarded_bytes() const { return discarded_bytes_; }

 private:
  void create_or_check_header();
  void recover(const RecordHandler& on_record);
  void check_failed() const;  // Call with mutex_ locked.

  std::unique_ptr<File> file_;

  mutable std::mutex mutex_;  // Protects everything below. Not held while syncing.
  std::condition_variable sync_finished_;
  bool syncing_ = false;
  // A position is a place in the file plus everything that clear() has removed so far.
  std::uint64_t end_ = 0;      // Where the next record goes in the file.
  std::uint64_t cleared_ = 0;  // Bytes removed by clear().
  std::uint64_t synced_ = 0;   // The position up to which everything is safe.
  std::uint64_t discarded_bytes_ = 0;
  bool failed_ = false;
};

}  // namespace blackout
