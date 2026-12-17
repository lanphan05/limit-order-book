// Synthetic, deterministic benchmark for ob::OrderBook.
//
//   ./build/ob_benchmark [--orders N] [--seed S] [--sample-every K]
//
// What it does, in order:
//   1. Generates the whole operation stream up front (outside any timing). Generation drives a
//      private "shadow" OrderBook so it always knows which ids are still resting, including
//      orders that were removed because they were filled. Every cancel and modify therefore
//      targets an order that is resting at that point in the stream.
//   2. Warm-up: replays the full stream once on a throwaway book (not timed).
//   3. Throughput run: replays the stream on a fresh book with ONE clock read before the first
//      operation and ONE after the last. Reports operations per second.
//   4. Latency run: replays the stream on another fresh book, reading the clock immediately
//      before and after every K-th operation call. Samples go into storage allocated before
//      the run. Sorting for percentiles happens after the run.
//   5. Checks that every replay produced exactly the counts the generator predicted.
//
// This is a synthetic workload. It is not a NASDAQ ITCH replay and its numbers should not be
// read as exchange or production latencies.

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

#include "orderbook/order_book.hpp"

namespace {

using ob::OrderBook;
using ob::OrderId;
using ob::Price;
using ob::Quantity;
using ob::Side;
using Clock = std::chrono::steady_clock;
static_assert(Clock::is_steady);

// ---------------------------------------------------------------------------------------------
// Workload parameters (documented in README.md and docs/design.md).
// ---------------------------------------------------------------------------------------------
constexpr Price kMidPrice = 100'000;     // starting reference price, in ticks
constexpr Price kPriceLow = 99'000;      // every generated price is clamped to [low, high]
constexpr Price kPriceHigh = 101'000;
constexpr Price kPassiveDepth = 50;      // passive adds land 0..49 ticks behind the opposite best
constexpr Price kCrossDepth = 5;         // crossing adds reach 0..4 ticks through the opposite best
constexpr Price kRepriceMaxTicks = 10;   // price-change modifies move 1..10 ticks either way
constexpr Quantity kMinQty = 1;          // new-order quantity range [1, 100]
constexpr Quantity kMaxQty = 100;
constexpr Quantity kMaxQtyIncrease = 50; // quantity-increase modifies add 1..50

// Intended mix, in percent of operations. The realised mix differs slightly: a cancel or
// modify drawn while the book is empty becomes an add, and a "decrease" drawn for an order with
// quantity 1 becomes a price change. The actual counts are always printed.
constexpr unsigned kPctAdd = 45;     // of which kPctCrossingOfAdds are aimed through the spread
constexpr unsigned kPctCancel = 30;  // remaining 25% are modifies, split evenly 3 ways
constexpr unsigned kPctCrossingOfAdds = 20;

constexpr std::uint64_t kDefaultOps = 1'000'000;
constexpr std::uint64_t kDefaultSeed = 20261214;

enum class OpType : std::uint8_t { Add, Cancel, Modify };

// Finer-grained label, only used for reporting.
enum class Kind : std::uint8_t {
    AddPassive,     // add that produced no trades when generated
    AddCrossing,    // add that produced at least one trade when generated
    Cancel,
    ModifyDecrease, // same price, smaller quantity: in-place edit, keeps priority
    ModifyIncrease, // same price, larger quantity: cancel + re-add
    ModifyPrice,    // new price, same quantity: cancel + re-add, may trade
    Count
};
constexpr const char* kKindNames[] = {"add (passive)",      "add (crossing)",
                                      "cancel",             "modify (qty down)",
                                      "modify (qty up)",    "modify (price change)"};
constexpr std::size_t kKinds = static_cast<std::size_t>(Kind::Count);

struct Op {
    OpType type;
    Kind kind;
    Side side;
    OrderId id;
    Price price;
    Quantity qty;
};

struct Expected {
    std::uint64_t kind_counts[kKinds] = {};
    std::uint64_t trades = 0;
    std::uint64_t traded_qty = 0;
    std::uint64_t ops_that_traded = 0;
    std::size_t final_resting = 0;
    std::size_t peak_resting = 0;
};

// The standard fixes mt19937_64's output sequence, but std::uniform_int_distribution is
// implementation-defined (libc++ and libstdc++ differ). Reducing with % keeps the workload
// identical on every compiler. The modulo bias is below 1e-16 for these tiny ranges.
class Rng {
  public:
    explicit Rng(std::uint64_t seed) : gen_(seed) {}
    // Uniform integer in [0, n).
    std::uint64_t below(std::uint64_t n) { return gen_() % n; }
    Price price_offset(Price n) { return static_cast<Price>(below(static_cast<std::uint64_t>(n))); }
    Quantity qty_in(Quantity lo, Quantity hi) {
        return static_cast<Quantity>(lo + below(static_cast<std::uint64_t>(hi - lo) + 1));
    }

