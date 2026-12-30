#include "perf/time_histogram.h"

#include <cstdint>
#include <sstream>
#include <string>

#include "perf/cycle_clock_utils.h"

namespace mogo {

TimeHistogram::TimeHistogram(absl::Duration min, absl::Duration step1)
    : TimeHistogram(DurationToCycles(min), DurationToCycles(step1)) {}

std::string TimeHistogram::ToHumanString(bool cycles) const {
  std::ostringstream s;

  const int max_logical_bucket =
      static_cast<int>(kUnderflowBucket - cycles_shift_) - 1;

  // Find the first non-zero logical bucket.
  int first_nonzero_bucket = 0;
  while (first_nonzero_bucket <= max_logical_bucket &&
         buckets(first_nonzero_bucket) == 0) {
    ++first_nonzero_bucket;
  }

  // Find the last non-zero logical bucket.
  int last_nonzero_bucket = max_logical_bucket;
  while (last_nonzero_bucket >= first_nonzero_bucket &&
         buckets(last_nonzero_bucket) == 0) {
    --last_nonzero_bucket;
  }

  // Values smaller than min have their own special bucket.
  const int64_t less_min_count = buckets(kLogicalUnderflowIndex);

  // Compute the sum of all non-zero buckets.
  int64_t total_sample_count = less_min_count;
  int64_t running_sample_count = less_min_count;
  for (int i = first_nonzero_bucket; i <= last_nonzero_bucket; ++i) {
    total_sample_count += buckets(i);
  }

  if (total_sample_count == 0) {
    return s.str();
  }

  CycleClockUtils ccu;

  // Print the special bucket with values smaller than min.
  if (less_min_count != 0) {
    s << less_min_count * 100 / total_sample_count << "% \t"
      << less_min_count * 100 / total_sample_count << "% \t" << less_min_count
      << "\t< ";
    if (cycles) {
      s << cycles_min_ << " cyc\n";
    } else {
      s << ccu.CyclesToUsec(cycles_min_) << " us\n";
    }
  }

  // Print all buckets between first non-zero bucket and last non-zero bucket.
  // We don't want to skip buckets even if they have values with zeroes.
  for (int i = first_nonzero_bucket; i <= last_nonzero_bucket; ++i) {
    const int64_t count = buckets(i);
    running_sample_count += count;
    s << running_sample_count * 100 / total_sample_count << "% \t"
      << count * 100 / total_sample_count << "% \t" << count << "\t";
    if (cycles) {
      s << GetElapsedRangeLow(i) << " cyc - " << GetElapsedRangeHigh(i)
        << " cyc\n";
    } else {
      s << ccu.CyclesToUsec(GetElapsedRangeLow(i)) << " us - "
        << ccu.CyclesToUsec(GetElapsedRangeHigh(i)) << " us\n";
    }
  }
  return s.str();
}

}  // namespace mogo
