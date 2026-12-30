# `ThroughputCounter` — Lock-Free Smearing Throughput Counter

> **Quick Reference (AI & Human Discovery)**
> - **Bazel Target**: `//stat:throughput_counter` (`visibility = public`, header-only)
> - **Test Target**: `//stat:throughput_counter_test`
> - **Namespace**: `mogo`
> - **Files**: `throughput_counter.h`, `throughput_counter_test.cc`
> - **Dependencies**: `//stat:stat_utils`, Abseil (`log`, `log:check`, `base:optimization`)
> - **Thread Safety**: Lock-free, thread-safe for concurrent `Record()` and `GetThroughput()` calls using `std::atomic<int64_t>` with `std::memory_order_relaxed` (see maintenance caveat below).
> - **Status**: Experimental / prototype — **contains known bugs in `CleanupSpans` and short cross-boundary `Record` calls** (see TODOs before using in production).

## Purpose

`ThroughputCounter<kSpanLengthNs, kMonitorSpanCount>` is a lock-free sliding-window counter intended for high-concurrency IO systems where:
1. Multiple threads concurrently record completed operations without mutex contention.
2. Long-running operations (with distinct `start_ns` and `end_ns` timestamps) should have their byte count **smeared proportionally across the time spans they actually occupied**, rather than creating artificial throughput spikes at completion time.

> **IOPS tip**: Because `Record` divides `len` across integer spans, callers counting small integer events (such as IOPS where `len == 1`) should multiply inputs by a fixed scaling factor (e.g., `1000`) and divide `GetThroughput()` by the same factor to avoid integer truncation to zero.

---

## Algorithm & Internal Design

```cpp
template <int64_t kSpanLengthNs, int kMonitorSpanCount>
class ThroughputCounter;
```

- **Storage**: `std::array<std::atomic<int64_t>, kMonitorArraySize> span_bytes_` where `kMonitorArraySize = 2 * kMonitorSpanCount` (double-buffered circular ring so expired spans can be zeroed safely behind the active `kMonitorSpanCount` monitoring window of duration `kMonitorDurationNs = kSpanLengthNs * kMonitorSpanCount`).
- **Indexing**: `SpanIndex(time_ns) = (time_ns / kSpanLengthNs) % kMonitorArraySize`.
- **Recording (`Record(len, end_ns)` and `Record(len, start_ns, end_ns)`)**:
  - If `start_ns` and `end_ns` fall in the same span: single `fetch_add(len, memory_order_relaxed)`.
  - If an operation spans multiple buckets:
    - Clamps `start_ns` to `end_ns - kMonitorDurationNs` so very long operations don't wrap into future buckets.
    - Splits `len` across the partial start span, any interior full spans (`len_per_span`), and the partial end span (putting rounding remainder into the end span).
- **Reading (`GetThroughput(int64_t end_ns)`)**:
  - Sums spans covering the trailing **1 second** (`duration_ns = 1'000'000'000LL`, asserting `kMonitorDurationNs >= duration_ns`), plus a proportional slice of the partially overlapping oldest span.
- **Mandatory Background Cleanup (`CleanupSpans(last_cleanup_ns, now_ns)`)**:
  - Because `Record` only performs `fetch_add` (never overwrites old buckets), callers **must** periodically call `CleanupSpans` to zero expired buckets before the ring wraps around after `kMonitorArraySize * kSpanLengthNs` — otherwise stale values get re-added into future windows.

---

## API Reference

```cpp
namespace mogo {

template <int64_t kSpanLengthNs, int kMonitorSpanCount>
class ThroughputCounter {
 public:
  ThroughputCounter();

  void Record(int64_t len, int64_t end_ns);
  void Record(int64_t len, int64_t start_ns, int64_t end_ns);

  // Returns total units recorded over the trailing 1 second ending at end_ns.
  int64_t GetThroughput(int64_t end_ns) const;

  // Intended to zero out expired spans and return their drained values.
  // WARNING: See bug in TODOs below before relying on this method.
  std::vector<int64_t> CleanupSpans(int64_t last_cleanup_ns, int64_t now_ns);

  std::string ToDebugString(int64_t now_ns) const;
};

}  // namespace mogo
```

### Build & Test

```bash
bazel test --test_output=streamed //stat:throughput_counter_test
```

Currently tests `BasicAligned`, `BasicUnaligned`, `BasicQarter`, and `BasicDecay` on `ThroughputCounter<100ms, 10>` (all single-threaded, without invoking `CleanupSpans`).

---

## TODO / Future Improvements

### Critical Bugs (Fix Before Production Use)
- [ ] **Fix `CleanupSpans` zeroing active spans instead of expired spans** (`throughput_counter.h`): Lines 106–119 compute `last_unused_span_ns = now_ns - kMonitorDurationNs` and `last_cleanup_unused_ns = last_cleanup_ns - kMonitorDurationNs`, then **ignore both variables** and zero spans in `[now_ns - cleanup_spans * kSpanLengthNs, now_ns)`—which wipes live data instead of expired buckets! Update the loop to clean the expired range behind `now_ns - kMonitorDurationNs` and add unit tests covering ring wrap-around.
- [ ] **Fix division-by-zero in `Record(len, start_ns, end_ns)` on short cross-boundary operations**: When `start_span_abs != end_span_abs` but `end_ns - start_ns < kSpanLengthNs` (e.g., a 20 ms IO crossing a 100 ms span boundary), `duration_spans = duration_ns / kSpanLengthNs` evaluates to `0`, causing integer division by zero in `len_per_span = len / duration_spans`. Compute proportions directly in nanoseconds (`len * overlap_ns / duration_ns`) instead of dividing by `duration_spans`.
- [ ] **Guard against `start_ns > end_ns` and negative timestamps**: `SpanIndex` uses raw `%` (which returns negative indices for `time_ns < 0`, causing out-of-bounds array access) and `RoundUp` asserts `CHECK_LE(0, value)`. Use `PositiveModulo` from `stat/stat_utils.h` or enforce unsigned/non-negative monotonic timestamps.

### Design, Performance & API
- [ ] **Un-hardcode the 1-second window in `GetThroughput(end_ns)`**: Currently `duration_ns = 1'000'000'000LL` is hardcoded. Allow querying an arbitrary window `<= kMonitorDurationNs` (or derive it from `kMonitorDurationNs`), and check for non-exact `duration_ns % kSpanLengthNs`.
- [ ] **Prevent false sharing across atomic buckets**: `std::array<std::atomic<int64_t>, kMonitorArraySize>` packs 8 adjacent spans into one 64-byte cache line; threads updating nearby spans or running `CleanupSpans` alongside `Record` will contend on the same cache line. Consider cache-line alignment or sharded thread-local accumulators if high contention is observed.
- [ ] **Track `last_cleanup_ns` internally (or via an atomic cursor)** so callers don't have to manage `last_cleanup_ns` manually and risk missing or double-cleaning spans.
- [ ] **Validate template parameters with `static_assert`**: Enforce `kSpanLengthNs > 0` and `kMonitorSpanCount > 0`, and reuse `mogo::IsPowerOfTwo` from `stat/stat_utils.h` instead of duplicating `IsPowerOf2`.

### Testing & Cleanup
- [ ] **Add unit tests for `CleanupSpans`, ring-buffer wrap-around, short cross-boundary `Record` calls, and multi-threaded concurrent `Record` + `GetThroughput` + `CleanupSpans`**.
- [ ] **Remove the ~240 lines of commented-out `ApproxCounter` tests** at the bottom of `throughput_counter_test.cc` (and fix the typo `BasicQarter` → `BasicQuarter`).
