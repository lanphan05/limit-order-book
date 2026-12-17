// ob_replay_bench: in-memory ITCH replay benchmark (Stage 3, step 0).
//
//   ./build/ob_replay_bench FILE[.gz] --ticker AAPL   [--frames N] [--runs R] [--sample-every K]
//   ./build/ob_replay_bench FILE[.gz] --all-symbols   [...]
//   ./build/ob_replay_bench FILE[.gz] --decode-only   [...]
//
// What it does, in order:
//   1. Loads the first N frames of FILE (default 20,000,000) into one in-memory buffer, still
//      framed (2-byte length + payload). Decompression happens here, outside every timed run.
//   2. Warm-up: one untimed replay of the whole buffer.
//   3. R timed runs (default 5). Each builds a fresh filter outside the timing, then times
//      replay() over a MemorySource with one steady_clock read before and one after. The timed
//      work is the production path: FrameReader (a memcpy from the buffer into its 1 MiB
//      window), decode(), the stock filter, the replay engine and the books.
//   4. Checks that every run (warm-up included) produced the same counts, so a run that went
//      wrong cannot be reported as fast.
//   5. Counts heap allocations (a replaced global operator new) during every timed run, and
//      how many of them happened while the second half of the buffer was replayed. Books and
//      pools grow early in the day and then reuse their memory, so in a steady state that
//      second-half count stays near zero while the frames keep coming: the proof that the
//      replay does not allocate per message.
//   6. With --sample-every K, one more run with ReplayOptions::timing set prints the phase
//      breakdown and per-message latency percentiles. It is separate so that the clock reads
//      of sampling never perturb the throughput runs.
//
// Modes: --ticker SYM (SingleStockFilter), --all-symbols (AllStocksFilter), --decode-only
// (a filter that accepts nothing: framing + decode + the loop, no routing and no books).
//
// The numbers are for this in-memory slice only: no gunzip, no disk. The peak memory printed
// at the end includes the buffer itself.

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <vector>

#include "orderbook/itch_replay.hpp"
#include "orderbook/itch_stream.hpp"
#include "orderbook/replay_timing.hpp"
#include "orderbook/stock_filter.hpp"

// Counting allocator for the whole program: every operator new adds one. Relaxed atomics,
// because nothing is ordered by them; the replay itself is single-threaded here.
namespace {
std::atomic<std::uint64_t> g_allocations{0};
std::atomic<std::uint64_t> g_allocated_bytes{0};

void* counted_alloc(std::size_t n) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    g_allocated_bytes.fetch_add(n, std::memory_order_relaxed);
    if (void* p = std::malloc(n == 0 ? 1 : n)) return p;
    throw std::bad_alloc();
}
void* counted_alloc_aligned(std::size_t n, std::align_val_t al) {
    g_allocations.fetch_add(1, std::memory_order_relaxed);
    g_allocated_bytes.fetch_add(n, std::memory_order_relaxed);
    const auto a = static_cast<std::size_t>(al);
    const std::size_t rounded = n == 0 ? a : (n + a - 1) / a * a;  // aligned_alloc needs this
    if (void* p = std::aligned_alloc(a, rounded)) return p;
    throw std::bad_alloc();
}
}  // namespace

void* operator new(std::size_t n) { return counted_alloc(n); }
void* operator new[](std::size_t n) { return counted_alloc(n); }
void* operator new(std::size_t n, std::align_val_t al) { return counted_alloc_aligned(n, al); }
void* operator new[](std::size_t n, std::align_val_t al) { return counted_alloc_aligned(n, al); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }

