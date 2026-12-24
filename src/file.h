#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace blackout {

// Every disk access in BlackoutDB goes through File and Directory. posix_file.h implements them
// with real files. The simulator in sim/ implements them in memory and decides what survives a
// blackout.
//
// Failures are reported by throwing std::system_error.
//
// While one thread is in sync(), other threads may read and write the same file. A write that has
// not returned before sync() is called may or may not be included.
class File {
 public:
  virtual ~File() = default;

  // Reads into `out` starting at `offset`. Returns the number of bytes read, which is less than
  // out.size() only when the file ends first.
  virtual std::size_t read_at(std::uint64_t offset, std::span<std::byte> out) const = 0;

  // Writes all of `data` at `offset`, growing the file if needed. The data is NOT safe from a
  // power failure until sync() returns.
  virtual void write_at(std::uint64_t offset, std::span<const std::byte> data) = 0;

  // Waits until everything written so far is on the storage device. If this throws, earlier writes
  // may already be lost, and calling it again cannot prove otherwise.
  virtual void sync() = 0;

  virtual void truncate(std::uint64_t size) = 0;
  virtual std::uint64_t size() const = 0;
};

// A folder of files.
class Directory {
 public:
  virtual ~Directory() = default;

  // Opens a file, creating it if it does not exist. A new file's name is NOT safe from a power
  // failure until sync() returns: the whole file can vanish, even if its contents were synced.
  virtual std::unique_ptr<File> open(std::string_view name) = 0;

  // Waits until the names of all files created so far are on the storage device.
  virtual void sync() = 0;
};

}  // namespace blackout
