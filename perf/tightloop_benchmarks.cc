#include <bitset>
#include <cstdint>
#include <ostream>
#include <vector>

#include "absl/log/log.h"
#include "absl/random/random.h"
#include "benchmark/benchmark.h"
#include "gtest/gtest.h"
#include "perf/bits.h"
#include "perf/time_histogram.h"

/*
sudo cpufreq-set -g performance

bazel build -c opt  --dynamic_mode=off perf:tightloop_benchmarks \
&& taskset -c 0 bazel-bin/perf/tightloop_benchmarks \
  --benchmark_filter=all \
  --benchmark_repetitions=1 \
  --benchmark_enable_random_interleaving=false

sudo cpufreq-set -g powersave

# FLS
Benchmark                    Time(ns)        CPU(ns)     Iterations
-------------------------------------------------------------------
BM_Histogram32GetBucket0            0.826          0.825  848676721
BM_Histogram32GetBucket1            0.827          0.826  848328581
BM_Histogram32GetBucket012          2.97           2.96   236592155

# absl::countl_zero
Benchmark                    Time(ns)        CPU(ns)     Iterations
-------------------------------------------------------------------
BM_Histogram32GetBucket0            0.742          0.741  943017355
BM_Histogram32GetBucket1            0.742          0.741  945192155
BM_Histogram32GetBucket012          2.87           2.86   244212645

# InsecureBitGen
---------------------------------------------------------------------
Benchmark                           Time             CPU   Iterations
---------------------------------------------------------------------
BM_Histogram32GetBucket0         1.37 ns         1.37 ns    474934929
BM_Histogram32GetBucket1        0.692 ns        0.692 ns    756549732
BM_Histogram32GetBucket012       2.70 ns         2.70 ns    254424239
*/

namespace mogo {

void BM_Histogram32GetBucket0(benchmark::State& state) {
  Histogram<uint32_t, uint32_t> h(/*min=*/100, /*shift=*/3);
  uint32_t x = 36;
  uint64_t sum = 0;
  for (auto s : state) {
    benchmark::DoNotOptimize(x);
    sum += h.GetBucket(x);
  }
  VLOG(2) << sum;
}
BENCHMARK(BM_Histogram32GetBucket0);

void BM_Histogram32GetBucket1(benchmark::State& state) {
  Histogram<uint32_t, uint32_t> h(/*min=*/100, /*shift=*/3);
  uint32_t x = 150;
  uint64_t sum = 0;
  for (auto s : state) {
    benchmark::DoNotOptimize(x);
    sum += h.GetBucket(x);
  }
  VLOG(2) << sum;
}
BENCHMARK(BM_Histogram32GetBucket1);

void BM_Histogram32GetBucket012(benchmark::State& state) {
  Histogram<uint32_t, uint32_t> h(/*min=*/10, /*shift=*/2);
  uint32_t x = 0;
  uint64_t sum = 0;
  for (auto s : state) {
    benchmark::DoNotOptimize(x);
    sum += h.GetBucket(x);
    x += 1;
    x %= 30;
  }
  VLOG(2) << sum;
}
BENCHMARK(BM_Histogram32GetBucket012);

void BM_Histogram64GetBucket0(benchmark::State& state) {
  Histogram64 h(/*min=*/100, /*shift=*/3);
  uint64_t x = 36;
  uint64_t sum = 0;
  for (auto s : state) {
    benchmark::DoNotOptimize(x);
    sum += h.GetBucket(x);
  }
  VLOG(2) << sum;
}
BENCHMARK(BM_Histogram64GetBucket0);

void BM_Histogram64AddJitter(benchmark::State& state) {
  constexpr size_t kNumSamples = 1 << 12;
  std::vector<uint64_t> samples(kNumSamples);
  absl::InsecureBitGen gen;
  for (size_t i = 0; i < kNumSamples; ++i) {
    uint32_t r = absl::Uniform<uint32_t>(gen);
    int kind = r & 7;
    if (kind < 3) {
      samples[i] = 10 + ((r >> 3) & 3);  // In [min, min + 2^shift)
    } else if (kind < 5) {
      samples[i] = (r >> 3) % 10;        // < min
    } else {
      samples[i] = 14 + ((r >> 3) & 63); // >= min + 2^shift
    }
  }
  Histogram64 h(/*min=*/10, /*shift=*/2);
  size_t idx = 0;
  for (auto s : state) {
    h.Add(samples[idx]);
    idx = (idx + 1) & (kNumSamples - 1);
  }
  benchmark::DoNotOptimize(h);
}
BENCHMARK(BM_Histogram64AddJitter);

}  // namespace mogo
