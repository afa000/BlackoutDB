#include "crash_search.h"

#include <algorithm>
#include <exception>
#include <map>
#include <random>
#include <span>
#include <utility>

#include "btree.h"
#include "log.h"
#include "store.h"

namespace blackout::sim {
namespace {

struct Violation {
  std::string message;
};

std::string describe(const std::vector<std::string>& records) {
  std::string out = "[";
  for (const std::string& record : records) out += " " + record;
  return out + " ]";
}

std::string describe(const std::map<std::string, std::string>& values) {
  std::string out = "{";
  for (const auto& [key, value] : values) {
    // Shows only the start of long keys and values. That is enough to tell them apart.
    out += " " + key.substr(0, 1) + "=" + value.substr(0, 4);
    if (value.size() > 4) out += "+" + std::to_string(value.size() - 4);
  }
  return out + " }";
}

// Tracks which states would be correct to find after a crash.
template <typename State>
class Expected {
 public:
  // Call before making a change, because a crash during the change may or may not keep it.
  void attempt(State next) { allowed_.push_back(std::move(next)); }

  // Call once the change is promised to be safe. Older states are no longer acceptable.
  void confirm() { allowed_.erase(allowed_.begin(), allowed_.end() - 1); }

  const State& latest() const { return allowed_.back(); }

  void check_recovered(const State& found) {
    if (std::ranges::find(allowed_, found) == allowed_.end()) {
      std::string message = "recovered " + describe(found) + "\nbut expected ";
      for (std::size_t i = 0; i < allowed_.size(); ++i) {
        message += (i == 0 ? "" : "\n          or ") + describe(allowed_[i]);
      }
      throw Violation{message};
    }
    // The caller has now seen this state, so a later crash must not change it.
    allowed_ = {found};
  }

 private:
  std::vector<State> allowed_{State{}};
};

// Makes up the work. Every value is different, so old data that reappears is always recognized.
class Work {
 public:
  explicit Work(std::uint64_t seed)
      : random_(seed), steps_(1 + seed % 5), key_size_(seed % 2 == 0 ? 1 : 900) {}

  std::uint64_t steps() const { return steps_; }
  std::size_t key_size() const { return key_size_; }  // Used only for trees.
  std::uint64_t below(std::uint64_t limit) { return random_() % limit; }

  // Mostly the same length, because equal sizes let old and new records line up exactly.
  std::string new_value() {
    std::string value = std::to_string(1000 + ++values_);
    if (below(4) == 0) value.append(below(30), '.');
    return value;
  }

 private:
  std::mt19937_64 random_;
  std::uint64_t steps_;
  std::size_t key_size_;
  std::uint64_t values_ = 0;
};

struct LogRun {
  using State = std::vector<std::string>;

  LogRun(SimDisk& disk, Expected<State>& expected) : expected_(expected) {
    State found;
    log_.emplace(disk, "log", [&](std::span<const std::byte> record) {
      found.emplace_back(reinterpret_cast<const char*>(record.data()), record.size());
    });
    disk.note("  recovered " + describe(found));
    expected.check_recovered(found);
  }

  void step(Work& work) {
    for (std::uint64_t i = 1 + work.below(3); i > 0; --i) {
      State next = expected_.latest();
      next.push_back(work.new_value());
      expected_.attempt(next);
      log_->append(std::as_bytes(std::span(next.back())));
    }
    log_->sync();
    expected_.confirm();
  }

  Expected<State>& expected_;
  std::optional<Log> log_;
};

struct StoreRun {
  using State = std::map<std::string, std::string>;

  StoreRun(SimDisk& disk, Expected<State>& expected) : expected_(expected), store_(disk, "store") {
    State found;
    for (const char* key : kKeys) {
      if (const auto value = store_.get(key)) found[key] = *value;
    }
    disk.note("  recovered " + describe(found));
    expected.check_recovered(found);
    if (store_.size() != found.size()) throw Violation{"the store contains a key nobody wrote"};
  }

  void step(Work& work) {
    State next = expected_.latest();
    const std::string key = kKeys[work.below(std::size(kKeys))];
    if (work.below(10) < 7) {
      const std::string value = next[key] = work.new_value();
      expected_.attempt(next);
      store_.put(key, value);
    } else {
      next.erase(key);
      expected_.attempt(next);
      store_.remove(key);
    }
    expected_.confirm();
  }

  static constexpr const char* kKeys[] = {"a", "b", "c"};

  Expected<State>& expected_;
  Store store_;
};

// Large entries make a few keys fill several pages. With long keys, inner pages fill up as well,
// and the tree becomes three levels tall. With so little memory, pages are evicted all the time,
// and the small log limit causes a checkpoint every few transactions.
struct TreeRun {
  using State = std::map<std::string, std::string>;

  TreeRun(SimDisk& disk, Expected<State>& expected)
      : disk_(disk), expected_(expected), tree_(disk, "tree", 2, 4 * kPageSize) {
    const State found = contents();
    disk.note("  recovered " + describe(found));
    expected.check_recovered(found);
    tree_.check();
  }

