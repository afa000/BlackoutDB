// Measures how many transactions per second can be committed, with and without group commit.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "btree.h"
#include "posix_file.h"

namespace {

using namespace blackout;
using Clock = std::chrono::steady_clock;

constexpr unsigned kKeys = 100'000;

// Real files that count how often the log is synced.
class CountingDirectory final : public Directory {
 public:
  explicit CountingDirectory(const std::filesystem::path& path) : directory_(path) {}

  std::unique_ptr<File> open(std::string_view name) override {
    auto file = directory_.open(name);
    if (!name.ends_with(".log")) return file;
    return std::make_unique<CountingFile>(std::move(file), log_syncs);
  }
  void sync() override { directory_.sync(); }

  std::atomic<std::uint64_t> log_syncs = 0;

 private:
  class CountingFile final : public File {
   public:
    CountingFile(std::unique_ptr<File> file, std::atomic<std::uint64_t>& syncs)
        : file_(std::move(file)), syncs_(syncs) {}
    std::size_t read_at(std::uint64_t offset, std::span<std::byte> out) const override {
      return file_->read_at(offset, out);
    }
    void write_at(std::uint64_t offset, std::span<const std::byte> data) override {
      file_->write_at(offset, data);
    }
    void sync() override {
      ++syncs_;
      file_->sync();
    }
    void truncate(std::uint64_t size) override { file_->truncate(size); }
    std::uint64_t size() const override { return file_->size(); }

   private:
    std::unique_ptr<File> file_;
    std::atomic<std::uint64_t>& syncs_;
  };

  PosixDirectory directory_;
};

std::string key(unsigned i) {
  std::string digits = std::to_string(i);
  return std::string(16 - digits.size(), '0') + digits;
}

struct Measurement {
  double commits_per_second = 0;
  double commits_per_sync = 0;
  double median_ms = 0;
  double p99_ms = 0;
};

// Every transaction replaces one random 100-byte value.
Measurement measure(BTree& tree, CountingDirectory& directory, unsigned threads, bool group,
                    std::chrono::duration<double> duration) {
  // Without group commit, a thread keeps the others out until its own commit is saved.
  std::mutex one_at_a_time;
  std::vector<std::vector<double>> times(threads);
  const std::uint64_t syncs_before = directory.log_syncs;
  const auto start = Clock::now();
  {
    std::vector<std::jthread> workers;
    for (unsigned t = 0; t < threads; ++t) {
      workers.emplace_back([&, t] {
        std::mt19937 random(t);
        while (Clock::now() - start < duration) {
          const auto began = Clock::now();
          std::unique_lock lock(one_at_a_time, std::defer_lock);
          if (!group) lock.lock();
          tree.put(key(static_cast<unsigned>(random() % kKeys)),
                   std::string(100, static_cast<char>('a' + random() % 26)));
          times[t].push_back(
              std::chrono::duration<double, std::milli>(Clock::now() - began).count());
        }
      });
    }
  }
  const std::chrono::duration<double> elapsed = Clock::now() - start;

  std::vector<double> all;
  for (const auto& some : times) all.insert(all.end(), some.begin(), some.end());
  std::ranges::sort(all);
  const auto commits = static_cast<double>(all.size());
  return {.commits_per_second = commits / elapsed.count(),
          .commits_per_sync = commits / static_cast<double>(directory.log_syncs - syncs_before),
          .median_ms = all[all.size() / 2],
          .p99_ms = all[all.size() * 99 / 100]};
}

// A new folder, deleted with everything in it at the end.
class Folder {
 public:
  explicit Folder(const std::filesystem::path& parent) {
    std::string pattern = (parent / "blackout-bench-XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr) {
      throw std::runtime_error("cannot create a folder in " + parent.string());
    }
    path_ = pattern;
  }
  ~Folder() {
    std::error_code ignored;
    std::filesystem::remove_all(path_, ignored);
  }
  Folder(const Folder&) = delete;
  Folder& operator=(const Folder&) = delete;

  const std::filesystem::path& path() const { return path_; }

 private:
  std::filesystem::path path_;
};

void run(const std::filesystem::path& parent, std::chrono::duration<double> duration) {
  const Folder folder(parent);
  CountingDirectory directory(folder.path());
  BTree tree(directory, "tree", 16384);  // Enough memory for all pages.
  for (unsigned i = 0; i < kKeys;) {
    BTree::Transaction transaction = tree.begin();
    for (const unsigned end = i + 1000; i < end; ++i) {
      transaction.put(key(i), std::string(100, 'x'));
    }
    transaction.commit();
  }

  std::cout << "| Threads | Group commit | Commits per second | Commits per sync | Median wait | "
               "Slowest 1% |\n|---|---|---|---|---|---|\n"
            << std::fixed;
  for (const unsigned threads : {1u, 4u, 16u, 64u}) {
    for (const bool group : {false, true}) {
      const Measurement m = measure(tree, directory, threads, group, duration);
      std::cout << "| " << threads << " | " << (group ? "yes" : "no") << " | "
                << std::setprecision(0) << m.commits_per_second << " | " << std::setprecision(1)
                << m.commits_per_sync << " | " << m.median_ms << " ms | over " << m.p99_ms
                << " ms |" << std::endl;
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  const double seconds = argc == 3 ? std::atof(argv[2]) : 2;
  if (argc < 2 || argc > 3 || seconds <= 0) {
    std::cerr
        << "usage: blackout_bench FOLDER [SECONDS]\n\n"
           "Creates a database in a new subfolder of FOLDER, which should be on the drive to\n"
           "measure, and deletes it afterwards. SECONDS is the time per measurement.\n";
    return 2;
  }
  try {
    run(argv[1], std::chrono::duration<double>(seconds));
  } catch (const std::exception& error) {
    std::cerr << error.what() << "\n";
    return 1;
  }
}