namespace {

using namespace ob::itch;
using Clock = std::chrono::steady_clock;

enum class Mode { Ticker, AllSymbols, DecodeOnly };

struct Args {
    std::string path;
    Mode mode = Mode::DecodeOnly;
    std::string ticker;
    std::uint64_t frames = 20'000'000;
    int runs = 5;
    std::uint64_t sample_every = 0;  // 0 = no timing run
    bool validate_all = false;
    // Regression guards (CI): exit 4 when the median is slower, or the second half allocates
    // more, than these. Off by default.
    std::uint64_t max_ns_per_frame = 0;
    std::optional<std::uint64_t> max_late_allocs;
};

// Accepts nothing: measures framing, decode and the replay loop alone.
class DecodeOnlyFilter final : public StockFilter {
  public:
    bool on_message(const Message&) override { return false; }
    bool check_invariants(std::string*) const override { return true; }
    void reset() override {}
    std::uint64_t problem_count() const override { return 0; }
};

// What one run produced; every run must produce the same.
struct Fingerprint {
    std::uint64_t frames = 0;
    std::uint64_t decode_errors = 0;
    std::uint64_t applied = 0;
    std::uint64_t problems = 0;
    std::uint64_t resting = 0;  // orders resting at the end, over all books
    bool operator==(const Fingerprint&) const = default;
};

struct RunResult {
    double seconds = 0;
    Fingerprint print;
    std::uint64_t allocations = 0;       // operator new calls during the timed replay
    std::uint64_t allocated_bytes = 0;
    std::uint64_t late_allocations = 0;  // ... of which while replaying the second half
};

// Passes a MemorySource through and notes the allocation count when the first read at or past
// the middle of the buffer happens (one relaxed load per 1 MiB read, so it costs nothing).
class HalfwayMark final : public ByteSource {
  public:
    HalfwayMark(ByteSource& inner, std::size_t total) : inner_(inner), half_(total / 2) {}
    std::ptrdiff_t read(std::uint8_t* dst, std::size_t n) override {
        if (!marked_ && offset_ >= half_) {
            mark_ = g_allocations.load(std::memory_order_relaxed);
            marked_ = true;
        }
        const std::ptrdiff_t got = inner_.read(dst, n);
        if (got > 0) offset_ += static_cast<std::size_t>(got);
        return got;
    }
    std::string error() const override { return inner_.error(); }
    bool marked() const { return marked_; }
    std::uint64_t mark() const { return mark_; }

  private:
    ByteSource& inner_;
    std::size_t half_;
    std::size_t offset_ = 0;
    bool marked_ = false;
    std::uint64_t mark_ = 0;
};

[[noreturn]] void die(const char* message) {
    std::fprintf(stderr, "error: %s\n", message);
    std::exit(1);
}

void usage(std::FILE* out, const char* argv0) {
    std::fprintf(out,
                 "usage: %s FILE[.gz] (--ticker SYMBOL | --all-symbols | --decode-only)\n"
                 "          [--frames N] [--runs R] [--sample-every K] [--validate-all]\n"
                 "          [--max-ns-per-frame X] [--max-late-allocs N]\n"
                 "  --frames N        frames loaded into memory (default 20000000; about 31 bytes\n"
                 "                    each on average, so 20M is roughly 0.65 GB)\n"
                 "  --runs R          timed runs after one warm-up (default 5)\n"
                 "  --sample-every K  one extra run with per-message timing every K frames\n"
                 "  --validate-all    decode and check every frame (no header-first skipping)\n"
                 "  --max-ns-per-frame X  regression guard: exit 4 if the median run takes more\n"
                 "                    than X ns per frame\n"
                 "  --max-late-allocs N   regression guard: exit 4 if a timed run makes more than\n"
                 "                    N heap allocations while replaying the second half\n",
                 argv0);
}

std::optional<std::uint64_t> number(const char* s) {
    if (s == nullptr || *s == '\0') return std::nullopt;
    char* end = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(s, &end, 10);
    if (errno != 0 || *end != '\0' || s[0] == '-') return std::nullopt;
    return v;
}

Args parse(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            usage(stdout, argv[0]);
            std::exit(0);
        }
    }
    if (argc < 3 || argv[1][0] == '-') {
        usage(stderr, argv[0]);
        std::exit(1);
    }
    a.path = argv[1];
    int modes = 0;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        const char* value = i + 1 < argc ? argv[i + 1] : nullptr;
        auto positive = [&](const char* what) {
            const auto v = number(value);
            if (!v || *v == 0) {
                std::fprintf(stderr, "error: %s needs a positive number\n", what);
                std::exit(1);
            }
            ++i;
            return *v;
        };
        if (arg == "--ticker") {
            if (value == nullptr) die("--ticker needs a symbol");
            const auto t = normalize_ticker(value);
            if (!t) die("not a valid ITCH symbol");
            a.ticker = *t;
            a.mode = Mode::Ticker;
            ++modes;
            ++i;
        } else if (arg == "--all-symbols") {
            a.mode = Mode::AllSymbols;
            ++modes;
        } else if (arg == "--decode-only") {
            a.mode = Mode::DecodeOnly;
            ++modes;
        } else if (arg == "--frames") {
            a.frames = positive("--frames");
        } else if (arg == "--runs") {
            a.runs = static_cast<int>(std::min<std::uint64_t>(positive("--runs"), 1000));
        } else if (arg == "--validate-all") {
            a.validate_all = true;
        } else if (arg == "--sample-every") {
            a.sample_every = positive("--sample-every");
        } else if (arg == "--max-ns-per-frame") {
            a.max_ns_per_frame = positive("--max-ns-per-frame");
        } else if (arg == "--max-late-allocs") {
            a.max_late_allocs = number(value);
            if (!a.max_late_allocs) die("--max-late-allocs needs a number");
            ++i;
        } else {
            std::fprintf(stderr, "error: unknown option %s\n", arg.c_str());
            std::exit(1);
        }
    }
    if (modes != 1) die("give exactly one of --ticker SYMBOL, --all-symbols or --decode-only");
    return a;
}

