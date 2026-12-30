#include <cstdint>
#include <string>
#include <vector>

#include "absl/log/log.h"
#include "absl/random/random.h"
#include "benchmark/benchmark.h"
#include "gtest/gtest.h"
#include "perf/time_histogram.h"

/*
sudo cpufreq-set -g performance

bazel build -c opt --dynamic_mode=off perf:time_histogram_benchmarks \
&& taskset -c 0 bazel-bin/perf/time_histogram_benchmarks \
  --benchmark_filter=all \
  --benchmark_repetitions=1 \
  --benchmark_enable_random_interleaving=false

sudo cpufreq-set -g powersave

------------------------------------------------------------------
Benchmark                        Time             CPU   Iterations
------------------------------------------------------------------
BM_TimeHistogram_Simple       23.2 ns         23.2 ns     30216846
*/

namespace mogo {
namespace {

std::vector<int64_t> MakeJitterSamples(size_t count, int64_t min_cycles,
                                       int64_t step1_width) {
  std::vector<int64_t> samples(count);
  absl::InsecureBitGen gen;
  for (size_t i = 0; i < count; ++i) {
    uint32_t r = absl::Uniform<uint32_t>(gen);
    int kind = r & 7;
    if (kind < 3) {
      // Lands in [min_cycles, min_cycles + step1_width) (zero-delta bucket).
      samples[i] = min_cycles + ((r >> 3) % step1_width);
    } else if (kind < 5) {
      // Lands in < min_cycles (underflow bucket).
      samples[i] = (r >> 3) % min_cycles;
    } else {
      // Lands in >= min_cycles + step1_width.
      samples[i] = min_cycles + step1_width + ((r >> 3) % (step1_width * 16));
    }
  }
  return samples;
}

void BM_TimeHistogram_GetBucket0(benchmark::State& state) {
  TimeHistogram h(/*cycles_min=*/100, /*cycles_step1=*/4);  // shift = 3
  int64_t x = 36;
  int64_t sum = 0;
  for (auto s : state) {
    benchmark::DoNotOptimize(x);
    sum += h.GetBucketNumber(x);
  }
  VLOG(2) << sum;
}
BENCHMARK(BM_TimeHistogram_GetBucket0);

void BM_TimeHistogram_GetBucket1(benchmark::State& state) {
  TimeHistogram h(/*cycles_min=*/100, /*cycles_step1=*/4);  // shift = 3
  int64_t x = 150;
  int64_t sum = 0;
  for (auto s : state) {
    benchmark::DoNotOptimize(x);
    sum += h.GetBucketNumber(x);
  }
  VLOG(2) << sum;
}
BENCHMARK(BM_TimeHistogram_GetBucket1);

void BM_TimeHistogram_GetBucket012(benchmark::State& state) {
  TimeHistogram h(/*cycles_min=*/10, /*cycles_step1=*/2);  // shift = 2
  int64_t x = 0;
  int64_t sum = 0;
  for (auto s : state) {
    benchmark::DoNotOptimize(x);
    sum += h.GetBucketNumber(x);
    x += 1;
    x %= 30;
  }
  VLOG(2) << sum;
}
BENCHMARK(BM_TimeHistogram_GetBucket012);

void BM_TimeHistogram_GetBucketJitter(benchmark::State& state) {
  constexpr size_t kNumSamples = 1 << 12;
  // cycles_step1 = 2 -> Fls64(2) = 2 -> width = 4
  auto samples = MakeJitterSamples(kNumSamples, /*min_cycles=*/10,
                                   /*step1_width=*/4);
  TimeHistogram h(/*cycles_min=*/10, /*cycles_step1=*/2);
  size_t idx = 0;
  int64_t sum = 0;
  for (auto s : state) {
    sum += h.GetBucketNumber(samples[idx]);
    idx = (idx + 1) & (kNumSamples - 1);
  }
  benchmark::DoNotOptimize(sum);
}
BENCHMARK(BM_TimeHistogram_GetBucketJitter);

void BM_TimeHistogram_AddSample(benchmark::State& state) {
  TimeHistogram h(/*cycles_min=*/100, /*cycles_step1=*/4);
  int64_t x = 150;
  for (auto s : state) {
    benchmark::DoNotOptimize(x);
    h.AddSample(x);
  }
  VLOG(2) << h.ToHumanString();
}
BENCHMARK(BM_TimeHistogram_AddSample);

void BM_TimeHistogram_AddSampleJitter(benchmark::State& state) {
  constexpr size_t kNumSamples = 1 << 12;
  auto samples = MakeJitterSamples(kNumSamples, /*min_cycles=*/10,
                                   /*step1_width=*/4);
  TimeHistogram h(/*cycles_min=*/10, /*cycles_step1=*/2);
  size_t idx = 0;
  for (auto s : state) {
    h.AddSample(samples[idx]);
    idx = (idx + 1) & (kNumSamples - 1);
  }
  VLOG(2) << h.ToHumanString();
}
BENCHMARK(BM_TimeHistogram_AddSampleJitter);

void BM_TimeHistogram_AddSamples(benchmark::State& state) {
  TimeHistogram h(/*cycles_min=*/100, /*cycles_step1=*/4);
  int64_t total_cycles = 15000;
  int64_t total_samples = 100;
  for (auto s : state) {
    benchmark::DoNotOptimize(total_cycles);
    benchmark::DoNotOptimize(total_samples);
    h.AddSamples(total_samples, total_cycles);
  }
  VLOG(2) << h.ToHumanString();
}
BENCHMARK(BM_TimeHistogram_AddSamples);

void BM_TimeHistogram_ExplicitSpan(benchmark::State& state) {
  TimeHistogram h(1000, 512);
  for (auto s : state) {
    auto span = h.NewExplicitSpan();
    span.End();
  }
  VLOG(2) << h.ToHumanString();
}
BENCHMARK(BM_TimeHistogram_ExplicitSpan);

void BM_TimeHistogram_Simple(benchmark::State& state) {
  TimeHistogram h(1000, 512);
  for (auto s : state) {
    auto scope_span = h.NewScopeSpan();
  }
  VLOG(2) << h.ToHumanString();
}
BENCHMARK(BM_TimeHistogram_Simple);

}  // namespace
}  // namespace mogo
