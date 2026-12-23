#pragma once

#include <filesystem>

#include "file.h"

namespace blackout {

// A File backed by the operating system. Owns one file descriptor and closes it when destroyed.
class PosixFile final : public File {
 public:
  // Opens `path` for reading and writing, creating it if it does not exist. Does not sync the
  // directory, so use PosixDirectory for files that must survive a power failure.
  static PosixFile open(const std::filesystem::path& path);

  ~PosixFile() override;

  // Two owners would close the same descriptor twice, so a PosixFile can move but not be copied.
  PosixFile(const PosixFile&) = delete;
  PosixFile& operator=(const PosixFile&) = delete;
  PosixFile(PosixFile&& other) noexcept;
  PosixFile& operator=(PosixFile&& other) noexcept;

  std::size_t read_at(std::uint64_t offset, std::span<std::byte> out) const override;
  void write_at(std::uint64_t offset, std::span<const std::byte> data) override;
  void sync() override;
  void truncate(std::uint64_t size) override;
  std::uint64_t size() const override;

 private:
  friend class PosixDirectory;

  explicit PosixFile(int fd) : fd_(fd) {}

  int fd_;
};

// An existing directory on the real disk.
class PosixDirectory final : public Directory {
 public:
  explicit PosixDirectory(const std::filesystem::path& path);

  std::unique_ptr<File> open(std::string_view name) override;
  void sync() override;

 private:
  std::filesystem::path path_;
  PosixFile handle_;
};

}  // namespace blackout