// Reads up to `frames` frames from `path` and returns them still framed, ending with an
// end-of-session marker so that a replay of the buffer ends cleanly.
std::vector<std::uint8_t> load(const std::string& path, std::uint64_t frames,
                               std::uint64_t& loaded) {
    std::string open_error;
    const std::unique_ptr<ByteSource> input = open_itch_file(path, open_error);
    if (!input) die(open_error.c_str());
    ByteSource& source = *input;
    FrameReader reader(source);
    std::vector<std::uint8_t> buf;
    // About 32 bytes per frame on a real day; untouched reserved pages cost no memory.
    buf.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(frames, 1u << 30) * 40));
    Bytes payload;
    loaded = 0;
    while (loaded < frames) {
        const FrameStatus fs = reader.next(payload);
        if (fs == FrameStatus::EndOfSession) continue;
        if (fs != FrameStatus::Frame) {
            if (fs == FrameStatus::SourceError) die(source.error().c_str());
            break;  // end of the file, or a truncated last frame (not included)
        }
        buf.push_back(static_cast<std::uint8_t>(payload.size() >> 8));
        buf.push_back(static_cast<std::uint8_t>(payload.size() & 0xFF));
        buf.insert(buf.end(), payload.begin(), payload.end());
        ++loaded;
    }
    buf.push_back(0);  // end-of-session marker (zero-length frame)
    buf.push_back(0);
    return buf;
}

RunResult run_once(const Args& a, const std::vector<std::uint8_t>& buf, ReplayTiming* timing) {
    MemorySource memory(Bytes(buf.data(), buf.size()));
    HalfwayMark source(memory, buf.size());
    ReplayOptions opt;
    opt.timing = timing;
    opt.validate_all = a.validate_all;
    RunResult out;
    std::uint64_t a0 = 0;
    std::uint64_t b0 = 0;
    auto start = [&] {
        a0 = g_allocations.load(std::memory_order_relaxed);
        b0 = g_allocated_bytes.load(std::memory_order_relaxed);
        return Clock::now();
    };
    // Called right after the clock stops, before the report or the filter is touched.
    auto stop = [&] {
        out.allocations = g_allocations.load(std::memory_order_relaxed) - a0;
        out.allocated_bytes = g_allocated_bytes.load(std::memory_order_relaxed) - b0;
        out.late_allocations =
            source.marked() ? g_allocations.load(std::memory_order_relaxed) - source.mark() : 0;
        out.late_allocations = std::min(out.late_allocations, out.allocations);
    };
    auto finish = [&](const ReplayReport& r, std::uint64_t resting) {
        out.print = {r.frames, r.decode_errors, r.applied_messages, r.replay_problems, resting};
    };
    // Each filter is built before the clock starts and destroyed after it stops.
    if (a.mode == Mode::Ticker) {
        auto f = std::make_unique<SingleStockFilter>(a.ticker);
        const auto t0 = start();
        const ReplayReport r = replay(source, *f, opt);
        out.seconds = std::chrono::duration<double>(Clock::now() - t0).count();
        stop();
        finish(r, f->book().order_count());
    } else if (a.mode == Mode::AllSymbols) {
        auto f = std::make_unique<AllStocksFilter>();
        const auto t0 = start();
        const ReplayReport r = replay(source, *f, opt);
        out.seconds = std::chrono::duration<double>(Clock::now() - t0).count();
        stop();
        finish(r, f->live_orders());
    } else {
        DecodeOnlyFilter f;
        const auto t0 = start();
        const ReplayReport r = replay(source, f, opt);
        out.seconds = std::chrono::duration<double>(Clock::now() - t0).count();
        stop();
        finish(r, 0);
    }
    return out;
}

std::string with_commas(std::uint64_t v) {
    std::string s = std::to_string(v);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(static_cast<std::size_t>(i), ",");
    return s;
}

}  // namespace

