#include "orderbook/replay_timing.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cinttypes>
#include <cmath>

#include "orderbook/itch.hpp"

namespace ob::itch {

namespace {
using Clock = std::chrono::steady_clock;

std::uint64_t elapsed_ns(Clock::time_point a, Clock::time_point b) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
}
}  // namespace

// ---------------------------------------------------------------------------------------------
// TimedSource
// ---------------------------------------------------------------------------------------------
std::ptrdiff_t TimedSource::read(std::uint8_t* dst, std::size_t n) {
    const auto t0 = Clock::now();
    const std::ptrdiff_t got = inner_.read(dst, n);
    ns_ += elapsed_ns(t0, Clock::now());
    ++reads_;
    if (got > 0) bytes_ += static_cast<std::uint64_t>(got);
    return got;
}

// ---------------------------------------------------------------------------------------------
// LatencyHistogram
// ---------------------------------------------------------------------------------------------
std::size_t LatencyHistogram::bucket(std::uint64_t ns) {
    const std::uint64_t v = std::min<std::uint64_t>(ns, UINT32_MAX);
    if (v < 64) return static_cast<std::size_t>(v);
    const unsigned e = static_cast<unsigned>(std::bit_width(v)) - 1;  // 6..31
    const std::uint64_t sub = (v >> (e - 5)) & 31;
    return 64 + (e - 6) * 32 + static_cast<std::size_t>(sub);
}

std::uint64_t LatencyHistogram::bucket_upper(std::size_t index) {
    if (index < 64) return index;
    const std::size_t e = 6 + (index - 64) / 32;
    const std::uint64_t sub = (index - 64) % 32;
    const std::uint64_t lower = (32 + sub) << (e - 5);
    return lower + (std::uint64_t{1} << (e - 5)) - 1;
}

void LatencyHistogram::add(std::uint64_t ns) {
    const std::uint64_t v = std::min<std::uint64_t>(ns, UINT32_MAX);
    ++counts_[bucket(v)];
    ++count_;
    sum_ += v;
    max_ = std::max(max_, v);
}

void LatencyHistogram::merge(const LatencyHistogram& other) {
    for (std::size_t i = 0; i < kBuckets; ++i) counts_[i] += other.counts_[i];
    count_ += other.count_;
    sum_ += other.sum_;
    max_ = std::max(max_, other.max_);
}

std::uint64_t LatencyHistogram::percentile(double p) const {
    if (count_ == 0) return 0;
    const double exact = std::ceil(p / 100.0 * static_cast<double>(count_));
    const std::uint64_t rank =
        std::clamp<std::uint64_t>(static_cast<std::uint64_t>(exact), 1, count_);
    std::uint64_t seen = 0;
    for (std::size_t i = 0; i < kBuckets; ++i) {
        seen += counts_[i];
        if (seen >= rank) return std::min(bucket_upper(i), max_);
    }
    return max_;
}

// ---------------------------------------------------------------------------------------------
// ReplayTiming
// ---------------------------------------------------------------------------------------------
void ReplayTiming::clear_results() {
    total_ns = source_ns = source_bytes = source_reads = 0;
    frames = decoded = routed = header_only = 0;
    decode = {};
    skip = {};
    apply_routed = {};
    apply_other = {};
    apply_by_type.assign(256, LatencyHistogram{});
    clock = measure_clock_overhead();
}

namespace {
// Mean sample time minus the mean clock overhead, never below 0, times `n` frames.
std::uint64_t net_total(const LatencyHistogram& h, double overhead, std::uint64_t n) {
    const double net = std::max(0.0, h.mean() - overhead);
    return static_cast<std::uint64_t>(net * static_cast<double>(n));
}
}  // namespace

std::uint64_t ReplayTiming::estimated_decode_ns() const {
    return net_total(decode, clock.mean_ns, frames - header_only);
}

std::uint64_t ReplayTiming::estimated_apply_ns() const {
    return net_total(apply_routed, clock.mean_ns, routed) +
           net_total(apply_other, clock.mean_ns, decoded - routed - header_only);
}

std::uint64_t ReplayTiming::estimated_skip_ns() const {
    return net_total(skip, clock.mean_ns, header_only);
}

ClockOverhead measure_clock_overhead() {
    constexpr std::size_t kPairs = 10'001;
    std::vector<std::uint64_t> d(kPairs);
    for (auto& x : d) {
        const auto a = Clock::now();
        const auto b = Clock::now();
        x = elapsed_ns(a, b);
    }
    ClockOverhead out;
    std::uint64_t sum = 0;
    out.step_ns = UINT64_MAX;
    for (const auto x : d) {
        sum += x;
        if (x != 0) out.step_ns = std::min(out.step_ns, x);
    }
    if (out.step_ns == UINT64_MAX) out.step_ns = 0;
    out.mean_ns = static_cast<double>(sum) / static_cast<double>(kPairs);
    std::nth_element(d.begin(), d.begin() + kPairs / 2, d.end());
    out.median_ns = d[kPairs / 2];
    return out;
}

