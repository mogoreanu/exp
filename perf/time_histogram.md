# `TimeHistogram` — Thread-Safe Cycle-Clock Latency Histogram

> **Quick Reference (AI & Human Discovery)**
> - **Bazel Target**: `//perf:time_histogram` (`visibility = public`)
> - **Test / Benchmark Targets**: `//perf:time_histogram_test`, `//perf:time_histogram_benchmarks` (`benchmark`)
> - **Namespace**: `mogo`
> - **Files**: `time_histogram.h`, `time_histogram.cc`, `time_histogram_test.cc`, `time_histogram_benchmarks.cc`
> - **Dependencies**: `//perf:cycle_clock_utils`, Abseil (`numeric:bits`, `time`, `base_internal::CycleClock`)
> - **Thread Safety**: **Thread-safe & lock-free** for concurrent `AddSample`, `AddSamples`, `NewExplicitSpan`, `NewScopeSpan`, and `buckets()` using `std::atomic<int64_t>` with `std::memory_order_relaxed`.

## Purpose

`TimeHistogram` is a lightweight, thread-safe, lock-free logarithmic latency histogram designed for instrumenting production C++ code paths via RAII scope guards (`TimeHistogramScopeSpan`) or explicit start/end spans (`TimeHistogramSpan`), backed by `CycleClock::Now()`.

Recorded benchmark overhead (`time_histogram_benchmarks.cc`): **~23.2 ns** per full `NewScopeSpan()` construction + destruction cycle (including two `CycleClock::Now()` calls and one atomic increment).

---

## Bucket Layout & Math

`TimeHistogram` stores 64 atomic counters (`std::atomic<int64_t> buckets_[64]`):
- Constructor accepts either `(absl::Duration min, absl::Duration step1)` or `(int64_t cycles_min, int64_t cycles_step1)`.
- Computes `cycles_shift_ = internal::Fls64(cycles_step1)` (where `internal::Fls64(x) = 64 - absl::countl_zero(x)`). Note that `step1` is rounded **up** to the next power of two: e.g., `step1 = 500` → `cycles_shift_ = 9` → first bucket width is $2^9 = 512$.
- Precomputes `neg_two_min_ = -2ULL * cycles_min_` and `mask_ = (1ULL << (cycles_shift_ + 1)) - 1`.
- **Branchless `GetBucketNumber(int64_t elapsed_cycles)`**: Evaluates `u = (2 * uint64_t(elapsed_cycles) + neg_two_min_) | mask_` and returns `__builtin_clzll(u) ^ 63` — compiling to 3 instructions (`leaq`, `orq`, `bsrq`) with **zero branches, zero `cmov`, and zero variable shifts**:

| Raw Bucket (`GetBucketNumber`) | Logical Index (`buckets(index)`) | Elapsed Cycle Range |
| :--- | :--- | :--- |
| `63` (`kUnderflowBucket`) | `64` (`kLogicalUnderflowIndex`) | `elapsed < cycles_min_` (underflow / negative deltas) |
| `cycles_shift_` | `0` | `[cycles_min_, cycles_min_ + 2^cycles_shift_)` |
| `cycles_shift_ + 1` | `1` | `[cycles_min_ + 2^cycles_shift_, cycles_min_ + 2^(cycles_shift_ + 1))` |
| `cycles_shift_ + k` (`k >= 1`) | `k` | `[cycles_min_ + 2^(cycles_shift_ + k - 1), cycles_min_ + 2^(cycles_shift_ + k))` |

*(Covers non-negative cycle deltas up to $2^{62}$, ~48 years at 3 GHz.)*

---

## API Reference

```cpp
namespace mogo {

class TimeHistogram {
 public:
  TimeHistogram(absl::Duration min, absl::Duration step1);
  TimeHistogram(int64_t cycles_min, int64_t cycles_step1);

  // Explicit span: caller must invoke span.End() or span.End(total_samples).
  TimeHistogramSpan NewExplicitSpan();

  // RAII span: automatically calls End() upon scope exit.
  TimeHistogramScopeSpan NewScopeSpan();

  // Direct sample recording (elapsed CPU cycles).
  void AddSample(int64_t cycles);

  // Amortized batch recording: adds `total_samples` to the bucket of
  // `total_cycles / total_samples`.
  void AddSamples(int64_t total_samples, int64_t total_cycles);

  // Logical bucket accessor (index 0.. for normal buckets, 64 = < cycles_min_).
  int64_t buckets(int index) const;

  // Branchless raw bucket index computation (3 instructions: leaq, orq, bsrq).
  int GetBucketNumber(int64_t elapsed_cycles) const;

  // Formats cumulative %, bucket %, count, and range for all active buckets.
  std::string ToHumanString(bool cycles = false) const;
};

class TimeHistogramSpan {
 public:
  void End();
  void End(int64_t total_samples);
};

class TimeHistogramScopeSpan {
 public:
  ~TimeHistogramScopeSpan();  // Records elapsed cycles into parent TimeHistogram
};

}  // namespace mogo
```

### Usage Example

```cpp
mogo::TimeHistogram hist(/*min=*/absl::Microseconds(1),
                         /*step1=*/absl::Microseconds(1));

// Option 1: RAII scope measurement
for (const auto& req : batch) {
  auto span = hist.NewScopeSpan();
  ProcessRequest(req);
}

// Option 2: Explicit span (excludes setup/teardown) or batch amortization
auto span = hist.NewExplicitSpan();
ProcessBatch(batch);
span.End(batch.size());

LOG(INFO) << "\n" << hist.ToHumanString(/*cycles=*/false);
```

### Build, Test & Benchmark

```bash
bazel test --test_output=streamed //perf:time_histogram_test
bazel test -c opt --test_output=streamed //perf:time_histogram_benchmarks
```

---

## TODO / Future Improvements

### Bugs & Safety
- [ ] **Make `TimeHistogramScopeSpan` non-copyable and non-movable (or properly movable)**: Currently the compiler-generated copy constructor allows accidental copying, which would record the same span twice on destruction. Similarly, guard `TimeHistogramSpan::End()` against double-calling (or make it move-only and clear `hist_ = nullptr` after `End()`).
- [ ] **Guard `AddSamples(total_samples, total_cycles)` against `total_samples <= 0`** (currently divides by zero if `total_samples == 0`).
- [ ] **Guard shift overflow in `GetElapsedRangeLow`/`High` for very large `cycles_shift_`** (if `cycles_step1` is huge).

### Features, API & Testing
- [ ] **Add `Reset()`, `TotalCount()`, `Merge(const TimeHistogram&)`, and percentile queries (p50/p90/p99/p99.9)**: Essential for periodic metrics export and aggregating per-thread histograms.
- [ ] **Improve `ToHumanString()` formatting**:
  - Use `absl::Duration` (or auto-scaled `ns`/`us`/`ms`) when `cycles == false` so sub-microsecond buckets don't round to `0 us - 0 us`.
  - Print decimal percentages (e.g. `99.9%`) instead of truncating integer percentages.
- [ ] **Reuse `mogo::Fls64` from `perf/bits.h`** instead of defining a duplicate `mogo::internal::Fls64` in `time_histogram.h` (or share a single `bits` helper).
- [ ] **Add multi-threaded concurrency tests and `absl::Duration` constructor tests** to `time_histogram_test.cc`.