  private:
    std::mt19937_64 gen_;
};

Price clamp_price(Price p) { return std::clamp(p, kPriceLow, kPriceHigh); }

[[noreturn]] void die(const char* msg) {
    std::fprintf(stderr, "benchmark: internal check failed: %s\n", msg);
    std::exit(2);
}

// Tracks the resting orders of the shadow book: O(1) insert, erase and uniform random pick.
class LiveSet {
  public:
    struct Info {
        Side side;
        Price price;
        Quantity qty;  // remaining quantity, kept in step with partial fills
        std::size_t pos;
    };

    void reserve(std::size_t n) {
        info_.reserve(n);
        ids_.reserve(n);
    }
    bool empty() const { return ids_.empty(); }
    std::size_t size() const { return ids_.size(); }
    OrderId pick(Rng& rng) const { return ids_[rng.below(ids_.size())]; }
    Info& at(OrderId id) { return info_.at(id); }

    void insert(OrderId id, Side side, Price price, Quantity qty) {
        info_[id] = Info{side, price, qty, ids_.size()};
        ids_.push_back(id);
    }
    void erase(OrderId id) {
        auto it = info_.find(id);
        if (it == info_.end()) die("erase of unknown id");
        const std::size_t pos = it->second.pos;
        ids_[pos] = ids_.back();
        info_[ids_[pos]].pos = pos;
        ids_.pop_back();
        info_.erase(it);
    }

