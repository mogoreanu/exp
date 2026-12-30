# `token_bucket` — Duration-Based Rate Limiters

> **Quick Reference (AI & Human Discovery)**
> - **Bazel Targets**:
>   - `//token_bucket:simple_token_bucket` (`SimpleTokenBucket`)
>   - `//token_bucket:rate_token_bucket` (`RateTokenBucket`, header-only)
>   - `//token_bucket:burst_token_bucket` (`BurstTokenBucket`)
>   - `//token_bucket:multi_token_bucket` (`MultiTokenBucket`, `visibility = public`) — see [`multi_token_bucket.md`](multi_token_bucket.md)
>   - `//token_bucket:token_bucket_demo` (interactive CLI simulation binary)
> - **Namespace**: `mogo`
> - **Dependencies**: Abseil (`time`, `strings`, `log`, `flags`); demo also uses `//stat:approx_counter`
> - **Thread Safety**: **Not thread-safe.** All four token bucket classes require external synchronization if shared across threads.
> - **Clock Model**: Deterministic / caller-supplied `absl::Time now` (easy to unit-test with simulated time).

## Purpose & Choosing a Token Bucket

All rate limiters in this package model tokens in units of **`absl::Duration`** (except `RateTokenBucket`, which converts numeric token counts into durations). Every bucket shares the same non-blocking contract:

- Call `TryGetTokens(now, cost)`:
  - Returns `absl::ZeroDuration()` → request is **allowed immediately** and tokens have been deducted.
  - Returns `delay > absl::ZeroDuration()` → request is **throttled**; caller should wait at least `delay` before retrying.
- **Debt / first-request semantics**: When a bucket is at or above zero, a request is always permitted even if its `cost` exceeds available balance—pushing the bucket into debt that subsequent requests must wait out.

| Class | Bazel Target | Token Unit | Burst Support | Head-of-Line Mitigation | State Size | Use When |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `SimpleTokenBucket` | `:simple_token_bucket` | `absl::Duration` (1s/s refill) | None (1st request allowed) | None | 1 `absl::Time` | Minimal building block when request cost is already a duration and bursts aren't needed |
| `RateTokenBucket` | `:rate_token_bucket` | `double` tokens @ `refill_rate` tok/s | None | None | `SimpleTokenBucket` + 1 `absl::Duration` | Caller thinks in requests/bytes per second rather than durations |
| `BurstTokenBucket` | `:burst_token_bucket` | `absl::Duration` (1s/s refill) | Up to `max_burst_tokens` | None | `SimpleTokenBucket` + 1 `absl::Duration` | Need to allow idle credit accumulation up to a bounded burst |
| [`MultiTokenBucket`](multi_token_bucket.md) | `:multi_token_bucket` | `absl::Duration` (1s/s nominal refill) | None | **Yes** — smears each take over `10x` duration (up to 10 in-flight) | Fixed 16-entry circular buffer | Large requests must not head-of-line-block smaller concurrent requests |

---

## Libraries & Classes

### 1. `SimpleTokenBucket` (`simple_token_bucket.h` / `simple_token_bucket.cc`)

The foundational primitive of the package. Maintains a single timestamp `zero_time_` representing when the bucket will have refilled back to zero.

```cpp
class SimpleTokenBucket {
 public:
  explicit SimpleTokenBucket(absl::Time now);
  absl::Duration TryGetTokens(absl::Time now, absl::Duration d);
  // Supports AbslStringify for logging.
};
```

- **Algorithm**:
  - If `now >= zero_time_`: sets `zero_time_ = now + d` and returns `absl::ZeroDuration()`.
  - Otherwise: returns `zero_time_ - now` without mutating state.
- **Behavior**: Refills continuously at `1s` of tokens per `1s` of wall time, capped at zero (idle time does not build burst credit). A single large request pushes `zero_time_` far into the future, blocking all subsequent requests until `now >= zero_time_`.

### 2. `RateTokenBucket` (`rate_token_bucket.h`, header-only)

Thin adapter around `SimpleTokenBucket` that converts numeric token counts (`double`) using a fixed `refill_rate` (tokens/second).

```cpp
class RateTokenBucket {
 public:
  RateTokenBucket(absl::Time now, double refill_rate);
  absl::Duration TryGetTokens(absl::Time now, double token_count);
};
```

- Precomputes `duration_per_token_ = absl::Seconds(1) / refill_rate`.
- Delegates `TryGetTokens(now, token_count)` directly to `tb_.TryGetTokens(now, token_count * duration_per_token_)`.

### 3. `BurstTokenBucket` (`burst_token_bucket.h` / `burst_token_bucket.cc`)

Adds bounded burst credit (`max_burst_tokens_`) on top of `SimpleTokenBucket` by shifting the underlying `SimpleTokenBucket`'s timeline into the past by `max_burst_tokens_`.

```cpp
class BurstTokenBucket {
 public:
  BurstTokenBucket(absl::Time now, absl::Duration burst_tokens);
  absl::Duration TryGetTokens(absl::Time now, absl::Duration tokens);
  // Supports AbslStringify for logging.
};
```

