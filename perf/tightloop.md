# `tightloop` & `tightloop_lib` — CPU Cycle & Sleep Jitter Profiler

> **Quick Reference (AI & Human Discovery)**
> - **Bazel Targets**:
>   - `//perf:tightloop_lib` (`SetupEnvironment`, `PrintHistogram`, `RunLoop<T>`, Abseil flags, `visibility = public`)
>   - `//perf:tightloop` (statically linked CLI executable, `visibility = public`)
>   - `//perf:tightloop_test` (tests `bits.h` / `Histogram32`)
>   - `//perf:tightloop_benchmarks` (Google Benchmark for `Histogram32::GetBucket`, tagged `benchmark`)
> - **Namespace**: `mogo`
> - **Files**: `tightloop_lib.h`, `tightloop_lib.cc`, `tightloop.cc`, `tightloop_test.cc`, `tightloop_benchmarks.cc`
> - **Dependencies**: `//perf:bits`, `//perf:cycle_clock_utils`, Abseil (`flags`, `log`, `status`, `strings`, `time`)
> - **Platform**: Linux (uses `sched_setaffinity` for CPU pinning; TSC clock via `CycleClock`).

## Purpose

`tightloop` measures micro-level CPU execution latency, OS scheduler / interrupt (IRQ) jitter, and sleep wake-up consistency by spinning a tight loop backed by the CPU Timestamp Counter (`CycleClock::Now()`) and recording every iteration's cycle delta into a `mogo::Histogram64`.

`tightloop_lib` extracts the measurement engine as a reusable template `mogo::RunLoop(callback)` so other binaries can profile arbitrary per-iteration callbacks using the exact same CLI flags, CPU pinning, sleep modes, and histogram formatting.

---

## Architecture & API (`tightloop_lib.h` / `tightloop_lib.cc`)

### Public Functions

```cpp
namespace mogo {

// Applies --processor_affinity (if != -1) and resolves [cycles_min, cycles_shift]
// from either --cycles_* or --duration_* flags (default: 1us min, Fls64(min) shift).
std::pair<uint64_t, uint64_t> SetupEnvironment();

// Formats non-zero histogram buckets as an aligned ASCII table (and optional CSV
// when --print_csv=true) showing sample counts, cycle ranges, durations, and
// cumulative / per-bucket percentages.
void PrintHistogram(mogo::Histogram64& h);

// Runs the sampling loop for --run_duration, invoking callback(int64_t cycles)
// on every iteration, then prints the resulting Histogram64.
template <typename T>
absl::Status RunLoop(T&& callback);

}  // namespace mogo
```

### Internal Helper: `ConsoleTable` (`tightloop_lib.cc`)
Simple ASCII column-aligned table renderer used by `PrintHistogram` to print columns `Count`, `Cyc`, `Microseconds`, `% tot`, and `% this`.

### Three Measurement Modes in `RunLoop`

1. **Hot Loop Mode** (`--sleep_duration < 0`, default):
   Measures back-to-back iterations of `callback(clocks_prev)` + `CycleClock::Now()` + `h.Add(...)`. Captures baseline loop overhead (~7–12 ns) and reveals OS preemptions, timer ticks, SMIs, and cache/branch stalls in the tail buckets.
2. **Sleep Jitter Mode** (`--sleep_duration >= 0`, `--exclude_sleep=false`):
   Measures `absl::SleepFor(sleep_duration)` + `callback` combined. Ideal for benchmarking Linux timer slack and wake-up latency jitter.
3. **Pipeline-Drained Callback Mode** (`--sleep_duration >= 0`, `--exclude_sleep=true`):
   Sleeps for `--sleep_duration` before sampling `clocks_prev`, then measures *only* `callback(clocks_prev)`. Useful for measuring cold-pipeline / cold-cache latency of a callback.

---

## Executable: `tightloop` (`tightloop.cc`)

Runs `mogo::RunLoop([](int64_t) {})` (empty callback) to characterize raw host CPU/OS jitter or sleep wake-up jitter. Built with `features = ["fully_static_link"]` and `linkstatic = 1` for easy deployment onto target machines.

### CLI Flags

