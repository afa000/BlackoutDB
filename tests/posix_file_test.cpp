#include "posix_file.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <filesystem>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>

#include "test_util.h"

namespace blackout {
namespace {

namespace fs = std::filesystem;

static_assert(!std::is_copy_constructible_v<PosixFile>);
static_assert(!std::is_copy_assignable_v<PosixFile>);

std::string read(const File& file, std::uint64_t offset, std::size_t length) {
  std::string out(length, '?');
  out.resize(file.read_at(offset, std::as_writable_bytes(std::span(out))));
  return out;
}

template <typename Action>
int error_code_of(Action action) {
  try {
    action();
  } catch (const std::system_error& error) {
    return error.code().value();
  }
  return 0;
}

std::ptrdiff_t open_descriptors() {
  return std::distance(fs::directory_iterator("/proc/self/fd"), fs::directory_iterator());
}

class PosixFileTest : public ::testing::Test {
 protected:
  std::filesystem::path path() const { return dir_ / "data"; }

  TempDir dir_;
};

TEST_F(PosixFileTest, NewFileIsEmpty) {
  const PosixFile file = PosixFile::open(path());
  EXPECT_EQ(file.size(), 0u);
  EXPECT_EQ(read(file, 0, 10), "");
}

TEST_F(PosixFileTest, ReadsBackWhatWasWritten) {
  PosixFile file = PosixFile::open(path());
  file.write_at(0, bytes("hello world"));
  file.write_at(6, bytes("there"));
  EXPECT_EQ(read(file, 0, 11), "hello there");
  EXPECT_EQ(read(file, 6, 5), "there");
}

TEST_F(PosixFileTest, ReadStopsAtEndOfFile) {
  PosixFile file = PosixFile::open(path());
  file.write_at(0, bytes("abc"));
  EXPECT_EQ(read(file, 1, 100), "bc");
  EXPECT_EQ(read(file, 3, 100), "");
  EXPECT_EQ(read(file, 1000, 100), "");
}

TEST_F(PosixFileTest, WritingPastTheEndFillsTheGapWithZeros) {
  PosixFile file = PosixFile::open(path());
  file.write_at(3, bytes("x"));
  EXPECT_EQ(read(file, 0, 10), std::string("\0\0\0x", 4));
}

TEST_F(PosixFileTest, ContentsRemainAfterReopening) {
  {
    PosixFile file = PosixFile::open(path());
    file.write_at(0, bytes("kept"));
    file.sync();
  }
  const PosixFile reopened = PosixFile::open(path());
  EXPECT_EQ(read(reopened, 0, 10), "kept");
}

TEST_F(PosixFileTest, TruncateShrinksAndGrows) {
  PosixFile file = PosixFile::open(path());
  file.write_at(0, bytes("abcdef"));
  file.truncate(2);
  EXPECT_EQ(read(file, 0, 10), "ab");
  file.truncate(4);
  EXPECT_EQ(read(file, 0, 10), std::string("ab\0\0", 4));
}

TEST_F(PosixFileTest, OpenReportsMissingDirectory) {
  EXPECT_EQ(error_code_of([&] { PosixFile::open(dir_ / "missing/data"); }), ENOENT);
}

TEST_F(PosixFileTest, DirectoryOpensFilesByName) {
  PosixDirectory directory(dir_.path());
  directory.open("data")->write_at(0, bytes("x"));
  directory.sync();
  EXPECT_EQ(read(*directory.open("data"), 0, 10), "x");
  EXPECT_EQ(read(PosixFile::open(path()), 0, 10), "x");
}

TEST_F(PosixFileTest, DirectoryMustExist) {
  EXPECT_EQ(error_code_of([&] { PosixDirectory(dir_ / "missing"); }), ENOENT);
}

TEST_F(PosixFileTest, WriteReportsFullDisk) {
  // Linux provides /dev/full, a device on which every write fails with "no space left".
  PosixFile file = PosixFile::open("/dev/full");
  EXPECT_EQ(error_code_of([&] { file.write_at(0, bytes("x")); }), ENOSPC);
}

TEST_F(PosixFileTest, SyncReportsFailure) {
  // This device does not support fsync, which makes it an easy way to see a failed sync.
  PosixFile file = PosixFile::open("/dev/full");
  EXPECT_EQ(error_code_of([&] { file.sync(); }), EINVAL);
}

TEST_F(PosixFileTest, RejectsOffsetsTheSystemCannotRepresent) {
  PosixFile file = PosixFile::open(path());
  const auto huge = std::numeric_limits<std::uint64_t>::max();
  EXPECT_EQ(error_code_of([&] { file.write_at(huge, bytes("x")); }), EOVERFLOW);
  EXPECT_EQ(error_code_of([&] { read(file, huge, 1); }), EOVERFLOW);
  EXPECT_EQ(error_code_of([&] { file.truncate(huge); }), EOVERFLOW);
}

TEST_F(PosixFileTest, MovingTransfersOwnershipWithoutLeakingDescriptors) {
  const auto before = open_descriptors();
  {
    PosixFile first = PosixFile::open(path());
    first.write_at(0, bytes("one"));

    PosixFile moved = std::move(first);
    EXPECT_EQ(read(moved, 0, 3), "one");
    EXPECT_EQ(open_descriptors(), before + 1);

    PosixFile other = PosixFile::open(dir_ / "other");
    other = std::move(moved);  // Must close the file `other` was holding.
    EXPECT_EQ(read(other, 0, 3), "one");
    EXPECT_EQ(open_descriptors(), before + 1);
  }
  EXPECT_EQ(open_descriptors(), before);
}

TEST_F(PosixFileTest, DestroyingAMovedFromFileLeavesTheNewOwnerUsable) {
  std::optional<PosixFile> first = PosixFile::open(path());
  PosixFile moved = std::move(*first);
  first.reset();  // Would close the shared descriptor if the move had left it behind.
  moved.write_at(0, bytes("still open"));
  EXPECT_EQ(read(moved, 0, 10), "still open");
}

}  // namespace
}  // namespace blackout
