# `stat` — Sliding-Window Rate & Throughput Counters

> **Quick Reference (AI & Human Discovery)**
> - **Bazel Targets**:
>   - `//stat:approx_counter` (`ApproxCounter`, header-only, `visibility = public`) — see [`approx_counter.md`](approx_counter.md)
>   - `//stat:throughput_counter` (`ThroughputCounter`, header-only, `visibility = public`) — see [`throughput_counter.md`](throughput_counter.md)
>   - `//stat:stat_utils` (`FastModulo`, `IsPowerOfTwo`, `PositiveModulo`, header-only, private visibility)
> - **Namespace**: `mogo`
> - **Dependencies**: Abseil (`time`, `log`, `base:optimization`)
> - **Current Consumers**: `//token_bucket:token_bucket_demo` uses `//stat:approx_counter`.

## Purpose & Choosing a Counter

The `stat` package provides lightweight, fixed-memory sliding-window counters for tracking byte throughput or request rates (IOPS/QPS) over a recent time interval without storing per-event timestamps.

| Library / Class | Thread Safety | Time Representation | Operation Smearing | Maintenance Required | Status / Caveats |
| :--- | :--- | :--- | :--- | :--- | :--- |
| [`ApproxCounter`](approx_counter.md) (`:approx_counter`) | Thread-compatible (not thread-safe) | `absl::Time` / `absl::Duration` | No (point-in-time `RecordRequest`) | None (auto-expires on record/read) | Well-tested across intervals (1s–128s) |
| [`ThroughputCounter`](throughput_counter.md) (`:throughput_counter`) | Lock-free, thread-safe (`std::atomic`) | `int64_t` nanoseconds | **Yes** (`Record(len, start_ns, end_ns)`) | Caller **must** call `CleanupSpans` periodically | Experimental — has known bugs in `CleanupSpans` and short cross-boundary `Record` (see doc) |
| `stat_utils` (`:stat_utils`) | Stateless / pure functions | N/A | N/A | None | Helper for circular-buffer indexing |

---

## Utility Library: `stat_utils` (`stat_utils.h`)

Header-only compile-time-dispatched modulo helpers for indexing circular buffers with signed `int64_t` indices (including negative timestamps/indices).

```cpp
namespace mogo {

// Requires x > 0. Returns true if x is a power of 2.
constexpr bool IsPowerOfTwo(int64_t x);

// Compile-time specialization:
//   IsPowerOfTwo == true  -> x & (m - 1)
//   IsPowerOfTwo == false -> (x % m + m) % m
template <bool IsPowerOfTwo>
struct FastModulo {
  static int64_t Get(int64_t x, int64_t m);
};

// Returns x mod M in [0, M - 1] for both positive and negative x.
// Example: PositiveModulo<8>(-1) == 7.
template <int64_t M>
int64_t PositiveModulo(int64_t x);

}  // namespace mogo
```

- Used by `ApproxCounter` to wrap signed span indices around `kSpansPerInterval = 16` via a single bitwise AND (`x & 15`).

---

## Build & Test

```bash
bazel test //stat/...
```

---

## TODO / Future Improvements

- [ ] **Guard `IsPowerOfTwo(int64_t x)` against `x <= 0`**: Currently `IsPowerOfTwo(0)` returns `true` and `PositiveModulo<M>` has no `static_assert(M > 0)`. Add `x > 0 && !(x & (x - 1))` and `static_assert(M > 0)` (or use `absl::has_single_bit` / C++20 `std::has_single_bit`).
- [ ] **Use `stat_utils` consistently and fix relative includes**: `approx_counter.h` includes `"stat_utils.h"` instead of `"stat/stat_utils.h"`, and `throughput_counter.h` depends on `:stat_utils` in `BUILD.bazel` yet re-implements `IsPowerOf2` and uses raw `%` instead of `PositiveModulo`.
- [ ] **Prune unused Bazel dependencies**: `stat:stat_utils` lists unused `@abseil-cpp//absl/log`, `absl/strings`, and `absl/time`; `approx_counter` and `throughput_counter` list unused `absl/strings` (`throughput_counter` also lists unused `absl/time`).
- [ ] **See component-specific TODOs**:
  - [`approx_counter.md`](approx_counter.md#todo--future-improvements)
  - [`throughput_counter.md`](throughput_counter.md#todo--future-improvements)
