#ifndef PERF_TIME_HISTOGRAM_H_
#define PERF_TIME_HISTOGRAM_H_

#include <atomic>
#include <cstdint>
#include <string>

#include "absl/numeric/bits.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "perf/cycle_clock_utils.h"

namespace mogo {

namespace internal {

// Find last set. Bits are numbered from 1 - least significant to
// 64 - most significant.
// Returns zero if the input was zero.
inline int Fls64(uint64_t x) { return 64 - absl::countl_zero(x); }

}  // namespace internal

class TimeHistogram;

class TimeHistogramSpan {
 public:
  inline void End();
  inline void End(int64_t total_samples);

 private:
  explicit inline TimeHistogramSpan(TimeHistogram* hist)
      : hist_(hist), start_cycles_(CycleClock::Now()) {}

  TimeHistogram* hist_;
  int64_t start_cycles_;

  friend TimeHistogram;
  friend class TimeHistogramScopeSpan;
};

class TimeHistogramScopeSpan {
 public:
  inline ~TimeHistogramScopeSpan();

 private:
  explicit inline TimeHistogramScopeSpan(TimeHistogram* hist) : span_(hist) {}

  TimeHistogramSpan span_;
  friend TimeHistogram;
};

class TimeHistogram {
 public:
  // Raw bucket index reserved for samples < cycles_min_.
  // Buckets 0..62 hold non-negative deltas (< 2^62), 63 is < cycles_min_.
  static constexpr int kUnderflowBucket = 63;
  static constexpr int kBucketCount = kUnderflowBucket + 1;
  // Logical bucket index exposed by `buckets(index)` for samples < cycles_min_.
  static constexpr int kLogicalUnderflowIndex = 64;

  TimeHistogram(absl::Duration min, absl::Duration step1);

  TimeHistogram(int64_t cycles_min, int64_t cycles_step1)
      : cycles_min_(cycles_min),
        cycles_shift_(internal::Fls64(
            cycles_step1 > 0 ? static_cast<uint64_t>(cycles_step1) : 0ULL)),
        neg_two_min_(-uint64_t{2} * static_cast<uint64_t>(cycles_min)),
        mask_(ComputeMask(cycles_shift_)) {}

  // Returns an object that is tracking the time for a code span.
  // The TimeHistogramSpan::End method has to be called to record the result
  // in the histogram.
  // See TimeHistogram::NewScopeSpan to get an object that records the sample
  // automatically.
  // for (const auto& request : batch) {
  //   .. Unmeasured preparation code.
  //   auto block_span = my_histogram.NewExplicitSpan();
  //   .. Measured code span.
  //   block_span.End()
  //   .. Unmeasured cleanup code.
  // }
  TimeHistogramSpan NewExplicitSpan() { return TimeHistogramSpan(this); }

  // Returns an object that will record the wall time into the histogram upon
  // destruction.
  // for(const auto& request : batch) {
  //   auto request_span = my_histogram.NewScopeSpan();
  //   ... more stuff
  // }
  //
  // When request_span is destroyed it will add the wall time of the loop scope
  // into my_histogram.
  TimeHistogramScopeSpan NewScopeSpan() { return TimeHistogramScopeSpan(this); }

  std::string ToHumanString(bool cycles = false) const;

  void AddSample(int64_t cycles) {
    buckets_[GetBucketNumber(cycles)].fetch_add(1, std::memory_order_relaxed);
  }

  void AddSamples(int64_t total_samples, int64_t total_cycles) {
    buckets_[GetBucketNumber(total_cycles / total_samples)].fetch_add(
        total_samples, std::memory_order_relaxed);
  }

