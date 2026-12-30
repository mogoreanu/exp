#include "perf/time_histogram.h"

#include <iostream>
#include <ostream>
#include <string>

#include "absl/log/log.h"
#include "gtest/gtest.h"

/*
bazel test --test_output=streamed perf:time_histogram_test
 */

namespace mogo {
namespace {

TEST(StringTest, Test1) {
  // min bucket: < 1000
  // 0: 1000 - 1512
  // 1: 1512 - 2024
  // 2: 2024 - 3048
  TimeHistogram th(1000, 500);

  // Empty histogram shouldn't crash.
  LOG(INFO) << th.ToHumanString();

  // Samples smaller than min should go to last bucket.
  th.AddSample(300);
  ASSERT_EQ(1, th.buckets(64)) << th.ToHumanString();

  // Weird sample, but hey, should work.
  th.AddSample(0);
  ASSERT_EQ(2, th.buckets(64)) << th.ToHumanString();

  // Negative duration.
  th.AddSample(-100);
  ASSERT_EQ(3, th.buckets(64)) << th.ToHumanString();

  // Samples larger than min, but smaller than min + step1 go in first bucket.
  th.AddSample(1300);
  ASSERT_EQ(1, th.buckets(0)) << th.ToHumanString();

  // Second bucket.
  th.AddSample(1800);
  ASSERT_EQ(1, th.buckets(1)) << th.ToHumanString();

  // Second bucket.
  th.AddSample(2500);
  ASSERT_EQ(1, th.buckets(2)) << th.ToHumanString();

  LOG(INFO) << "Success!" << std::endl << th.ToHumanString();
}

TEST(TimeHistogramTest, ExactBucketBoundaries) {
  // cycles_step1 = 500 -> cycles_shift = 9 -> 2^9 = 512.
  // < 1000         -> bucket 64
  // [1000, 1512)   -> bucket 0
  // [1512, 2024)   -> bucket 1
  // [2024, 3048)   -> bucket 2
  // [3048, 5096)   -> bucket 3
  TimeHistogram th(1000, 500);

  th.AddSample(999);
  EXPECT_EQ(th.buckets(64), 1);

  th.AddSample(1000);
  th.AddSample(1511);
  EXPECT_EQ(th.buckets(0), 2);

  th.AddSample(1512);
  th.AddSample(2023);
  EXPECT_EQ(th.buckets(1), 2);

  th.AddSample(2024);
  th.AddSample(3047);
  EXPECT_EQ(th.buckets(2), 2);

  th.AddSample(3048);
  EXPECT_EQ(th.buckets(3), 1);
}

TEST(TimeHistogramTest, ZeroStepAndSpans) {
  // cycles_step1 = 0 -> cycles_shift = 0 -> widths 1, 1, 2, 4, ...
  TimeHistogram th(10, 0);

  th.AddSample(-5);
  th.AddSample(9);
  EXPECT_EQ(th.buckets(64), 2);

  th.AddSample(10);
  EXPECT_EQ(th.buckets(0), 1);

  th.AddSample(11);
  EXPECT_EQ(th.buckets(1), 1);

  th.AddSample(12);
  th.AddSample(13);
  EXPECT_EQ(th.buckets(2), 2);

  th.AddSample(14);
  th.AddSample(17);
  EXPECT_EQ(th.buckets(3), 2);

  // AddSamples batch amortization.
  th.AddSamples(/*total_samples=*/5, /*total_cycles=*/50);  // avg = 10 -> b0
  EXPECT_EQ(th.buckets(0), 6);

  // Verify ToHumanString(cycles=true) prints raw cycles_min_ for underflow.
  std::string out = th.ToHumanString(/*cycles=*/true);
  EXPECT_NE(out.find("< 10 cyc"), std::string::npos) << out;

  // Smoke-test ExplicitSpan and ScopeSpan.
  TimeHistogram span_hist(0, 1);
  {
    auto scope = span_hist.NewScopeSpan();
  }
  auto explicit_span = span_hist.NewExplicitSpan();
  explicit_span.End(3);
  int64_t total = span_hist.buckets(64);
  for (int i = 0; i < 64; ++i) {
    total += span_hist.buckets(i);
  }
  EXPECT_EQ(total, 4);
}

}  // namespace
}  // namespace mogo