| Flag | Default | Description |
| :--- | :--- | :--- |
| `--run_duration` | `3s` | Total sampling window (`absl::Duration`, e.g., `10s`) |
| `--processor_affinity` | `-1` | Linux CPU core index to pin to via `sched_setaffinity` (`-1` = do not pin) |
| `--cycles_min` | `-1` | Underflow threshold in cycles (overrides `--duration_min` if `>= 0`) |
| `--cycles_shift` | `-1` | Log2 bucket scale shift in cycles (overrides `--duration_shift` if `>= 0`) |
| `--duration_min` | `-1us` | Underflow threshold as `absl::Duration` (fallback default: `1us`) |
| `--duration_shift` | `-1us` | First-bucket width as `absl::Duration` (converted via `Fls64(DurationToCycles(...))`) |
| `--sleep_duration` | `-1us` | Sleep interval per iteration (`< 0` disables sleeping → hot loop) |
| `--exclude_sleep` | `false` | If `true`, exclude `SleepFor` time from the histogram sample |
| `--print_csv` | `false` | Also print `Count,Cycles,Microseconds` CSV before the human-readable table |

### Usage Examples

```bash
# Quick hot-loop jitter run (10 seconds, 10-cycle floor, 1-cycle initial step)
bazel run -c opt //perf:tightloop -- \
  --run_duration=10s --cycles_min=10 --cycles_shift=0

# Low-noise pinned run on core 0 with performance CPU governor
sudo cpufreq-set -r -g performance
bazel build -c opt --dynamic_mode=off //perf:tightloop
taskset -c 0 bazel-bin/perf/tightloop \
  --cycles_min=10 --cycles_shift=0 --run_duration=10s

# Sleep wake-up consistency benchmark (4ms sleep)
bazel run -c opt //perf:tightloop -- \
  --run_duration=10s --duration_min=4ms --duration_shift=3us --sleep_duration=4000us
```

---

## TODO / Future Improvements

### Bugs & Correctness
- [ ] **Check `sched_setaffinity` return value in `SetupEnvironment()`**: Currently ignores errors (e.g., invalid CPU ID or `EPERM`), silently running unpinned; log or return `absl::ErrnoToStatus`.
- [ ] **Guard against empty histogram (`total_sample_count == 0`) in `PrintHistogram`**: Integer division by `total_sample_count` divides by zero if `PrintHistogram` is ever called on an empty `Histogram64` (e.g., `--run_duration=0s` or standalone caller).
- [ ] **Fix misleading table header and CSV precision in `PrintHistogram`**:
  - The ASCII table column is labeled `"Microseconds"` even though it prints `absl::Duration` strings (`ns`, `us`, `ms`). Rename to `"Duration"`.
  - CSV output uses `ccu.CyclesToUsec(...)` (integer microseconds), truncating sub-microsecond buckets to `0`; consider outputting nanoseconds or `absl::Duration` alongside cycles, and printing both `range_min` and `range_max`.
- [ ] **Pass current timestamp to `callback` in sleep-included mode**: In `RunLoop` when `sleep_duration >= 0 && !exclude_sleep`, `callback(clocks_prev)` receives the pre-sleep cycle count rather than the wake-up cycle count.
- [ ] **Check CPU TSC invariants at startup**: Warn if `/proc/cpuinfo` lacks `constant_tsc` / `nonstop_tsc` or if `CyclesToDuration` produces negative deltas across cores when unpinned.

### API, Performance & Testing
- [ ] **Add unit tests for `tightloop_lib`**: `tightloop_test.cc` currently only tests `perf/bits.h` (`Fls64`, `Fls64Bsr`, `Histogram32`) and never links or tests `tightloop_lib` (`SetupEnvironment`, `PrintHistogram`, `RunLoop`). Split `bits_test.cc` out and add dedicated `tightloop_lib_test.cc`.
- [ ] **Take `const mogo::Histogram64&` in `PrintHistogram`** once `Histogram::total()` is made `const`, and return/accept an `std::ostream&` instead of hardcoding `std::cout` so output is unit-testable.
- [ ] **Defer `ConsoleTable::CalculateColumnWidths()` to `Print()`**: Currently recalculates all column widths on every `AddRow()` ($O(R^2)$).
- [ ] **Add percentile summary (p50, p90, p99, p99.9, p99.99, max)** and support fractional percentage formatting (currently truncates `< 1%` tail buckets to `0%`, hiding important tail counts).
- [ ] **Support `SIGINT` graceful stop** so long runs (`--run_duration=1h`) still print the collected histogram when interrupted with Ctrl+C.
