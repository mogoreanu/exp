# `perf` — Cycle-Clock Timing, Bit-Scan Histograms & Jitter Measurement

> **Quick Reference (AI & Human Discovery)**
> - **Bazel Targets**:
>   - `//perf:bits` (`Fls64`, `Fls64Bsr`, `Histogram<TSample, TBucket>`, `Histogram32`, `Histogram64`, header-only, `visibility = public`)
>   - `//perf:bits_bin` (code-generation / disassembly inspection binary for `Fls64` & `Histogram::GetBucket`)
>   - `//perf:cycle_clock_utils` (`CycleClock`, `CycleClockUtils`, free cycle↔duration helpers, `visibility = public`)
>   - `//perf:tightloop_lib` & `//perf:tightloop` (static CLI binary for tight-loop / sleep-jitter profiling, `visibility = public`) — see [`tightloop.md`](tightloop.md)
>   - `//perf:time_histogram` (`TimeHistogram`, `TimeHistogramSpan`, `TimeHistogramScopeSpan`, `visibility = public`) — see [`time_histogram.md`](time_histogram.md)
>   - Tests & Benchmarks: `//perf:tightloop_test`, `//perf:time_histogram_test`, `//perf:tightloop_benchmarks` (`benchmark`), `//perf:time_histogram_benchmarks` (`benchmark`)
> - **Namespace**: `mogo`
> - **Dependencies**: Abseil (`base_internal::CycleClock`, `numeric:bits`, `time`, `flags`, `log`, `status`, `strings`), GoogleTest, Google Benchmark.

## Purpose & Component Guide

The `perf` package provides ultra-low-overhead cycle-clock (TSC) instrumentation and logarithmic latency histograms for measuring nanosecond/microsecond loop jitter, OS scheduling delays, and hot-path code spans.

### Quick Selection Guide

| Component | Doc | Thread Safety | Overhead | Use When |
| :--- | :--- | :--- | :--- | :--- |
| `mogo::Histogram` (`//perf:bits`) | Below | **Not thread-safe** | ~0.35 ns/sample (`GetBucket`), branchless | Single-threaded hot loops needing minimum measurement noise (used by `tightloop`) |
| `mogo::TimeHistogram` (`//perf:time_histogram`) | [`time_histogram.md`](time_histogram.md) | **Thread-safe** (atomic relaxed increments) | ~23 ns/RAII scope span (incl. 2× `CycleClock::Now()`) | Instrumenting production/multi-threaded code scopes via RAII or explicit spans |
| `mogo::CycleClockUtils` (`//perf:cycle_clock_utils`) | Below | Read-only after construction | Cached multiply (no division) | Converting between TSC cycles and `absl::Duration` / seconds / microseconds |
| `tightloop` (`//perf:tightloop`, `//perf:tightloop_lib`) | [`tightloop.md`](tightloop.md) | Single-threaded runner | Minimal | Measuring CPU scheduling/IRQ jitter, sleep wake-up consistency, or a custom callback |

---

## Core Utility Libraries

### 1. `bits` (`perf/bits.h`) & `bits_bin` (`perf/bits_bin.cc`)

Provides 64-bit Find-Last-Set (`Fls64`) helpers and a branchless/low-overhead fixed-size log2 `Histogram`.

#### Bit-Scan Functions
- `int Fls64(uint64_t x)`: Returns `0` if `x == 0`, otherwise the 1-based index (`1..64`) of the most significant set bit using `__builtin_clzl` / `__builtin_clzll`.
- `int Fls64Bsr(int64_t x)`: x86-64 inline assembly (`bsrq`) variant that relies on Intel/AMD CPUs leaving the destination register unchanged (`-1`) when `x == 0`. **Not portable to ARM64 or non-x86 architectures.**
- `ToSigned<TSample>` / `ToUnsigned<TSample>`: Type traits mapping 32- and 64-bit integers between signed and unsigned forms.

#### `Histogram<TSample = uint64_t, TBucket = uint64_t>`
Aliases: `Histogram32 = Histogram<uint32_t, uint64_t>`, `Histogram64 = Histogram<uint64_t, uint64_t>`.

- Allocates `kUnderflowBucket + 1` fixed buckets (`33` for 32-bit with underflow at `32`; `64` for 64-bit with underflow at `63`, covering non-negative deltas up to $2^{62}$).
- Parameterized by `(TSample min, int shift)`:
  - **Position `0` (underflow)**: `v < min`
  - **Position `1`**: `min <= v < min + 2^shift`
  - **Position `k` (`k >= 2`)**: `min + 2^(shift + k - 2) <= v < min + 2^(shift + k - 1)`