int main(int argc, char** argv) {
    const Args a = parse(argc, argv);
#ifndef NDEBUG
    std::fprintf(stderr, "warning: assertions are on; build with -DCMAKE_BUILD_TYPE=Release "
                         "for meaningful numbers\n");
#endif
    const char* mode = a.mode == Mode::Ticker       ? "ticker"
                       : a.mode == Mode::AllSymbols ? "all symbols"
                                                    : "decode only";
    std::printf("ob_replay_bench: %s, mode %s%s%s\n", a.path.c_str(), mode,
                a.mode == Mode::Ticker ? " " : "", a.ticker.c_str());

    std::uint64_t loaded = 0;
    const auto l0 = Clock::now();
    const std::vector<std::uint8_t> buf = load(a.path, a.frames, loaded);
    const double load_s = std::chrono::duration<double>(Clock::now() - l0).count();
    std::printf("  loaded      %s frames, %s bytes in %.2f s with %s (not timed below)\n",
                with_commas(loaded).c_str(), with_commas(buf.size()).c_str(), load_s,
                inflate_library());

    const RunResult warm = run_once(a, buf, nullptr);
    std::vector<double> secs;
    bool consistent = true;
    RunResult last;
    std::uint64_t worst_late = 0;
    for (int i = 0; i < a.runs; ++i) {
        last = run_once(a, buf, nullptr);
        secs.push_back(last.seconds);
        consistent = consistent && last.print == warm.print;
        worst_late = std::max(worst_late, last.late_allocations);
    }
    std::vector<double> sorted = secs;
    std::sort(sorted.begin(), sorted.end());
    const double median = sorted.size() % 2 == 1
                              ? sorted[sorted.size() / 2]
                              : (sorted[sorted.size() / 2 - 1] + sorted[sorted.size() / 2]) / 2;
    const double n = static_cast<double>(warm.print.frames);

    std::printf("  result      %s frames, %s applied to a book, %s problems, %s resting at end\n",
                with_commas(warm.print.frames).c_str(), with_commas(warm.print.applied).c_str(),
                with_commas(warm.print.problems).c_str(), with_commas(warm.print.resting).c_str());
    std::printf("  runs        ");
    for (const double s : secs) std::printf("%.3f ", s);
    std::printf("s (after 1 warm-up)\n");
    std::printf("  median      %.3f s (min %.3f, max %.3f): %.2f M frames/s, %.1f ns/frame\n",
                median, sorted.front(), sorted.back(), n / median / 1e6, median * 1e9 / n);
    if (warm.print.applied != 0) {
        std::printf("  applied     %.2f M msgs/s at the median\n",
                    static_cast<double>(warm.print.applied) / median / 1e6);
    }
    // Allocation counts are deterministic for a given input, so the last run stands for all.
    std::printf("  heap allocs %s in the timed replay (%s bytes, %.3f per 1,000 frames); "
                "%s while replaying the second half\n",
                with_commas(last.allocations).c_str(), with_commas(last.allocated_bytes).c_str(),
                n == 0 ? 0.0 : static_cast<double>(last.allocations) * 1000.0 / n,
                with_commas(last.late_allocations).c_str());
    if (!consistent) {
        std::fprintf(stderr, "error: runs produced different results\n");
        return 2;
    }
    bool guard_ok = true;
    if (a.max_ns_per_frame != 0) {
        const double ns = n == 0 ? 0.0 : median * 1e9 / n;
        const bool pass = ns <= static_cast<double>(a.max_ns_per_frame);
        guard_ok = guard_ok && pass;
        std::printf("  guard       %s: median %.1f ns/frame, limit %llu\n", pass ? "PASS" : "FAIL",
                    ns, static_cast<unsigned long long>(a.max_ns_per_frame));
    }
    if (a.max_late_allocs) {
        const bool pass = worst_late <= *a.max_late_allocs;
        guard_ok = guard_ok && pass;
        std::printf("  guard       %s: at most %s allocations in a second half, limit %s\n",
                    pass ? "PASS" : "FAIL", with_commas(worst_late).c_str(),
                    with_commas(*a.max_late_allocs).c_str());
    }
    if (a.sample_every != 0) {
        ReplayTiming timing;
        timing.sample_every = a.sample_every;
        const RunResult r = run_once(a, buf, &timing);
        if (!(r.print == warm.print)) {
            std::fprintf(stderr, "error: the timing run produced different results\n");
            return 2;
        }
        print_timing(stdout, timing);
    } else {
        std::printf("  max RSS     %.1f MB (includes the %.1f MB buffer)\n",
                    static_cast<double>(peak_rss_bytes()) / 1e6,
                    static_cast<double>(buf.size()) / 1e6);
    }
    return guard_ok ? 0 : 4;
}
