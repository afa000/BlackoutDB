#include "posix_file.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <limits>
#include <string>
#include <system_error>
#include <utility>

namespace blackout {
namespace {

[[noreturn]] void throw_errno(const std::string& what) {
  throw std::system_error(errno, std::generic_category(), what);
}

// The system calls take a signed offset, so reject values that would turn negative.
off_t to_off_t(std::uint64_t value) {
  if (value > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())) {
    throw std::system_error(EOVERFLOW, std::generic_category(), "file offset");
  }
  return static_cast<off_t>(value);
}

}  // namespace

PosixFile PosixFile::open(const std::filesystem::path& path) {
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) throw_errno("open " + path.string());
  PosixFile file(fd);  // From here on, the descriptor is closed even if something below throws.

  // A new file's name is stored in its directory. Unless the directory is synced too, a power
  // failure can remove the whole file even after its contents were synced. This runs on every open
  // because an earlier process may have died between creating the file and syncing the directory.
  const std::filesystem::path parent = path.has_parent_path() ? path.parent_path() : ".";
  const int dir_fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dir_fd < 0) throw_errno("open directory " + parent.string());
  PosixFile directory(dir_fd);
  directory.sync();

  return file;
}

PosixFile::~PosixFile() {
  if (fd_ >= 0) ::close(fd_);
}

PosixFile::PosixFile(PosixFile&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

PosixFile& PosixFile::operator=(PosixFile&& other) noexcept {
  if (this != &other) {
    if (fd_ >= 0) ::close(fd_);
    fd_ = std::exchange(other.fd_, -1);
  }
  return *this;
}

std::size_t PosixFile::read_at(std::uint64_t offset, std::span<std::byte> out) const {
  std::size_t done = 0;
  while (done < out.size()) {
    const ssize_t n = ::pread(fd_, out.data() + done, out.size() - done, to_off_t(offset + done));
    if (n == 0) break;  // End of file.
    if (n < 0) {
      if (errno == EINTR) continue;  // Interrupted by a signal before reading anything.
      throw_errno("read");
    }
    done += static_cast<std::size_t>(n);
  }
  return done;
}

void PosixFile::write_at(std::uint64_t offset, std::span<const std::byte> data) {
  std::size_t done = 0;
  while (done < data.size()) {
    // One call may write only part of the data, so continue until all of it is accepted.
    const ssize_t n =
        ::pwrite(fd_, data.data() + done, data.size() - done, to_off_t(offset + done));
    if (n < 0) {
      if (errno == EINTR) continue;
      throw_errno("write");
    }
    done += static_cast<std::size_t>(n);
  }
}

void PosixFile::sync() {
  // Deliberately not retried. After a failed fsync the kernel may drop the unwritten data, so a
  // second call could succeed even though the data never reached the device.
  if (::fsync(fd_) != 0) throw_errno("fsync");
}

void PosixFile::truncate(std::uint64_t size) {
  while (::ftruncate(fd_, to_off_t(size)) != 0) {
    if (errno != EINTR) throw_errno("truncate");
  }
}

std::uint64_t PosixFile::size() const {
  struct stat info {};
  if (::fstat(fd_, &info) != 0) throw_errno("stat");
  return static_cast<std::uint64_t>(info.st_size);
}

}  // namespace blackout
