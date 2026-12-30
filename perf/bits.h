#ifndef PERF_BITS_H_
#define PERF_BITS_H_

#include <stdint.h>

#include <limits>

#include "absl/numeric/bits.h"

namespace mogo {

// flsl - find last set bit in a quad word
//
// This is defined in a similar way as the libc and compiler builtin
// ffs, but returns the position of the most significant set bit.
//
// flsl(value) returns 0 if value is 0 or the position of the last
// set bit if value is nonzero. The last (most significant) bit is
// at position 64.

// More info:
// https://www.chessprogramming.org/BitScan
//
// https://stackoverflow.com/questions/9353973/implementation-of-builtin-clz
inline int Fls64(uint64_t x) {
  if (x == 0) {
    return 0;
  }
  if constexpr (sizeof(int64_t) == sizeof(long)) {  // NOLINT
    return 64 - __builtin_clzl(x);
  } else {
    return 64 - __builtin_clzll(x);
  }
}

inline int Fls64Bsr(int64_t x) {
  // According to AMD64 spec the value that bsrq returns if x==0 is undefined,
  // but in practice both Intel and AMD CPUs leave the value unchanged.
  int r = -1;
  asm("bsrq %1,%q0" : "+r"(r) : "rm"(x));
  return r + 1;
}

template <typename TSample>
struct ToSigned;

template <>
struct ToSigned<uint64_t> {
  using Type = int64_t;
};

template <>
struct ToSigned<int64_t> {
  using Type = int64_t;
};

template <>
struct ToSigned<uint32_t> {
  using Type = int32_t;
};

template <>
struct ToSigned<int32_t> {
  using Type = int32_t;
};

template <typename TSample>
struct ToUnsigned;

template <>
struct ToUnsigned<uint64_t> {
  using Type = uint64_t;
};

template <>
struct ToUnsigned<int64_t> {
  using Type = uint64_t;
};

template <>
struct ToUnsigned<uint32_t> {
  using Type = uint32_t;
};

template <>
struct ToUnsigned<int32_t> {
  using Type = uint32_t;
};

template <typename TSample = uint64_t, typename TBucket = uint64_t>
class Histogram {
 public:
  static_assert(sizeof(TSample) == 4 || sizeof(TSample) == 8,
                "Histogram supports 32-bit and 64-bit sample types.");

  Histogram(TSample min, int shift)
      : min_(min),
        shift_(shift),
        neg_two_min_(-uint64_t{2} * static_cast<uint64_t>(min)),
        mask_(ComputeMask(shift)) {
    Reset();
  }

  void Add(TSample v) { ++values_[GetBucket(v)]; }
  void Reset() {
    for (int i = 0; i < bucket_count(); ++i) {
      values_[i] = 0;
    }
  }

  // Bucket index reserved for samples < min_.
  // For 32-bit samples: buckets 0..31 hold non-negative deltas, 32 is < min_.
  // For 64-bit samples: buckets 0..62 hold non-negative deltas (< 2^62), 63 is
  // < min_.
  static constexpr int kUnderflowBucket = (sizeof(TSample) == 4) ? 32 : 63;

  static constexpr int bucket_count() { return kUnderflowBucket + 1; }

  // Returns the number of samples at the specified position.
  // Unlike bucket indices positions go in order. For a sample `v`:
  //                         v < min                   => pos = 0
  // v >= min             && v < min + 2 ^ shift       => pos = 1
  // v >= min + 2 ^ shift && v < min + 2 ^ (shift + 1) => pos = 2
  // ...
  TBucket value_at_pos(int pos) const {
    if (pos == 0) {
      return values_[kUnderflowBucket];
    }
    int bucket = shift_ + pos - 1;
    if (bucket >= kUnderflowBucket) {
      return 0;
    }
    return values_[bucket];
  }

  // Returns the smallest value that will go into the specified position.
  TSample range_min_pos(int pos) const {
    if (pos == 0) {
      return std::numeric_limits<TSample>::min();
    } else {
      return range_max_pos(pos - 1);
    }
  }

  // Returns the non-inclusive upper boundary for the bucket at the specified
  // position.
  TSample range_max_pos(int pos) const {
    if (pos == 0) {
      return min_;
    } else {
      return min_ + (TSample(1) << (shift_ + pos - 1));
    }
  }

  int max_pos() const { return kUnderflowBucket - shift_; }

  TBucket total() const {
    TBucket result = 0;
    for (int i = 0; i < bucket_count(); ++i) {
      result += values_[i];
    }
    return result;
  }

  // Computes the raw bucket index for `v` without branches, cmov, or variable
  // shifts (use `value_at_pos` to read buckets in logical order):
  //
  // Let `u = ((v - min_) << 1) | mask_`, where `mask_ = (1 << (shift_ + 1))-1`
  // sets bits `0..shift_`. This maps every sample onto the index of the most
  // significant set bit of `u`:
  //   v < min_                                      => kUnderflowBucket (32/63)
  //   0 <= v - min_ < 2^shift_                      => shift_
  //   2^(shift_+k-1) <= v - min_ < 2^(shift_+k)     => shift_ + k
  //
  // Why this stays branchless and fast on x86-64:
  // - Bit 0 of `mask_` is always 1, so `u` is provably non-zero and the
  //   compiler emits no zero-check branch before `__builtin_clzll(u)`.
  // - OR-ing `mask_` collapses all deltas < 2^shift_ into bit `shift_` without
  //   needing a runtime right-shift by `shift_`.
  // - `__builtin_clzll(u) ^ 63` computes the MSB index (`bsrq`) directly and
  //   prevents GCC LICM from hoisting `63` out of hot loops (which happens with
  //   `63 - __builtin_clzll(u)` and defeats `bsrq` folding).
  // - For 64-bit samples, `2 * v + (-2 * min_)` equals `(v - min_) << 1`
  //   (mod 2^64) and fuses into a single `leaq` (`leaq`, `orq`, `bsrq`).
  int GetBucket(TSample v) const {
    uint64_t u;
    if constexpr (sizeof(TSample) == 4) {
      uint32_t diff = static_cast<uint32_t>(v) - static_cast<uint32_t>(min_);
      u = (static_cast<uint64_t>(diff) << 1) | mask_;
    } else {
      u = (2 * static_cast<uint64_t>(v) + neg_two_min_) | mask_;
    }
    return __builtin_clzll(u) ^ 63;
  }

 private:
  static constexpr uint64_t ComputeMask(int shift) {
    if (shift <= 0) {
      return 1ULL;
    }
    if (shift >= kUnderflowBucket - 1) {
      return (uint64_t{1} << kUnderflowBucket) - 1;
    }
    return (uint64_t{1} << (shift + 1)) - 1;
  }

  TSample min_;
  int shift_;
  // Precomputed `-2 * min_` (mod 2^64) for 64-bit samples so `GetBucket` can
  // compute `(v - min_) << 1` as `2 * v + neg_two_min_` in a single `leaq`.
  uint64_t neg_two_min_;
  // Bitmask with bits `0..shift_` set (`(1ULL << (shift_ + 1)) - 1`), used in
  // `GetBucket` to collapse deltas < 2^shift_ into bit `shift_` and guarantee
  // a non-zero input to `__builtin_clzll`.
  uint64_t mask_;

  TBucket values_[bucket_count()];
};

using Histogram32 = Histogram</*TSample=*/uint32_t, /*TBucket=*/uint64_t>;
using Histogram64 = Histogram</*TSample=*/uint64_t, /*TBucket=*/uint64_t>;

}  // namespace mogo

#endif  // PERF_BITS_H_