std::uint64_t peak_rss_bytes() {
    rusage u{};
    if (getrusage(RUSAGE_SELF, &u) != 0) return 0;
#if defined(__APPLE__)
    return static_cast<std::uint64_t>(u.ru_maxrss);  // bytes on macOS
#else
    return static_cast<std::uint64_t>(u.ru_maxrss) * 1024;  // KiB on Linux
#endif
}

// ---------------------------------------------------------------------------------------------
// Report
// ---------------------------------------------------------------------------------------------
namespace {

double seconds(std::uint64_t ns) {
    return static_cast<double>(ns) / 1e9;
}

double share(std::uint64_t part, std::uint64_t whole) {
    return whole == 0 ? 0.0 : 100.0 * static_cast<double>(part) / static_cast<double>(whole);
}

void latency_line(std::FILE* out, const char* label, const LatencyHistogram& h) {
    std::fprintf(out,
                 "  %-24s n=%-10" PRIu64 " mean %6.0f | p50 %6" PRIu64 " | p90 %6" PRIu64
                 " | p99 %7" PRIu64 " | p99.9 %8" PRIu64 " | max %9" PRIu64 "\n",
                 label, h.count(), h.mean(), h.percentile(50), h.percentile(90),
                 h.percentile(99), h.percentile(99.9), h.max());
}

}  // namespace

void print_timing(std::FILE* out, const ReplayTiming& t) {
    const std::uint64_t dec = t.estimated_decode_ns();
    const std::uint64_t app = t.estimated_apply_ns();
    const std::uint64_t skp = t.estimated_skip_ns();
    const std::uint64_t accounted = t.source_ns + dec + app + skp;
    const std::uint64_t rest = t.total_ns > accounted ? t.total_ns - accounted : 0;
    const std::uint64_t every = t.sample_every == 0 ? 1 : t.sample_every;

    std::fprintf(out,
                 "\nTiming breakdown (--timing: decompression is timed around every source read;"
                 "\ndecode and routing + book are estimated from every %" PRIu64
                 "th frame, net of the mean\nclock overhead; the rest is the difference)\n",
                 every);
    std::fprintf(out, "  %-34s %10.3f s  (inflate: %s)\n", "total", seconds(t.total_ns),
                 inflate_library());
    std::fprintf(out, "  %-34s %10.3f s %5.1f%%  (%" PRIu64 " bytes in %" PRIu64 " reads, %.0f MB/s)\n",
                 t.input_threaded ? "waiting for input thread (exact)"
                                  : "decompression + file reads (exact)",
                 seconds(t.source_ns),
                 share(t.source_ns, t.total_ns), t.source_bytes, t.source_reads,
                 t.source_ns == 0 ? 0.0 : static_cast<double>(t.source_bytes) * 1e3 /
                                              static_cast<double>(t.source_ns));
    if (t.input_threaded) {
        std::fprintf(out, "  %-34s %10.3f s         (on its own thread, overlapped)\n",
                     "input thread: gunzip + file reads", seconds(t.input_thread_ns));
    }
    std::fprintf(out, "  %-34s %10.3f s %5.1f%%\n", "decode (estimated)", seconds(dec),
                 share(dec, t.total_ns));
    std::fprintf(out, "  %-34s %10.3f s %5.1f%%\n", "routing + book (estimated)", seconds(app),
                 share(app, t.total_ns));
    if (t.header_only != 0) {
        std::fprintf(out, "  %-34s %10.3f s %5.1f%%  (%" PRIu64 " frames not decoded)\n",
                     "header-only skips (estimated)", seconds(skp), share(skp, t.total_ns),
                     t.header_only);
    }
    std::fprintf(out, "  %-34s %10.3f s %5.1f%%\n", "framing, loop, timers (difference)",
                 seconds(rest), share(rest, t.total_ns));

    std::fprintf(out,
                 "\nPer-message latency, sampled (ns, steady_clock; bucket resolution about 3%%;"
                 "\nraw samples: each includes one clock read, mean %.1f ns, median %" PRIu64
                 " ns, clock step %" PRIu64 " ns)\n",
                 t.clock.mean_ns, t.clock.median_ns, t.clock.step_ns);
    latency_line(out, "decode", t.decode);
    if (t.skip.count() != 0) latency_line(out, "header-only skip", t.skip);
    latency_line(out, "applied to a book", t.apply_routed);
    latency_line(out, "not applied (filtered)", t.apply_other);
    if (t.apply_by_type.size() == 256) {
        for (int c = 0; c < 256; ++c) {
            const LatencyHistogram& h = t.apply_by_type[static_cast<std::size_t>(c)];
            if (h.count() == 0) continue;
            char label[48];
            std::snprintf(label, sizeof label, "  applied '%c' %.12s", static_cast<char>(c),
                          message_name(static_cast<char>(c)));
            latency_line(out, label, h);
        }
    }
    std::fprintf(out, "\n  %-34s %10.1f MB  (getrusage; includes the timing histograms)\n",
                 "max resident set size", static_cast<double>(peak_rss_bytes()) / 1e6);
}

}  // namespace ob::itch