  private:
    std::unordered_map<OrderId, Info> info_;
    std::vector<OrderId> ids_;
};

// Applies the fills of one add/modify to the live set. Returns the quantity the taker filled.
Quantity apply_fills(const std::vector<ob::Trade>& trades, OrderId taker, LiveSet& live,
                     const OrderBook& shadow, Expected& exp) {
    Quantity taker_filled = 0;
    for (const ob::Trade& t : trades) {
        if (t.taker_id != taker) die("trade with unexpected taker");
        taker_filled += t.quantity;
        LiveSet::Info& maker = live.at(t.maker_id);
        maker.qty -= t.quantity;
        if (maker.qty == 0) {
            if (shadow.contains(t.maker_id)) die("filled maker still resting");
            live.erase(t.maker_id);
        }
        exp.traded_qty += t.quantity;
    }
    exp.trades += trades.size();
    if (!trades.empty()) ++exp.ops_that_traded;
    return taker_filled;
}

std::vector<Op> generate(std::uint64_t n_ops, std::uint64_t seed, Expected& exp) {
    Rng rng(seed);
    OrderBook shadow;
    LiveSet live;
    live.reserve(1u << 16);
    std::vector<Op> ops;
    ops.reserve(n_ops);
    OrderId next_id = 1;

    auto make_add = [&]() -> Op {
        const Side side = rng.below(2) == 0 ? Side::Buy : Side::Sell;
        const bool aim_cross = rng.below(100) < kPctCrossingOfAdds;
        const Quantity qty = rng.qty_in(kMinQty, kMaxQty);
        const auto opp = side == Side::Buy ? shadow.best_ask() : shadow.best_bid();
        Price price;
        if (aim_cross && opp) {
            // Through the opposite best by 0..4 ticks: may sweep several levels.
            const Price off = rng.price_offset(kCrossDepth);
            price = clamp_price(side == Side::Buy ? *opp + off : *opp - off);
        } else {
            // At least one tick behind the opposite best (or around the mid if that side is
            // empty), so the order rests without trading.
            const Price edge = side == Side::Buy ? (opp ? *opp - 1 : kMidPrice - 1)
                                                 : (opp ? *opp + 1 : kMidPrice + 1);
            const Price off = rng.price_offset(kPassiveDepth);
            price = clamp_price(side == Side::Buy ? edge - off : edge + off);
        }
        return Op{OpType::Add, Kind::AddPassive, side, next_id++, price, qty};
    };

    for (std::uint64_t i = 0; i < n_ops; ++i) {
        const std::uint64_t r = rng.below(100);
        Op op{};
        if (r < kPctAdd || live.empty()) {
            op = make_add();
            const auto trades = shadow.add_limit(op.id, op.side, op.price, op.qty);
            const Quantity filled = apply_fills(trades, op.id, live, shadow, exp);
            op.kind = trades.empty() ? Kind::AddPassive : Kind::AddCrossing;
            if (filled < op.qty) live.insert(op.id, op.side, op.price, op.qty - filled);
        } else if (r < kPctAdd + kPctCancel) {
            const OrderId id = live.pick(rng);
            op = Op{OpType::Cancel, Kind::Cancel, live.at(id).side, id, 0, 0};
            if (!shadow.cancel(id)) die("generated cancel failed");
            live.erase(id);
        } else {
            const OrderId id = live.pick(rng);
            LiveSet::Info& info = live.at(id);
            const Side side = info.side;
            const Price old_price = info.price;
            const Quantity old_qty = info.qty;
            std::uint64_t which = rng.below(3);
            if (which == 0 && old_qty <= 1) which = 2;  // cannot shrink a 1-lot

            op = Op{OpType::Modify, Kind::ModifyPrice, side, id, old_price, old_qty};
            if (which == 0) {
                op.kind = Kind::ModifyDecrease;
                op.qty = rng.qty_in(1, old_qty - 1);
            } else if (which == 1) {
                op.kind = Kind::ModifyIncrease;
                op.qty = old_qty + rng.qty_in(1, kMaxQtyIncrease);
            } else {
                const Price step = 1 + rng.price_offset(kRepriceMaxTicks);
                Price p = clamp_price(rng.below(2) == 0 ? old_price + step : old_price - step);
                if (p == old_price) p = old_price == kPriceLow ? old_price + 1 : old_price - 1;
                op.price = p;
            }

            const auto trades = shadow.modify(id, op.price, op.qty);
            const Quantity filled = apply_fills(trades, id, live, shadow, exp);
            if (shadow.contains(id)) {
                LiveSet::Info& now = live.at(id);
                now.price = op.price;
                now.qty = op.qty - filled;
            } else {
                live.erase(id);  // fully filled while repricing through the spread
            }
        }
        if (live.size() != shadow.order_count()) die("live set out of sync with shadow book");
        exp.peak_resting = std::max(exp.peak_resting, live.size());
        ++exp.kind_counts[static_cast<std::size_t>(op.kind)];
        ops.push_back(op);
    }
    exp.final_resting = live.size();
    return ops;
}

// ---------------------------------------------------------------------------------------------
// Replay
// ---------------------------------------------------------------------------------------------
struct RunResult {
    std::uint64_t adds = 0;
    std::uint64_t cancels_ok = 0;
    std::uint64_t cancels_failed = 0;
    std::uint64_t modifies = 0;
    std::uint64_t trades = 0;
    std::uint64_t traded_qty = 0;
    std::size_t final_resting = 0;
    double seconds = 0;
};

// Executes one operation and folds its outcome into `r`. Inlined into both timed loops.
inline void execute(OrderBook& book, const Op& op, RunResult& r) {
    switch (op.type) {
        case OpType::Add: {
            const auto trades = book.add_limit(op.id, op.side, op.price, op.qty);
            ++r.adds;
            r.trades += trades.size();
            for (const auto& t : trades) r.traded_qty += t.quantity;
            break;
        }
        case OpType::Cancel:
            if (book.cancel(op.id)) {
                ++r.cancels_ok;
            } else {
                ++r.cancels_failed;
            }
            break;
        case OpType::Modify: {
            const auto trades = book.modify(op.id, op.price, op.qty);
            ++r.modifies;
            r.trades += trades.size();
            for (const auto& t : trades) r.traded_qty += t.quantity;
            break;
        }
    }
}

RunResult run_throughput(const std::vector<Op>& ops) {
    RunResult r;
    OrderBook book;  // constructed before the clock starts
    const auto t0 = Clock::now();
    for (const Op& op : ops) execute(book, op, r);
    const auto t1 = Clock::now();
    r.seconds = std::chrono::duration<double>(t1 - t0).count();
    r.final_resting = book.order_count();
    return r;  // book is destroyed after the clock stopped
}

// `samples` must already have room for every sample; nothing is allocated here.
RunResult run_latency(const std::vector<Op>& ops, std::uint64_t every,
                      std::vector<std::uint32_t>& samples) {
    RunResult r;
    OrderBook book;
    std::size_t n = 0;
    std::uint64_t countdown = 0;
    const auto t_start = Clock::now();
    for (const Op& op : ops) {
        if (countdown == 0) {
            countdown = every - 1;
            const auto t0 = Clock::now();
            execute(book, op, r);
            const auto t1 = Clock::now();
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
            samples[n++] = static_cast<std::uint32_t>(std::min<long long>(ns, UINT32_MAX));
        } else {
            --countdown;
            execute(book, op, r);
        }
    }
    const auto t_end = Clock::now();
    r.seconds = std::chrono::duration<double>(t_end - t_start).count();
    r.final_resting = book.order_count();
    if (n != samples.size()) die("sample count mismatch");
    return r;
}

// ---------------------------------------------------------------------------------------------
// Reporting helpers (all outside timed regions)
// ---------------------------------------------------------------------------------------------
// Nearest-rank percentile of a sorted vector.
std::uint32_t percentile(const std::vector<std::uint32_t>& sorted, double p) {
    if (sorted.empty()) return 0;
    auto rank = static_cast<std::size_t>(p / 100.0 * static_cast<double>(sorted.size()) + 0.999999);
    rank = std::clamp<std::size_t>(rank, 1, sorted.size());
    return sorted[rank - 1];
}

// Smallest non-zero step the clock reports, and the median cost of two back-to-back reads.
void measure_clock(long long& resolution_ns, long long& overhead_ns) {
    resolution_ns = LLONG_MAX;
    for (int i = 0; i < 1000; ++i) {
        const auto a = Clock::now();
        auto b = Clock::now();
        while (b == a) b = Clock::now();
        resolution_ns = std::min<long long>(
            resolution_ns, std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
    }
    std::vector<long long> d(100'000);
    for (auto& x : d) {
        const auto a = Clock::now();
        const auto b = Clock::now();
        x = std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count();
    }
    std::nth_element(d.begin(), d.begin() + static_cast<std::ptrdiff_t>(d.size() / 2), d.end());
    overhead_ns = d[d.size() / 2];
}

const char* build_note() {
#if defined(__SANITIZE_ADDRESS__)
    return "WARNING: AddressSanitizer build, numbers are not meaningful";
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
    return "WARNING: AddressSanitizer build, numbers are not meaningful";
#endif
#endif
#if !defined(__OPTIMIZE__)
    return "WARNING: unoptimized build, use -DCMAKE_BUILD_TYPE=Release";
#elif !defined(NDEBUG)
    return "optimized, but NDEBUG is not defined (asserts on)";
#else
    return "optimized, NDEBUG defined";
#endif
}

bool parse_u64(const char* s, std::uint64_t& out) {
    if (s == nullptr || *s == '\0' || *s == '-') return false;
    char* end = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(s, &end, 10);
    if (errno != 0 || *end != '\0') return false;
    out = v;
    return true;
}

void usage(const char* argv0) {
    std::printf(
        "usage: %s [--orders N] [--seed S] [--sample-every K] [--max-ns-per-op X]\n"
        "  --orders N        total operations (adds + cancels + modifies), default %llu\n"
        "  --seed S          mt19937_64 seed, default %llu\n"
        "  --sample-every K  time every K-th operation in the latency run, default 1\n"
        "  --max-ns-per-op X regression guard: exit 4 if the throughput run's mean is above\n"
        "                    X ns per operation (CI uses a loose bound; off by default)\n",
        argv0, static_cast<unsigned long long>(kDefaultOps),
        static_cast<unsigned long long>(kDefaultSeed));
}

bool matches(const RunResult& r, const Expected& e) {
    const std::uint64_t adds = e.kind_counts[static_cast<std::size_t>(Kind::AddPassive)] +
                               e.kind_counts[static_cast<std::size_t>(Kind::AddCrossing)];
    const std::uint64_t cancels = e.kind_counts[static_cast<std::size_t>(Kind::Cancel)];
    return r.adds == adds && r.cancels_ok == cancels && r.cancels_failed == 0 &&
           r.trades == e.trades && r.traded_qty == e.traded_qty &&
           r.final_resting == e.final_resting;
}

}  // namespace

int main(int argc, char** argv) {
    std::uint64_t n_ops = kDefaultOps;
    std::uint64_t seed = kDefaultSeed;
    std::uint64_t every = 1;
    std::uint64_t max_ns_per_op = 0;  // 0 = no guard
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : nullptr;
        bool ok = true;
        if (std::strcmp(a, "--orders") == 0) {
            ok = parse_u64(v, n_ops) && n_ops > 0;
            ++i;
        } else if (std::strcmp(a, "--seed") == 0) {
            ok = parse_u64(v, seed);
            ++i;
        } else if (std::strcmp(a, "--sample-every") == 0) {
            ok = parse_u64(v, every) && every > 0;
            ++i;
        } else if (std::strcmp(a, "--max-ns-per-op") == 0) {
            ok = parse_u64(v, max_ns_per_op) && max_ns_per_op > 0;
            ++i;
        } else if (std::strcmp(a, "--help") == 0 || std::strcmp(a, "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            ok = false;
        }
        if (!ok) {
            std::fprintf(stderr, "bad or missing value for argument '%s'\n", a);
            usage(argv[0]);
            return 1;
        }
    }

    std::printf("ob_benchmark: synthetic workload (NOT an ITCH replay)\n");
    std::printf("  build:     %s\n", build_note());
#if defined(__clang__)
    std::printf("  compiler:  %s\n", __VERSION__);
#else
    std::printf("  compiler:  GCC %s\n", __VERSION__);
#endif
    std::printf("  args:      --orders %llu --seed %llu --sample-every %llu\n",
                static_cast<unsigned long long>(n_ops), static_cast<unsigned long long>(seed),
                static_cast<unsigned long long>(every));
    std::printf(
        "  workload:  prices %lld..%lld ticks (start mid %lld), qty %u..%u; intended mix "
        "%u%% add (%u%% of adds aimed through the spread), %u%% cancel, %u%% modify\n",
        static_cast<long long>(kPriceLow), static_cast<long long>(kPriceHigh),
        static_cast<long long>(kMidPrice), kMinQty, kMaxQty, kPctAdd, kPctCrossingOfAdds,
        kPctCancel, 100 - kPctAdd - kPctCancel);

    // 1. Generate (untimed).
    Expected exp;
    const auto g0 = Clock::now();
    const std::vector<Op> ops = generate(n_ops, seed, exp);
    const double gen_s = std::chrono::duration<double>(Clock::now() - g0).count();

    std::printf("\nGenerated operations (%.2f s, untimed):\n", gen_s);
    for (std::size_t k = 0; k < kKinds; ++k) {
        std::printf("  %-22s %10llu  (%5.2f%%)\n", kKindNames[k],
                    static_cast<unsigned long long>(exp.kind_counts[k]),
                    100.0 * static_cast<double>(exp.kind_counts[k]) / static_cast<double>(n_ops));
    }
    std::printf("  trades                 %10llu  (traded qty %llu, ops that traded %llu)\n",
                static_cast<unsigned long long>(exp.trades),
                static_cast<unsigned long long>(exp.traded_qty),
                static_cast<unsigned long long>(exp.ops_that_traded));
    std::printf("  resting orders         final %zu, peak %zu\n", exp.final_resting,
                exp.peak_resting);

    long long clock_res = 0;
    long long clock_overhead = 0;
    measure_clock(clock_res, clock_overhead);

    // 2. Warm-up (untimed): full pass on a throwaway book.
    const RunResult warm = run_throughput(ops);

    // 3. Throughput run.
    const RunResult thr = run_throughput(ops);

    // 4. Latency run. Storage is allocated (and touched) before the run starts.
    const std::size_t n_samples = static_cast<std::size_t>((n_ops + every - 1) / every);
    std::vector<std::uint32_t> samples(n_samples, 0);
    const RunResult lat = run_latency(ops, every, samples);

    // 5. Verify, then compute percentiles (sorting is outside every timed region).
    const bool ok = matches(warm, exp) && matches(thr, exp) && matches(lat, exp);

    std::printf("\nReplay check: %s (adds %llu, successful cancels %llu, failed cancels %llu, "
                "modifies %llu, trades %llu, final resting %zu)\n",
                ok ? "PASS, every run matches the generator" : "FAIL",
                static_cast<unsigned long long>(thr.adds),
                static_cast<unsigned long long>(thr.cancels_ok),
                static_cast<unsigned long long>(thr.cancels_failed),
                static_cast<unsigned long long>(thr.modifies),
                static_cast<unsigned long long>(thr.trades), thr.final_resting);

    std::printf("\nThroughput run (one clock read before op 1, one after op %llu):\n",
                static_cast<unsigned long long>(n_ops));
    std::printf("  elapsed     %.4f s\n", thr.seconds);
    std::printf("  throughput  %.0f ops/s  (%.1f ns/op mean)\n",
                static_cast<double>(n_ops) / thr.seconds,
                thr.seconds * 1e9 / static_cast<double>(n_ops));

    // Per-kind breakdown needs the op index of each sample: sample j is op j * every.
    std::vector<std::vector<std::uint32_t>> by_kind(kKinds);
    for (std::size_t j = 0; j < n_samples; ++j) {
        by_kind[static_cast<std::size_t>(ops[j * every].kind)].push_back(samples[j]);
    }
    std::sort(samples.begin(), samples.end());

    std::printf("\nLatency run (clock read immediately before and after each sampled call):\n");
    std::printf("  sampling    every %llu op(s), %zu samples, storage preallocated\n",
                static_cast<unsigned long long>(every), n_samples);
    std::printf("  clock       std::chrono::steady_clock, smallest step %lld ns, "
                "back-to-back read median %lld ns (not subtracted)\n",
                clock_res, clock_overhead);
    std::printf("  elapsed     %.4f s including timer overhead\n", lat.seconds);
    std::printf("  all ops     p50 %u ns | p90 %u ns | p99 %u ns | p99.9 %u ns | max %u ns\n",
                percentile(samples, 50), percentile(samples, 90), percentile(samples, 99),
                percentile(samples, 99.9), samples.empty() ? 0u : samples.back());
    for (std::size_t k = 0; k < kKinds; ++k) {
        auto& v = by_kind[k];
        std::sort(v.begin(), v.end());
        std::printf("  %-22s n=%-8zu p50 %5u ns | p99 %6u ns\n", kKindNames[k], v.size(),
                    percentile(v, 50), percentile(v, 99));
    }

    if (!ok) return 3;
    if (max_ns_per_op != 0) {
        const double mean_ns = thr.seconds * 1e9 / static_cast<double>(n_ops);
        const bool pass = mean_ns <= static_cast<double>(max_ns_per_op);
        std::printf("\nRegression guard: %s (mean %.1f ns/op, limit %llu)\n",
                    pass ? "PASS" : "FAIL", mean_ns,
                    static_cast<unsigned long long>(max_ns_per_op));
        if (!pass) return 4;
    }
    return 0;
}
