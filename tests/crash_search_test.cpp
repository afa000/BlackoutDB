#include "crash_search.h"

#include <gtest/gtest.h>

namespace blackout::sim {
namespace {

class CrashSearchTest : public ::testing::TestWithParam<Workload> {};

INSTANTIATE_TEST_SUITE_P(Workloads, CrashSearchTest,
                         ::testing::Values(Workload::kLog, Workload::kStore, Workload::kTree),
                         [](const auto& test) {
                           return test.param == Workload::kLog     ? "Log"
                                  : test.param == Workload::kStore ? "Store"
                                                                   : "Tree";
                         });

TEST_P(CrashSearchTest, NoConfirmedDataIsLost) {
  // Each tree scenario does far more work, so try fewer of them. blackout_sim tries more.
  const Report report = search(GetParam(), 0, GetParam() == Workload::kTree ? 4 : 20);
  EXPECT_GT(report.scenarios, 1000u);
  if (report.failure) {
    const Result result = run(*report.failure, true);
    ADD_FAILURE() << result.trace << *result.failure;
  }
}

// If a drive only pretends to sync, no engine can keep its promise. A search that found nothing
// wrong here would not be checking anything.
TEST_P(CrashSearchTest, FindsDataLossOnADriveThatIgnoresSync) {
  const Report report = search(GetParam(), 0, 20, true);
  ASSERT_TRUE(report.failure.has_value());

  const Result first = run(*report.failure, true);
  const Result second = run(*report.failure, true);
  ASSERT_TRUE(first.failure.has_value());
  EXPECT_EQ(first.failure, second.failure);
  EXPECT_EQ(first.trace, second.trace);
}

}  // namespace
}  // namespace blackout::sim
