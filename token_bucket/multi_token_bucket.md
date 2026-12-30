# `MultiTokenBucket` — Head-of-Line-Blocking-Free Rate Limiter

> **Quick Reference (AI & Human Discovery)**
> - **Bazel Target**: `//token_bucket:multi_token_bucket` (`visibility = public`)
> - **Test Target**: `//token_bucket:multi_token_bucket_test`
> - **Namespace**: `mogo`
> - **Files**: `multi_token_bucket.h`, `multi_token_bucket.cc`, `multi_token_bucket_test.cc`
> - **Dependencies**: Abseil (`time`, `strings`, `log:check`)
> - **Thread Safety**: **Not thread-safe** (external locking required).

## Purpose

In a classic `SimpleTokenBucket`, a single large request of cost `d` pushes `zero_time_` forward by `d`, completely blocking all other requests—even tiny ones—until the bucket recovers. This causes severe **head-of-line (HoL) blocking** in shared queues (e.g., storage or network IO scheduling where a large 1 MiB IO stalls subsequent 4 KiB IOs).

`MultiTokenBucket` mitigates HoL blocking by **borrowing tokens from the future at a fractional refill rate**: instead of consuming 100% of the refill capacity for duration `d`, each admitted request reduces the future refill rate by `10%` (`kRateAdjustmentDelta = 0.1`), smearing its token debt over `10 * d`. Up to **10 concurrent requests** can be admitted before the refill rate drops to `0.0` and new requests are delayed—while preserving the same long-term average throughput (`1s` of tokens per `1s` of wall time).

---

## Algorithm & Data Structure

### Piecewise-Constant Rate Schedule (`rates_`)

`MultiTokenBucket` maintains a fixed-size circular buffer `RateAndEndTime rates_[kRateBucketCount]` (`kRateBucketCount = 16`), representing a monotonically non-decreasing sequence of future refill-rate intervals:

```cpp
struct RateAndEndTime {
  double rate_multiplier;  // Remaining free refill capacity in [0.0, 1.0]
  absl::Time end_time;     // Open upper bound: applies while t < end_time
};
```

#### Key Invariants
1. **Head sentinel (`rates_[head_]`)**: Always has `rate_multiplier == 0.0` (checked within `±kMinRate = 0.0001`). Its `end_time` is the bucket's `zero_time`—the earliest timestamp when `rate_multiplier > 0` resumes and new requests are allowed.
2. **Tail sentinel**: The last active slot always has `{rate_multiplier = 1.0, end_time = absl::InfiniteFuture()}`.
3. **Monotonicity**: Going forward from `head_`, both `end_time` and `rate_multiplier` strictly increase (e.g. `{(0.0, T0), (0.7, T1), (0.9, T2), (1.0, +inf)}`).

```text
Initial state at t = T0:
  head_ -> [rate=0.0, end=T0] -> [rate=1.0, end=+inf]

After TryGetTokens(T0, 10ms)  (deducts 0.1 rate over 100ms):
  head_ -> [rate=0.0, end=T0] -> [rate=0.9, end=T0+100ms] -> [rate=1.0, end=+inf]

After 9 more TryGetTokens(T0, 10ms) (all 10 slots saturated until T0+100ms):
  head_ -> [rate=0.0, end=T0+100ms] -> [rate=1.0, end=+inf]
  (Next request at T0 returns delay = 100ms!)
```

### `TryGetTokens(absl::Time now, absl::Duration d)` Walkthrough

