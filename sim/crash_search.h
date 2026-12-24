#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "sim_disk.h"

namespace blackout::sim {

enum class Workload {
  kLog,    // Appends several records before each sync.
  kStore,  // Random put and remove calls.
  kTree,   // Random transactions on a B+ tree, some of them undone.
};

struct CrashPoint {
  std::uint64_t operation = 0;  // If the run has fewer operations, the crash comes at its end.
  CrashKind kind = CrashKind::kPowerLoss;
};

// One complete test: do some work, crash, recover, do more work, crash again, and so on. A scenario
// always plays out the same way, so a failing one can be repeated.
struct Scenario {
  Workload workload = Workload::kLog;
  std::uint64_t seed = 0;  // Chooses the work and what survives each power failure.
  std::vector<CrashPoint> crashes = {};
  bool ignore_syncs = false;  // Simulate a drive that lies. The search must then find data loss.
};

// The rule every scenario checks after every restart:
//
//   The recovered data must match some moment in the history of changes. It may be no older than
//   the last confirmed change, and whatever was recovered counts as confirmed from then on.
struct Result {
  std::optional<std::string> failure;     // What went wrong, if anything.
  std::vector<std::uint64_t> operations;  // Disk operations in each run, including the last one.
  std::string trace;                      // Every step, if requested.
};

Result run(const Scenario& scenario, bool with_trace = false);

struct Report {
  std::uint64_t scenarios = 0;
  std::uint64_t crashes = 0;
  std::optional<Scenario> failure;  // The first failing scenario. The search stops there.
};

// For each seed, crashes during every operation of the first run and, for each of those, during
// every operation of the second run, which begins with recovery. Tries both kinds of crash each
// time. Lower seeds do less work, so the first failure found tends to be a short one.
Report search(Workload workload, std::uint64_t first_seed, std::uint64_t seeds,
              bool ignore_syncs = false);

}  // namespace blackout::sim
