#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace blackout {

// Every disk access in BlackoutDB goes through this interface. PosixFile implements it with a real
// file. The power-loss simulator will implement it in memory and decide what survives a blackout.
//
// Failures are reported by throwing std::system_error.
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

}  // namespace blackout
