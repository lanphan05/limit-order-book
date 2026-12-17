#pragma once

// Measurement tools for the replay pipeline (Stage 3, step 0). Nothing here changes what a
// replay computes: they only observe it.
//
//   TimedSource       wraps a ByteSource and adds up the time spent inside read(), which is
//                     where gunzip happens. Exact, and cheap: one clock pair per 1 MiB read.
//   LatencyHistogram  fixed-size log-linear histogram of nanosecond samples. No allocation per
//                     sample; percentiles are accurate to one bucket (about 3%).
//   ReplayTiming      filled by replay() when ReplayOptions::timing is set: the exact
//                     decompression time, plus decode and routing + book times estimated from
//                     every Nth frame, and per-message latency percentiles.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "orderbook/itch_stream.hpp"

namespace ob::itch {

// Adds up the wall time and bytes of every read() of the wrapped source. Errors and end of
// data pass through unchanged.
class TimedSource final : public ByteSource {
  public:
    explicit TimedSource(ByteSource& inner) : inner_(inner) {}
    std::ptrdiff_t read(std::uint8_t* dst, std::size_t n) override;
    std::string error() const override { return inner_.error(); }

    std::uint64_t ns() const { return ns_; }
    std::uint64_t bytes() const { return bytes_; }
    std::uint64_t reads() const { return reads_; }

  private:
    ByteSource& inner_;
    std::uint64_t ns_ = 0;
    std::uint64_t bytes_ = 0;
    std::uint64_t reads_ = 0;
};

// Log-linear histogram of nanosecond values. Values below 64 have their own bucket; above that,
// each power of two is split into 32 buckets, so a bucket is at most 1/32 (3.1%) of its lower
// bound wide. Values above UINT32_MAX ns (4.3 s) are clamped. 896 buckets, about 7 KiB.
class LatencyHistogram {
  public:
    static constexpr std::size_t kBuckets = 64 + 26 * 32;

    void add(std::uint64_t ns);
    void merge(const LatencyHistogram& other);

    std::uint64_t count() const { return count_; }
    std::uint64_t sum() const { return sum_; }
    std::uint64_t max() const { return max_; }
    double mean() const {
        return count_ == 0 ? 0.0 : static_cast<double>(sum_) / static_cast<double>(count_);
    }
    // Nearest-rank percentile (p in (0, 100]). Returns the upper bound of the bucket holding
    // that rank, capped at the largest value seen, so it never under-reports. 0 when empty.
    std::uint64_t percentile(double p) const;

    // Bucket helpers, public for tests.
    static std::size_t bucket(std::uint64_t ns);
    static std::uint64_t bucket_upper(std::size_t index);

  private:
    std::array<std::uint64_t, kBuckets> counts_{};
    std::uint64_t count_ = 0;
    std::uint64_t sum_ = 0;
    std::uint64_t max_ = 0;
};

// Back-to-back steady_clock::now() pairs: the overhead that every timed sample carries, and
// the clock's smallest non-zero step. Measured over 10,001 pairs (about 1 ms).
struct ClockOverhead {
    double mean_ns = 0;
    std::uint64_t median_ns = 0;
    std::uint64_t step_ns = 0;  // smallest non-zero difference seen
};
ClockOverhead measure_clock_overhead();

// Per-run measurements from replay(). Set `sample_every` before the call; replay() fills the
// rest. Sampling: every Nth frame (counting all frames) has its decode() and its
// StockFilter::on_message() timed separately with steady_clock. Each sample includes one
// clock-read overhead and is quantised to the clock's step (about 41.7 ns on Apple Silicon
// and on this project's Linux VM). The percentiles are raw samples, overhead included. The
// whole-run estimates subtract the mean overhead, because a mean of quantised samples is still
// an unbiased estimate of the true mean.
struct ReplayTiming {
    std::uint64_t sample_every = 64;  // input; 0 is treated as 1 (every frame)
    // Input: the source is a ThreadedSource, so time inside read() is time spent waiting for the
    // input thread, not gunzip itself. Only changes the report's wording.
    bool input_threaded = false;
    std::uint64_t input_thread_ns = 0;  // input: the input thread's own read time, if known

    // Results.
    std::uint64_t total_ns = 0;     // replay() from start to end, steady_clock
    std::uint64_t source_ns = 0;    // exact: time inside ByteSource::read (gunzip + file I/O,
                                    // or waiting for the input thread)
    std::uint64_t source_bytes = 0;
    std::uint64_t source_reads = 0;
    std::uint64_t frames = 0;           // frames read (decode errors included)
    std::uint64_t decoded = 0;          // frames decoded successfully
    std::uint64_t routed = 0;           // on_message() returned true (applied to a book)
    std::uint64_t header_only = 0;      // skipped after the header check (StockFilter::try_skip)
    LatencyHistogram decode;            // decode(), every sampled frame that was decoded
    LatencyHistogram skip;              // header check + try_skip, sampled frames skipped
    LatencyHistogram apply_routed;      // on_message() that applied the message to a book
    LatencyHistogram apply_other;       // on_message() that did not (other stock, market-wide)
    std::vector<LatencyHistogram> apply_by_type;  // routed only, indexed by ITCH type byte
    ClockOverhead clock;                // measured when the run starts

    void clear_results();

    // Whole-run estimates from the samples: (mean sample - mean clock overhead, at least 0)
    // x number of such frames.
    std::uint64_t estimated_decode_ns() const;
    std::uint64_t estimated_apply_ns() const;
    std::uint64_t estimated_skip_ns() const;
};


// Largest resident set size of this process so far, in bytes (getrusage; 0 if unavailable).
std::uint64_t peak_rss_bytes();

// Prints the phase breakdown and latency percentiles of `t` to `out`.
void print_timing(std::FILE* out, const ReplayTiming& t);

}  // namespace ob::itch
