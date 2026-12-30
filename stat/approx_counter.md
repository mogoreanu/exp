# `ApproxCounter` — Sliding-Window Rate Counter

> **Quick Reference (AI & Human Discovery)**
> - **Bazel Target**: `//stat:approx_counter` (`visibility = public`, header-only)
> - **Test Target**: `//stat:approx_counter_test`
> - **Namespace**: `mogo`
> - **Files**: `approx_counter.h`, `approx_counter_test.cc`
> - **Dependencies**: `//stat:stat_utils`, Abseil (`time`, `log`, `log:check`, `base:optimization`)
> - **Thread Safety**: **Thread-compatible, NOT thread-safe.** Synchronize externally when accessed from multiple threads.

## Purpose

`ApproxCounter` continuously estimates bytes (or requests) recorded over a trailing sliding window of length `interval` (default `1s`) in $O(1)$ space and time, with no background cleanup thread required.

It is ideal when you have a single-threaded or already-synchronized hot path (such as a rate limiter loop, as in `//token_bucket:token_bucket_demo`) and want an inexpensive, smooth approximation of recent throughput or request rate.

---

## Algorithm & Internal Design

The window `kInterval` is divided into `kSpansPerInterval = 16` fixed-width sub-intervals of length `kSpanLength = kInterval / 16`:

```text
span_bytes_ (circular buffer of 16 completed spans) + cur_span_bytes_ (active span)

  [oldest: SpanAt(cur_span_)] [ ... 15 newer completed spans ... ] [cur_span_bytes_]
  |<-- linearly decayed by fraction elapsed in current span -->|   |<- active span ->|
```

- **Recording (`RecordRequest(int64_t len, absl::Time now)`)**:
  - **Fast path (`now < cur_span_end_`)**: Simply executes `cur_span_bytes_ += len`.
  - **Span rollover (`now >= cur_span_end_`)**:
    - Computes `new_span = (now - absl::UnixEpoch()) / kSpanLength`.
    - If `new_span - cur_span_ > kSpansPerInterval + 1` (long idle gap): zeroes all 16 buckets and jumps directly to `new_span`.
    - Otherwise: flushes `cur_span_bytes_` into `SpanAt(cur_span_)` (overwriting the oldest bucket), zeroes any skipped empty spans between `cur_span_` and `new_span`, and sets `cur_span_bytes_ = len`.
- **Reading (`GetBytesPerInterval(absl::Time now)` / `GetBytesPerSecond(absl::Time now)`)**:
  - Optimized for frequent queries while `now < cur_span_end_`: sums `cur_span_bytes_` and all 16 buckets in `span_bytes_`, then subtracts `r * SpanAt(cur_span_)` where `r = (now - cur_span_start) / kSpanLength` is the fraction of the oldest span that has slid out of the window.
  - If `now >= cur_span_end_` (no recent writes): walks forward from the oldest span, subtracting fully expired buckets and linearly decaying the boundary bucket (or returning `0` if even `cur_span_end_ <= now - kInterval`).
  - If `now` moved backwards before `cur_span_start`: returns `all_bytes - cur_span_bytes_`.
- **Accuracy**: Exact for all 15 interior spans; linearly interpolates only the oldest boundary span (max error bounded by roughly $1/16$ of traffic variance in the expiring bucket, tested within `<5%` on jittery workloads and near-exact on steady workloads).

---

## API Reference

```cpp
namespace mogo {

class ApproxCounter {
 public:
  ApproxCounter(absl::Time now, const absl::Duration interval);
  explicit ApproxCounter(absl::Time now);  // Defaults to interval = 1s

  void RecordRequest(int64_t len, absl::Time now);
  double GetBytesPerSecond(absl::Time now) const;
  double GetBytesPerInterval(absl::Time now) const;
  std::string ToDebugString() const;
};

}  // namespace mogo
```

### Build & Test

```bash
bazel test --test_output=streamed //stat:approx_counter_test
```

`approx_counter_test.cc` runs parameterized tests across intervals `1s, 2s, 4s, 8s, 16s, 32s, 64s, 128s` up to `2000 MiB/s`, plus idle-skip (`SkipSpansTest`, `BigSkipTest`), backward-time (`SkipBackTest`), pre-epoch (`BadTimeTest`), and jittered-traffic accuracy tests (`DisplayThroughput`).

---

## TODO / Future Improvements

### Design & API
- [ ] **Make `ApproxCounter` copy- and move-assignable**: `kInterval` and `kSpanLength` are currently `const` members, which implicitly deletes `operator=` (forcing `approx_counter_test.cc` to use placement `new (&counter_) ApproxCounter(...)`). Make them non-const or provide a `Reset(now, interval)` method.
- [ ] **Parameterize `kSpansPerInterval` (template parameter with default `16`)**: Allow callers to trade a few extra bytes of state for higher accuracy (e.g., 32 or 64 spans) without duplicating code.
- [ ] **Consider unit-agnostic method aliases or naming**: `ApproxCounter` is already used to count requests/sec (not bytes) in `token_bucket_demo.cc`; generic names like `Record(value, now)` / `GetRatePerSecond(now)` / `GetCountPerInterval(now)` would clarify that it tracks arbitrary quantities.
- [ ] **Document or harden backward-time behavior in `RecordRequest`**: Currently, if `now < cur_span_end_ - kSpanLength` (time moves backwards past the current span), `RecordRequest` hits the `now < cur_span_end_` fast path and silently adds `len` to `cur_span_bytes_` rather than placing it in an earlier span or rejecting it.
- [ ] **Validate `interval > absl::ZeroDuration()`** in the constructor (`CHECK_GT(interval, absl::ZeroDuration())`) to prevent division by zero in `kSpanLength`.

### Cleanup
- [ ] **Use full repo-relative include `"stat/stat_utils.h"`** instead of `"stat_utils.h"` in `approx_counter.h` (and `"stat/approx_counter.h"` in `approx_counter_test.cc`).
- [ ] **Rename test fixture in `approx_counter_test.cc`**: The fixture is currently named `ThroughputCounterTest` (historical leftover) and has commented-out `TimeSeries` references.
- [ ] **Add a `GetBytesPerSecond` / `RecordRequest` microbenchmark** using Google Benchmark to track hot-path latency.
