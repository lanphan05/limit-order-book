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
//   5. With --sample-every K, one more run with ReplayOptions::timing set prints the phase
//      breakdown and per-message latency percentiles. It is separate so that the clock reads
//      of sampling never perturb the throughput runs.
//
// Modes: --ticker SYM (SingleStockFilter), --all-symbols (AllStocksFilter), --decode-only
// (a filter that accepts nothing: framing + decode + the loop, no routing and no books).
//
// The numbers are for this in-memory slice only: no gunzip, no disk. The peak memory printed
// at the end includes the buffer itself.

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "orderbook/itch_replay.hpp"
#include "orderbook/itch_stream.hpp"
#include "orderbook/replay_timing.hpp"
#include "orderbook/stock_filter.hpp"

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
};

[[noreturn]] void die(const char* message) {
    std::fprintf(stderr, "error: %s\n", message);
    std::exit(1);
}

void usage(std::FILE* out, const char* argv0) {
    std::fprintf(out,
                 "usage: %s FILE[.gz] (--ticker SYMBOL | --all-symbols | --decode-only)\n"
                 "          [--frames N] [--runs R] [--sample-every K] [--validate-all]\n"
                 "  --frames N        frames loaded into memory (default 20000000; about 31 bytes\n"
                 "                    each on average, so 20M is roughly 0.65 GB)\n"
                 "  --runs R          timed runs after one warm-up (default 5)\n"
                 "  --sample-every K  one extra run with per-message timing every K frames\n",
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
    MemorySource source(Bytes(buf.data(), buf.size()));
    ReplayOptions opt;
    opt.timing = timing;
    opt.validate_all = a.validate_all;
    RunResult out;
    auto finish = [&](const ReplayReport& r, std::uint64_t resting) {
        out.print = {r.frames, r.decode_errors, r.applied_messages, r.replay_problems, resting};
    };
    // Each filter is built before the clock starts and destroyed after it stops.
    if (a.mode == Mode::Ticker) {
        auto f = std::make_unique<SingleStockFilter>(a.ticker);
        const auto t0 = Clock::now();
        const ReplayReport r = replay(source, *f, opt);
        out.seconds = std::chrono::duration<double>(Clock::now() - t0).count();
        finish(r, f->book().order_count());
    } else if (a.mode == Mode::AllSymbols) {
        auto f = std::make_unique<AllStocksFilter>();
        const auto t0 = Clock::now();
        const ReplayReport r = replay(source, *f, opt);
        out.seconds = std::chrono::duration<double>(Clock::now() - t0).count();
        finish(r, f->live_orders());
    } else {
        DecodeOnlyFilter f;
        const auto t0 = Clock::now();
        const ReplayReport r = replay(source, f, opt);
        out.seconds = std::chrono::duration<double>(Clock::now() - t0).count();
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
    for (int i = 0; i < a.runs; ++i) {
        const RunResult r = run_once(a, buf, nullptr);
        secs.push_back(r.seconds);
        consistent = consistent && r.print == warm.print;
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
    if (!consistent) {
        std::fprintf(stderr, "error: runs produced different results\n");
        return 2;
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
    return 0;
}