- **Branchless `GetBucket(TSample v)`**: Precomputes `mask_ = (1ULL << (shift + 1)) - 1` (and `neg_two_min_ = -2 * min` for 64-bit) so `u = ((v - min_) << 1) | mask_` is provably non-zero (bit `0` is always `1`). `__builtin_clzll(u) ^ 63` then compiles to a single `bsrq` instruction with **zero conditional branches, zero `cmov`, and zero variable shift (`sar`)** — just 3 instructions (`leaq`, `orq`, `bsrq`) for `Histogram64` and 4 instructions (`subl`, `addq`, `orq`, `bsrq`) for `Histogram32`.
- **Accessors**: `Add(v)`, `Reset()`, `bucket_count()`, `value_at_pos(pos)`, `range_min_pos(pos)`, `range_max_pos(pos)`, `max_pos()`, `total()`, `GetBucket(v)`. Always prefer `value_at_pos(pos)` over raw `GetBucket(v)` indices, because raw bucket indices are shifted by `shift_` with underflow at `kUnderflowBucket`.

#### `bits_bin` (`perf/bits_bin.cc`)
A non-interactive helper executable whose sole purpose is to keep `main2` (`mogo::Fls64`), `main4` (`MyAbslFls64`), `main_absl_countl_zero`, and `main_get_bucket` un-inlined so developers can inspect generated x86-64 assembly via GDB:

```bash
bazel build -c opt //perf:bits_bin && \
gdb bazel-bin/perf/bits_bin -iex "set auto-load off" -iex "set pagination off" \
  -ex="disass main2" -ex="disass main_absl_countl_zero" -ex="disass main_get_bucket" -ex="exit"
```

---

### 2. `cycle_clock_utils` (`perf/cycle_clock_utils.h` / `perf/cycle_clock_utils.cc`)

Wraps `absl::base_internal::CycleClock` (aliased as `mogo::CycleClock`) with convenience conversions between raw TSC cycle counts and wall-clock durations:

- **`CycleClockUtils` class**: Caches `CycleClock::Frequency()` and precomputed reciprocals (`seconds_per_cycle_`, `usec_per_cycle_`, etc.) on construction to avoid repeated divisions in conversion loops:
  - `SecondsToCycles(double seconds)`
  - `DurationToCycles(absl::Duration duration)`
  - `CyclesToSeconds(int64_t cycles)`
  - `CyclesToDuration(int64_t cycles)`
  - `CyclesToUsec(int64_t cycles)`
- **Free functions** (`mogo::SecondsToCycles`, `DurationToCycles`, `CyclesToSeconds`, `CyclesToDuration`, `CyclesToUsec`): Stateless equivalents querying `CycleClock::Frequency()` on each call.

---

## Build, Test & Benchmark

```bash
# Run all perf unit tests (excluding benchmarks)
bazel test //perf/... --test_tag_filters=-benchmark

# Run microbenchmarks (pin CPU + performance governor for low noise)
bazel test -c opt --test_output=streamed //perf:tightloop_benchmarks
bazel test -c opt --test_output=streamed //perf:time_histogram_benchmarks
```

---

## TODO / Future Improvements

### Bugs, UB & Portability (`bits` and `cycle_clock_utils`)
- [ ] **Guard `Fls64Bsr` behind `#if defined(__x86_64__)`**: Inline `bsrq` assembly breaks compilation on ARM64 and non-x86 platforms; also align its parameter type (`int64_t`) with `Fls64` (`uint64_t`).
- [ ] **Document `Histogram64` upper-bound assumption (`v - min_ < 2^62`)**: Because 64-bit `GetBucket` shifts `(v - min_)` left by 1 bit into 64 bits, deltas in `[2^62, 2^63)` (~48+ years at 3 GHz) collide with the underflow bucket `63`.
- [ ] **Consider native `lzcnt` / ARM64 `clz` specialization in `Histogram::GetBucket`**: When compiled with `-mlzcnt` or on ARM64, using `__builtin_clzll(u)` directly without `^ 63` saves one instruction (reversing the cold-path lookup in `value_at_pos`).
- [ ] **Fix missing `const` qualifiers and headers in `cycle_clock_utils`**:
  - Mark all `CycleClockUtils` conversion methods as `const`, and add `#include <cmath>` (for `std::round`) in `cycle_clock_utils.h`.
- [ ] **Reduce reliance on `absl::base_internal::CycleClock`**: Abseil's `base_internal` headers are private and may break across Abseil upgrades (as already noted in `MODULE.bazel`). Consider wrapping behind a local platform abstraction (or `std::chrono::steady_clock` fallback).

### Cleanup & Testing
- [ ] **Consolidate duplicate `Fls64` implementations**: Both `perf/bits.h` (`mogo::Fls64`) and `perf/time_histogram.h` (`mogo::internal::Fls64`) define `Fls64` separately.
- [ ] **Clean up dead code in `cycle_clock_utils.cc` / `bits_bin.cc`**: Remove unused `cycles_per_ms_`/`ms_per_cycle_`/`cycles_per_usec_` fields (or expose accessors), remove commented-out `LowLevelCallOnce`, remove unused `"benchmark/benchmark.h"` from `bits_bin.cc`, and remove UB `__builtin_clz(0)` calls from `tightloop_test.cc`.
- [ ] **Add dedicated unit tests for `cycle_clock_utils`** (currently untested directly) and for `Histogram64` boundary values (`0`, `min - 1`, `min`, overflow).
- [ ] **See subsystem-specific TODOs**:
  - [`tightloop.md`](tightloop.md#todo--future-improvements)
  - [`time_histogram.md`](time_histogram.md#todo--future-improvements)