  // Returns the sample count for logical bucket `index`:
  //   index == 64 (kLogicalUnderflowIndex): samples < cycles_min_
  //   index == 0: [cycles_min_, cycles_min_ + 2^cycles_shift_)
  //   index == k (k >= 1): [cycles_min_ + 2^(cycles_shift_+k-1),
  //                         cycles_min_ + 2^(cycles_shift_+k))
  int64_t buckets(int index) const {
    if (index == kLogicalUnderflowIndex) {
      return buckets_[kUnderflowBucket].load(std::memory_order_relaxed);
    }
    int64_t raw = cycles_shift_ + index;
    if (index < 0 || raw >= kUnderflowBucket) {
      return 0;
    }
    return buckets_[raw].load(std::memory_order_relaxed);
  }

  // Computes the raw bucket index for `elapsed_cycles` without branches, cmov,
  // or variable shifts (use `buckets(index)` to read logical buckets):
  //
  // Let `u = (2 * elapsed_cycles + neg_two_min_) | mask_`, which equals
  // `((elapsed_cycles - cycles_min_) << 1) | mask_` (mod 2^64) where
  // `mask_ = (1ULL << (cycles_shift_ + 1)) - 1`. The MSB index of `u` maps:
  //   elapsed_cycles < cycles_min_                         => 63 (underflow)
  //   0 <= elapsed - min < 2^cycles_shift_                 => cycles_shift_
  //   2^(shift+k-1) <= elapsed - min < 2^(shift+k) (k>=1)  => cycles_shift_ + k
  //
  // Because bit 0 of `mask_` is always 1, `u` is provably non-zero so
  // `__builtin_clzll(u) ^ 63` compiles to 3 instructions (`leaq`, `orq`,
  // `bsrq`) with zero branches and preserves `bsrq` folding inside hot loops.
  inline int GetBucketNumber(int64_t elapsed_cycles) const {
    uint64_t u =
        (2 * static_cast<uint64_t>(elapsed_cycles) + neg_two_min_) | mask_;
    return __builtin_clzll(u) ^ 63;
  }

 private:
  static constexpr uint64_t ComputeMask(int64_t shift) {
    if (shift <= 0) {
      return 1ULL;
    }
    if (shift >= kUnderflowBucket - 1) {
      return (uint64_t{1} << kUnderflowBucket) - 1;
    }
    return (uint64_t{1} << (shift + 1)) - 1;
  }

  int64_t GetElapsedRangeLow(int bucket) const {
    if (bucket == 0) {
      return cycles_min_;
    } else {
      return cycles_min_ + (1LL << (cycles_shift_ + bucket - 1));
    }
  }

  int64_t GetElapsedRangeHigh(int bucket) const {
    return cycles_min_ + (1LL << (cycles_shift_ + bucket));
  }

  // Raw buckets: indices `cycles_shift_..62` hold logical buckets `0..`, and
  // index `63` (kUnderflowBucket) holds samples smaller than `cycles_min_`.
  std::atomic<int64_t> buckets_[kBucketCount] = {};

  // All samples smaller than cycles_min_ are accumulated into the underflow
  // bucket. See ::GetBucketNumber for more details.
  const int64_t cycles_min_;

  // The log2 resolution around cycles_min_. See ::GetBucketNumber for details.
  const int64_t cycles_shift_;

  // Precomputed `-2 * cycles_min_` (mod 2^64) so `GetBucketNumber` can compute
  // `(elapsed_cycles - cycles_min_) << 1` as `2 * elapsed_cycles + neg_two_min_`
  // in a single `leaq`.
  const uint64_t neg_two_min_;

  // Bitmask with bits `0..cycles_shift_` set, used in `GetBucketNumber` to
  // collapse deltas < 2^cycles_shift_ into bit `cycles_shift_` and guarantee a
  // non-zero input to `__builtin_clzll`.
  const uint64_t mask_;
};

inline void TimeHistogramSpan::End() {
  hist_->AddSample(CycleClock::Now() - start_cycles_);
}

inline void TimeHistogramSpan::End(int64_t total_samples) {
  hist_->AddSamples(total_samples, CycleClock::Now() - start_cycles_);
}

inline TimeHistogramScopeSpan::~TimeHistogramScopeSpan() { span_.End(); }

}  // namespace mogo

#endif  // PERF_TIME_HISTOGRAM_H_