- **Algorithm**:
  1. Initializes inner `tb_(now - burst_tokens)` so the bucket starts full with `burst_tokens` of credit.
  2. Calls `delay = tb_.TryGetTokens(now - max_burst_tokens_, tokens)`:
     - If `delay == 0`: bucket had full burst credit; inner `zero_time_` resets to `(now - max_burst_tokens_) + tokens`.
     - If `0 < delay <= max_burst_tokens_`: inner `zero_time_` is at or before `now` (bucket is still non-negative). Calls `tb_.TryGetTokens(past_with_burst + delay, tokens)` to deduct `tokens` starting from `zero_time_` and allows the request immediately (potentially taking the bucket negative, just like `SimpleTokenBucket`).
     - If `delay > max_burst_tokens_`: inner `zero_time_ > now` (bucket is in debt); returns `delay - max_burst_tokens_`.
- **Subtlety**: Because the last request when `zero_time_ == now` is allowed into debt, a bucket initialized with `burst = 3 * cost` admits **4** immediate requests of size `cost` before returning a delay of `cost` (verified in `burst_token_bucket_test.cc`).

### 4. `MultiTokenBucket` (`multi_token_bucket.h` / `multi_token_bucket.cc`)

Rate limiter that mitigates head-of-line blocking by borrowing tokens from the future via a piecewise-constant refill rate schedule stored in a 16-entry circular buffer. Each in-flight request reduces the future refill rate by 10% (smearing its cost `d` over `10 * d`), allowing up to 10 concurrent in-flight requests before blocking.

For full algorithm details, invariants, and edge cases, see **[`multi_token_bucket.md`](multi_token_bucket.md)**.

---

## Executable: `token_bucket_demo` (`token_bucket_demo.cc`)

Simulates sustained 10,000 req/s traffic against any of the four token bucket implementations in virtual time (no real sleeping), measuring observed request rate both directly and via `mogo::ApproxCounter` (`//stat:approx_counter`).

- **Internal helpers**: `TokenBucketInstanceInterface` and `FunctionTokenBucketInstance` adapt each bucket's `TryGetTokens` signature to a uniform `absl::Duration TryGetTokens(absl::Time now)` interface.
- **Scenario**: Runs two 5-second max-speed bursts separated by a 1-hour idle period, then logs the per-request delays for the first 100 requests after an idle break (making burst vs. smearing behavior immediately visible).
- **Flags**:
  - `--tb_type` (default `"simple"`): One of `simple`, `rate`, `burst`, `multi`.

### Build, Run & Test

```bash
# Run all token_bucket unit tests
bazel test //token_bucket/...

# Run the demo (use --stderrthreshold=0 to see INFO rate logs)
bazel run //token_bucket:token_bucket_demo -- --stderrthreshold=0 --tb_type=simple
bazel run //token_bucket:token_bucket_demo -- --stderrthreshold=0 --tb_type=rate
bazel run //token_bucket:token_bucket_demo -- --stderrthreshold=0 --tb_type=burst
bazel run //token_bucket:token_bucket_demo -- --stderrthreshold=0 --tb_type=multi
```

---

## TODO / Future Improvements

### Bugs & Validation
- [ ] **Validate constructor and method arguments across all buckets**:
  - `RateTokenBucket`: Reject `refill_rate <= 0` (currently causes division by zero or negative `duration_per_token_`).
  - `BurstTokenBucket`: Reject negative `burst_tokens`.
  - All buckets: Guard against negative `d`/`tokens`/`token_count` (which would move `zero_time_` backwards and mint free tokens) and define behavior when `now` moves backwards.
- [ ] **Fix `token_bucket_demo.cc` minor issues**:
  - Update `--tb_type` flag help string to include `multi` (currently only lists `simple`, `rate`, `burst`).
  - Fix typo `"Uknown token bucket type"` → `"Unknown token bucket type"`.
  - Add missing `#include <functional>` for `std::function`.
- [ ] **Fix copy-paste test suite name in `burst_token_bucket_test.cc`**: Rename `TEST(RateTokenBucketTest, Test50s)` to `BurstTokenBucketTest`.

### API & Features
- [ ] **Export public visibility in `token_bucket/BUILD.bazel`**: Currently only `:multi_token_bucket` has `visibility = ["//visibility:public"]`; expose `:simple_token_bucket`, `:rate_token_bucket`, and `:burst_token_bucket` if intended for reuse across packages.
- [ ] **Add a `RateBurstTokenBucket` (or combine rate + burst + multi adapters)**: Currently `RateTokenBucket` cannot burst, and `BurstTokenBucket`/`MultiTokenBucket` only speak `absl::Duration` instead of numeric rates/bytes.
- [ ] **Add `AbslStringify` to `RateTokenBucket`** for parity with `SimpleTokenBucket`, `BurstTokenBucket`, and `MultiTokenBucket`.
- [ ] **Support dynamic rate updates** (e.g., `SetRate(now, new_rate)`) and optional thread-safe wrappers or atomic CAS implementations for concurrent callers.
- [ ] **Expand unit test coverage**: Add edge-case tests for `SimpleTokenBucket`, `RateTokenBucket`, and `BurstTokenBucket` covering zero cost, oversized single requests, idle recovery, partial burst refills, and backward clock jumps (currently each file only has a single `Test50s` test).
- [ ] **See [`multi_token_bucket.md`](multi_token_bucket.md#todo--future-improvements)** for `MultiTokenBucket`-specific buffer overflow and configurability TODOs.
