#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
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

  // Adds a record. It is NOT safe from a power failure until sync() returns.
  //
  // If append() or sync() throws because of a file error, the end of the log is in an unknown
  // state, so every later call throws too. Open the log again to recover it.
  void append(std::span<const std::byte> payload);
  void sync();

  // Removes all records. When this returns, they cannot come back after a power failure.
  void clear();

  // Bytes used by the log.
  std::uint64_t size() const { return end_; }

  // Bytes removed during recovery. More than zero means the last write was interrupted or the file
  // was damaged. The log cannot tell which.
  std::uint64_t discarded_bytes() const { return discarded_bytes_; }

 private:
  void create_or_check_header();
  void recover(const RecordHandler& on_record);
  void require_healthy() const;

  std::unique_ptr<File> file_;
  std::uint64_t end_ = 0;  // Where the next record goes.
  std::uint64_t discarded_bytes_ = 0;
  bool failed_ = false;
};

}  // namespace blackout
