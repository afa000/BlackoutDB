#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "file.h"

namespace blackout::sim {

enum class CrashKind {
  // The computer loses power. Anything not synced may be lost, damaged or kept.
  kPowerLoss,
  // Only the program dies. The operating system keeps everything it was given, synced or not.
  kProcessKill,
};

// Thrown by the disk operation during which the crash happens. Not a std::exception, so code that
// handles ordinary errors cannot catch it by accident.
struct Crashed {};

// A pretend disk, held in memory, that can crash during any operation.
//
// It is harsher than most real hardware: unsynced writes survive independently of each other, in
// any combination, and a write can be torn at any byte. All of its choices come from the seed, so
// the same seed and the same operations always give the same result.
class SimDisk final : public Directory {
 public:
  explicit SimDisk(std::uint64_t seed) : seed_(seed) {}
  SimDisk(const SimDisk&) = delete;
  SimDisk& operator=(const SimDisk&) = delete;

  std::unique_ptr<File> open(std::string_view name) override;
  void sync() override;

  // Crashes during the given operation, counting from 1 after the last restart. Creating a file,
  // writing, truncating and syncing count as operations. Reading does not.
  void crash_during(std::uint64_t operation) { crash_during_ = operation; }

  // Ends the current run and starts the next one. Files opened before this stop working.
  void restart(CrashKind kind);

  // Operations since the last restart.
  std::uint64_t operations() const { return operations_; }

  // Makes every sync do nothing, like a drive that lies about having saved the data.
  void ignore_syncs() { ignore_syncs_ = true; }

  // Records what happens, for explaining a failure.
  void enable_trace() { tracing_ = true; }
  void note(const std::string& line);
  const std::string& trace() const { return trace_; }

 private:
  friend class SimFile;

  // A write, or a truncate if `is_truncate` is set, that has not been synced.
  struct Change {
    bool is_truncate = false;
    std::uint64_t offset = 0;  // For a truncate, the new size.
    std::vector<std::byte> data;
  };

  struct Contents {
    std::string name;
    std::vector<std::byte> current;  // What the running program sees.
    std::vector<std::byte> durable;  // What is certain to survive a power failure.
    std::vector<Change> unsynced;    // The changes that lead from `durable` to `current`.
    bool name_synced = false;
  };

  static void apply(const Change& change, std::vector<std::byte>& data);

  // Counts an operation. Returns true if the crash happens during it.
  bool begin_operation(const std::string& description);
  void lose_power(Contents& file);
  void survive(const Change& change, std::vector<std::byte>& data);
  std::uint64_t random_below(std::uint64_t limit) { return random_() % limit; }

  std::uint64_t seed_;
  std::mt19937_64 random_;
  std::map<std::string, std::shared_ptr<Contents>, std::less<>> files_;
  std::uint64_t operations_ = 0;
  std::uint64_t total_operations_ = 0;
  std::uint64_t crash_during_ = 0;
  std::uint64_t run_ = 1;
  bool crashed_ = false;
  bool ignore_syncs_ = false;
  bool tracing_ = false;
  std::string trace_;
};

}  // namespace blackout::sim