  void step(Work& work) {
    {
      State next = expected_.latest();
      BTree::Transaction transaction = tree_.begin();
      for (std::uint64_t i = 1 + work.below(12); i > 0; --i) {
        const std::string key(work.key_size(), static_cast<char>('a' + work.below(26)));
        if (work.below(10) < 7) {
          std::string value = work.new_value();
          value.resize(4 + work.below(BTree::kMaxEntrySize - key.size() - 3), '.');
          transaction.put(key, value);
          next[key] = value;
        } else {
          transaction.remove(key);
          next.erase(key);
        }
      }
      const std::uint64_t choice = work.below(10);
      if (choice < 5) {
        disk_.note("  commit " + describe(next));
        expected_.attempt(next);
        transaction.commit();
        expected_.confirm();
      } else if (choice < 8) {
        // Not confirmed yet, like the commit of a thread that is still waiting for the sync.
        disk_.note("  commit without sync " + describe(next));
        expected_.attempt(next);
        transaction.commit_without_sync();
      } else {
        disk_.note("  undo a transaction");
      }
    }
    const State found = contents();
    if (found != expected_.latest()) {
      throw Violation{"without a crash, the tree contains " + describe(found) + "\nbut expected " +
                      describe(expected_.latest())};
    }
  }

  State contents() const {
    State found;
    tree_.scan("", [&](std::string_view key, std::string_view value) {
      found.emplace(key, value);
      return true;
    });
    return found;
  }

  SimDisk& disk_;
  Expected<State>& expected_;
  BTree tree_;
};

template <typename Run>
void play(const Scenario& scenario, SimDisk& disk, Result& result) {
  Expected<typename Run::State> expected;
  Work work(scenario.seed);

  const auto do_run = [&] {
    try {
      disk.note("run " + std::to_string(result.operations.size() + 1));
      Run run(disk, expected);
      for (std::uint64_t i = 0; i < work.steps(); ++i) run.step(work);
    } catch (const Crashed&) {
    }
    result.operations.push_back(disk.operations());
  };

  for (const CrashPoint& crash : scenario.crashes) {
    disk.crash_during(crash.operation);
    do_run();
    disk.restart(crash.kind);
  }
  // Finish with an undisturbed run, then cut the power once more. By then everything is confirmed,
  // so all of it must still be there.
  do_run();
  disk.restart(CrashKind::kPowerLoss);
  disk.note("final check");
  Run(disk, expected);
}

}  // namespace

Result run(const Scenario& scenario, bool with_trace) {
  SimDisk disk(scenario.seed);
  if (scenario.ignore_syncs) disk.ignore_syncs();
  if (with_trace) disk.enable_trace();

  Result result;
  try {
    switch (scenario.workload) {
      case Workload::kLog:
        play<LogRun>(scenario, disk, result);
        break;
      case Workload::kStore:
        play<StoreRun>(scenario, disk, result);
        break;
      case Workload::kTree:
        play<TreeRun>(scenario, disk, result);
        break;
    }
  } catch (const Violation& violation) {
    result.failure = violation.message;
  } catch (const std::exception& error) {
    // The simulated disk never reports errors, so the engine has no reason to give up.
    result.failure = std::string("the engine stopped with an error: ") + error.what();
  }
  result.trace = disk.trace();
  return result;
}

Report search(Workload workload, std::uint64_t first_seed, std::uint64_t seeds, bool ignore_syncs) {
  constexpr CrashKind kKinds[] = {CrashKind::kPowerLoss, CrashKind::kProcessKill};
  Report report;

  // Returns the number of operations in the run after the listed crashes, or nothing on failure.
  const auto try_scenario = [&](const Scenario& scenario) -> std::optional<std::uint64_t> {
    const Result result = run(scenario);
    ++report.scenarios;
    report.crashes += scenario.crashes.size() + 1;  // Plus the power cut that ends every scenario.
    if (result.failure) {
      report.failure = scenario;
      return std::nullopt;
    }
    return result.operations.back();
  };

  for (std::uint64_t seed = first_seed; seed < first_seed + seeds; ++seed) {
    Scenario scenario{.workload = workload, .seed = seed, .ignore_syncs = ignore_syncs};
    const auto first_run = try_scenario(scenario);
    if (!first_run) return report;

    // One past the last operation means a crash after all the work is done.
    for (std::uint64_t first = 1; first <= *first_run + 1; ++first) {
      for (const CrashKind first_kind : kKinds) {
        scenario.crashes = {{first, first_kind}};
        const auto second_run = try_scenario(scenario);
        if (!second_run) return report;

        for (std::uint64_t second = 1; second <= *second_run + 1; ++second) {
          for (const CrashKind second_kind : kKinds) {
            scenario.crashes = {{first, first_kind}, {second, second_kind}};
            if (!try_scenario(scenario)) return report;
          }
        }
      }
    }
  }
  return report;
}

}  // namespace blackout::sim
