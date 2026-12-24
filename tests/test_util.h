#pragma once

#include <stdlib.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "file.h"

namespace blackout {

inline std::span<const std::byte> bytes(std::string_view text) {
  return std::as_bytes(std::span(text));
}

inline std::string text(std::span<const std::byte> data) {
  return {reinterpret_cast<const char*>(data.data()), data.size()};
}

// A new empty directory, deleted with everything in it at the end of the test.
class TempDir {
 public:
  TempDir() {
    std::string pattern = (std::filesystem::temp_directory_path() / "blackout-XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr) throw std::runtime_error("mkdtemp failed");
    path_ = pattern;
  }
  ~TempDir() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  const std::filesystem::path& path() const { return path_; }
  std::filesystem::path operator/(std::string_view name) const { return path_ / name; }

 private:
  std::filesystem::path path_;
};

// The contents of a pretend disk file. It outlives the MemoryFile that uses it, so a test can
// "restart", damage the contents, or make operations fail.
struct MemoryDisk {
  std::vector<std::byte> data;
  bool unsynced_changes = false;
  bool fail_writes = false;  // Writes store half of the data, then report a full disk.
  bool fail_syncs = false;
  std::size_t reads = 0;
  std::size_t writes = 0;
};

class MemoryFile final : public File {
 public:
  explicit MemoryFile(std::shared_ptr<MemoryDisk> disk) : disk_(std::move(disk)) {}

  std::size_t read_at(std::uint64_t offset, std::span<std::byte> out) const override {
    ++disk_->reads;
    if (offset >= disk_->data.size()) return 0;
    const auto available = std::span(disk_->data).subspan(offset);
    const std::size_t n = std::min(available.size(), out.size());
    std::ranges::copy(available.first(n), out.begin());
    return n;
  }

  void write_at(std::uint64_t offset, std::span<const std::byte> data) override {
    ++disk_->writes;
    const auto stored = disk_->fail_writes ? data.first(data.size() / 2) : data;
    disk_->data.resize(std::max<std::size_t>(disk_->data.size(), offset + stored.size()));
    std::ranges::copy(stored, disk_->data.begin() + static_cast<std::ptrdiff_t>(offset));
    disk_->unsynced_changes = true;
    if (disk_->fail_writes) throw std::system_error(ENOSPC, std::generic_category(), "write");
  }

  void sync() override {
    if (disk_->fail_syncs) throw std::system_error(EIO, std::generic_category(), "fsync");
    disk_->unsynced_changes = false;
  }

  void truncate(std::uint64_t size) override {
    disk_->data.resize(size);
    disk_->unsynced_changes = true;
  }

  std::uint64_t size() const override { return disk_->data.size(); }

 private:
  std::shared_ptr<MemoryDisk> disk_;
};

// A directory in which every name refers to the same MemoryDisk, except that names ending in ".log"
// can be given one of their own.
class MemoryDirectory final : public Directory {
 public:
  explicit MemoryDirectory(std::shared_ptr<MemoryDisk> disk) : MemoryDirectory(disk, disk) {}
  MemoryDirectory(std::shared_ptr<MemoryDisk> disk, std::shared_ptr<MemoryDisk> log)
      : disk_(std::move(disk)), log_(std::move(log)) {}

  std::unique_ptr<File> open(std::string_view name) override {
    return std::make_unique<MemoryFile>(name.ends_with(".log") ? log_ : disk_);
  }
  void sync() override {}

 private:
  std::shared_ptr<MemoryDisk> disk_;
  std::shared_ptr<MemoryDisk> log_;
};

}  // namespace blackout
