// Runs the crash search from the command line, and replays single scenarios.

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "crash_search.h"

namespace {

using namespace blackout::sim;

constexpr std::string_view kUsage =
    "usage: blackout_sim [SEEDS]                      search (default: 100 seeds)\n"
    "       blackout_sim replay log|store|tree SEED [CRASH...]\n"
    "\n"
    "CRASH is an operation number and a kind: 7p cuts the power during operation 7,\n"
    "and 7k kills only the process. The first CRASH applies to the first run, and so on.\n";

std::optional<std::uint64_t> parse_number(std::string_view text) {
  std::uint64_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
  return value;
}

constexpr std::pair<std::string_view, Workload> kWorkloads[] = {
    {"log", Workload::kLog}, {"store", Workload::kStore}, {"tree", Workload::kTree}};

std::optional<Scenario> parse_scenario(const std::vector<std::string_view>& args) {
  if (args.size() < 3) return std::nullopt;
  const auto workload =
      std::ranges::find(kWorkloads, args[1], &std::pair<std::string_view, Workload>::first);
  const auto seed = parse_number(args[2]);
  if (workload == std::end(kWorkloads) || !seed) return std::nullopt;

  Scenario scenario{.workload = workload->second, .seed = *seed};
  for (std::size_t i = 3; i < args.size(); ++i) {
    const std::string_view crash = args[i];
    if (crash.empty() || (crash.back() != 'p' && crash.back() != 'k')) return std::nullopt;
    const auto operation = parse_number(crash.substr(0, crash.size() - 1));
    if (!operation) return std::nullopt;
    scenario.crashes.push_back(
        {*operation, crash.back() == 'p' ? CrashKind::kPowerLoss : CrashKind::kProcessKill});
  }
  return scenario;
}

// Prints every step of one scenario. Returns the exit code.
int replay(const Scenario& scenario) {
  const Result result = run(scenario, true);
  std::cout << result.trace;
  if (result.failure) {
    std::cout << "\nFAILED: " << *result.failure << "\n";
    return 1;
  }
  std::cout << "\nOK\n";
  return 0;
}

// Divides the seeds among all processor cores. Seeds are handed out in order, so the failure that
// is reported is always the one with the lowest seed.
Report parallel_search(Workload workload, std::uint64_t seeds) {
  Report total;
  std::mutex mutex;
  std::atomic<std::uint64_t> next_seed = 0;
  std::atomic<bool> stop = false;
  {
    std::vector<std::jthread> threads;
    for (unsigned i = 0; i < std::max(1u, std::thread::hardware_concurrency()); ++i) {
      threads.emplace_back([&] {
        while (!stop) {
          const std::uint64_t seed = next_seed++;
          if (seed >= seeds) return;
          const Report report = search(workload, seed, 1);
          const std::lock_guard lock(mutex);
          total.scenarios += report.scenarios;
          total.crashes += report.crashes;
          if (report.failure) {
            stop = true;
            if (!total.failure || seed < total.failure->seed) total.failure = report.failure;
          }
        }
      });
    }
  }  // Waits for all threads.
  return total;
}

int search_all(std::uint64_t seeds) {
  for (const auto& [name, workload] : kWorkloads) {
    const auto start = std::chrono::steady_clock::now();
    const Report report = parallel_search(workload, seeds);
    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
    std::cout << name << ": " << report.scenarios << " scenarios, " << report.crashes
              << " crashes, " << elapsed.count() << " s\n";
    if (report.failure) {
      std::cout << "\nFound a failure. To see it again:\n  blackout_sim replay " << name << " "
                << report.failure->seed;
      for (const CrashPoint& crash : report.failure->crashes) {
        std::cout << " " << crash.operation << (crash.kind == CrashKind::kPowerLoss ? "p" : "k");
      }
      std::cout << "\n\n";
      return replay(*report.failure);
    }
  }
  std::cout << "No failures.\n";
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  const std::vector<std::string_view> args(argv + 1, argv + argc);
  if (args.empty()) return search_all(100);
  if (args[0] == "replay") {
    if (const auto scenario = parse_scenario(args)) return replay(*scenario);
  } else if (args.size() == 1) {
    if (const auto seeds = parse_number(args[0])) return search_all(*seeds);
  }
  std::cerr << kUsage;
  return 2;
}