1. **Throttling check**: If `now < rates_[head_].end_time`, assert `|rates_[head_].rate_multiplier| < kMinRate` and return `rates_[head_].end_time - now`.
2. **Burn expired past spans**: Advance `head_` past every span whose `end_time <= now`, then step back one slot and reset `rates_[head_] = {0.0, now}`.
3. **Withdraw `d` tokens from future spans**:
   Walk forward from `i = head_` while `d > 0`:
   - Let `span_rate_delta = min(kRateAdjustmentDelta, rates_[i].rate_multiplier)`.
   - Compute available tokens in this span: `tokens_full_span = span_rate_delta * (rates_[i].end_time - span_start_time)`.
   - **Full span consumption (`tokens_full_span <= d`)**: Subtract `tokens_full_span` from `d` and reduce `rates_[i].rate_multiplier` by `span_rate_delta`. If `rate_multiplier < kMinRate`, advance `head_ = i` (extending the blocked zero-rate window).
   - **Partial span split (`tokens_full_span > d`)**: Compute `time_to_generate_d = d / span_rate_delta`, split slot `i` into `[span_start_time, span_start_time + time_to_generate_d)` with `rate_multiplier - span_rate_delta` and `[..., old_end_time)` with the original `rate_multiplier`, shifting subsequent active slots forward by 1 in the circular buffer, and return `absl::ZeroDuration()`.

---

## API & Introspection

```cpp
class MultiTokenBucket {
 public:
  explicit MultiTokenBucket(absl::Time now);
  absl::Duration TryGetTokens(absl::Time now, absl::Duration d);

  // Supports AbslStringify for logging (prints active spans after head_).
  friend class MultiTokenBucketIntrospector;
};
```

In `multi_token_bucket_test.cc`, `MultiTokenBucketIntrospector` is a friend test helper that snapshots the active `rates_` sequence from `head_` through `absl::InfiniteFuture()` so tests can assert exact split times and rate multipliers.

### Build & Test

```bash
bazel test --test_output=streamed //token_bucket:multi_token_bucket_test
bazel run //token_bucket:token_bucket_demo -- --stderrthreshold=0 --tb_type=multi
```

---

## TODO / Future Improvements

### Bugs & Robustness
- [ ] **Prevent circular buffer overflow (`kRateBucketCount = 16`)**: Splitting a span in `TryGetTokens` only asserts `DCHECK(i != head_)` in debug builds and silently overwrites `rates_[head_]` in optimized builds if more than 14 future rate-change boundaries accumulate simultaneously. Verify the theoretical maximum split count for a given `kRateAdjustmentDelta` (or merge/coalesce adjacent spans with equal rates, or use a dynamically sized/larger buffer or min-heap of expiry times).
- [ ] **Eliminate floating-point drift on `rate_multiplier`**: Repeatedly subtracting `0.1` accumulates IEEE-754 rounding error (currently papered over by `kMinRate = 0.0001`). Represent rate capacity as integer units (e.g., `int remaining_slots` out of `max_concurrency = 10`) for exact arithmetic and simpler invariants.
- [ ] **Guard against negative or zero durations**: `TryGetTokens(now, d)` with `d < 0` is unchecked; verify/document `d == 0` behavior (currently burns past spans and succeeds).
- [ ] **Fix `AbslStringify` omitting `rates_[head_]`**: The print loop increments `i` before formatting, so the `head_` sentinel's `end_time` (the actual unblock deadline) is never printed in the formatted string.
- [ ] **Remove unused `#include "absl/container/inlined_vector.h"`** from both `multi_token_bucket.h` and `multi_token_bucket_test.cc`.

### Features & Testing
- [ ] **Make concurrency / rate delta configurable**: Parameterize `kRateAdjustmentDelta` (or `max_in_flight`, default `10`) in the constructor or template arguments instead of hardcoding `0.1` inside `TryGetTokens`.
- [ ] **Add steady-state throughput and randomized stress tests**: `multi_token_bucket_test.cc` currently only verifies one scripted sequence (`Test50s`, which does not actually run a 50-second rate check). Add tests for:
  - Long-term average throughput conservation under mixed small + large requests.
  - Head-of-line blocking latency comparison vs. `SimpleTokenBucket`.
  - Adversarial staggered request sizes to verify circular buffer bounds and zero corruption.
- [ ] **Add burst support or rate-based wrapper** (`RateMultiTokenBucket`) so callers working in bytes/sec or IOPS don't have to convert manually to `absl::Duration`.
