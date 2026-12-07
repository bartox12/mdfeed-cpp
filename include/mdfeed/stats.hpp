// Latency measurement: a clock, a histogram and percentiles.
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <vector>

namespace mdfeed {

// Monotonic clock in nanoseconds (never jumps backwards, unlike wall-clock time).
inline std::uint64_t now_ns() noexcept {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count());
}

struct LatencySummary {
  std::uint64_t count = 0;
  double mean = 0;
  std::uint64_t min = 0;
  std::uint64_t p50 = 0;
  std::uint64_t p90 = 0;
  std::uint64_t p99 = 0;
  std::uint64_t p999 = 0;
  std::uint64_t max = 0;
};

// Histogram with one bucket per unit (e.g. per nanosecond) from 0 to `max_tracked`; larger values
// go into one overflow bucket, but the exact maximum is kept. record() is O(1) and never
// allocates, so it can run inside the measured loop.
class LatencyHistogram {
 public:
  explicit LatencyHistogram(std::uint64_t max_tracked = 100'000)
      : counts_(static_cast<std::size_t>(max_tracked) + 2, 0), max_tracked_(max_tracked) {}

  void record(std::uint64_t value) noexcept {
    ++counts_[static_cast<std::size_t>(std::min(value, max_tracked_ + 1))];
    ++count_;
    sum_ += value;
    min_ = std::min(min_, value);
    max_ = std::max(max_, value);
  }

  [[nodiscard]] std::uint64_t count() const noexcept { return count_; }
  [[nodiscard]] std::uint64_t max() const noexcept { return max_; }
  [[nodiscard]] std::uint64_t min() const noexcept { return count_ == 0 ? 0 : min_; }
  [[nodiscard]] double mean() const noexcept {
    return count_ == 0 ? 0.0 : static_cast<double>(sum_) / static_cast<double>(count_);
  }

  // Nearest-rank percentile: the smallest recorded value v such that at least p% of all
  // values are <= v. p = 99 -> "99% of updates took at most this long".
  [[nodiscard]] std::uint64_t percentile(double p) const noexcept {
    if (count_ == 0) {
      return 0;
    }
    const auto rank = std::max<std::uint64_t>(
        1, static_cast<std::uint64_t>(std::ceil(p / 100.0 * static_cast<double>(count_))));
    std::uint64_t seen = 0;
    for (std::size_t v = 0; v <= static_cast<std::size_t>(max_tracked_); ++v) {
      seen += counts_[v];
      if (seen >= rank) {
        return v;
      }
    }
    return max_;  // the rank falls into the overflow bucket: report the exact maximum
  }

  [[nodiscard]] std::uint64_t overflow_count() const noexcept {
    return counts_[static_cast<std::size_t>(max_tracked_) + 1];
  }

  [[nodiscard]] LatencySummary summary() const noexcept {
    return {count_,          mean(),           min(),          percentile(50), percentile(90),
            percentile(99), percentile(99.9), max_};
  }

  void merge(const LatencyHistogram& other) noexcept {
    for (std::size_t i = 0; i < counts_.size() && i < other.counts_.size(); ++i) {
      counts_[i] += other.counts_[i];
    }
    count_ += other.count_;
    sum_ += other.sum_;
    min_ = std::min(min_, other.min_);
    max_ = std::max(max_, other.max_);
  }

 private:
  std::vector<std::uint64_t> counts_;
  std::uint64_t max_tracked_;
  std::uint64_t count_ = 0;
  std::uint64_t sum_ = 0;
  std::uint64_t min_ = UINT64_MAX;
  std::uint64_t max_ = 0;
};

// Percentiles of a small sample kept in full (e.g. a few thousand recovery times).
inline LatencySummary summarize(std::vector<std::uint64_t> values) {
  LatencySummary s;
  if (values.empty()) {
    return s;
  }
  std::sort(values.begin(), values.end());
  const auto at = [&values](double p) {
    const auto rank = std::max<std::size_t>(
        1, static_cast<std::size_t>(std::ceil(p / 100.0 * static_cast<double>(values.size()))));
    return values[rank - 1];
  };
  double sum = 0;
  for (const auto v : values) {
    sum += static_cast<double>(v);
  }
  s.count = values.size();
  s.mean = sum / static_cast<double>(values.size());
  s.min = values.front();
  s.p50 = at(50);
  s.p90 = at(90);
  s.p99 = at(99);
  s.p999 = at(99.9);
  s.max = values.back();
  return s;
}

// Smallest non-zero step of now_ns() seen in `samples` back-to-back calls (the clock's
// resolution), and the average cost of one call. Apple Silicon's timer ticks at 24 MHz,
// so the step there is 41.67 ns: single book updates are faster than one tick.
struct ClockInfo {
  std::uint64_t resolution_ns = 0;
  double call_overhead_ns = 0;
};

inline ClockInfo measure_clock(int samples = 1'000'000) {
  std::uint64_t smallest = UINT64_MAX;
  const std::uint64_t start = now_ns();
  std::uint64_t prev = start;
  for (int i = 0; i < samples; ++i) {
    const std::uint64_t t = now_ns();
    if (t > prev) {
      smallest = std::min(smallest, t - prev);
    }
    prev = t;
  }
  return {smallest == UINT64_MAX ? 0 : smallest,
          static_cast<double>(prev - start) / static_cast<double>(samples)};
}

}  // namespace mdfeed
