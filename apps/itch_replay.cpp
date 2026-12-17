// ob_itch_replay: rebuilds order books from a Nasdaq TotalView-ITCH 5.0 file (historical replay).
//
//   ./build/ob_itch_replay FILE[.gz] --ticker AAPL [--depth 10] [--strict] [--verbose]
//       [--snapshot-times 09:30,12:00,16:00] [--output snapshots.csv]
//   ./build/ob_itch_replay FILE[.gz] --all-symbols [--summary-csv FILE] [--top N]
//   ./build/ob_itch_replay --help            (every option)
//
// The file is streamed through zlib in 1 MiB chunks (never loaded whole), decoded with the
// stage 1 decoder and applied in feed order. The ticker is resolved to its stock locate from
// the file's own Stock Directory ('R') messages; only messages with that locate touch the book.
// Replay never matches: ITCH reports executions that already happened.
//
// Malformed frames and replay problems (unknown refs, over-executions, ...) are reported on
// stderr as they happen (the first 10 of each; all with --verbose) and counted in the summary.
// --strict stops at the first one instead.
//
// Exit code: 0 clean; 1 usage, input or output file error; 2 replay errors (decode errors,
// replay problems, invariant failure, crossed during regular hours, a --strict stop) or a feed
// that ended early (truncated or corrupt); 3 the ticker is not in the feed's Stock Directory.

#include "orderbook/itch_replay.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "orderbook/book_snapshot.hpp"
#include "orderbook/itch_stream.hpp"
#include "orderbook/replay_timing.hpp"
#include "orderbook/threaded_source.hpp"

namespace {

using namespace ob::itch;

void usage(std::FILE* out, const char* argv0) {
    std::fprintf(out,
                 "usage: %s FILE[.gz] --ticker SYMBOL [options]\n"
                 "       %s FILE[.gz] --all-symbols [options]\n"
                 "\n"
                 "Replays a Nasdaq TotalView-ITCH 5.0 file (gzip or plain) into order books.\n"
                 "\n"
                 "  --ticker SYMBOL         replay one stock (case-insensitive, e.g. AAPL)\n"
                 "  --all-symbols           replay every stock, one book each\n"
                 "  --depth N               price levels per side to print / snapshot (default 5)\n"
                 "  --snapshot-times LIST   book snapshots at these exchange-local (Eastern)\n"
                 "                          times, e.g. 09:30,12:00,16:00 or \"9:30 AM,4:00 PM\";\n"
                 "                          each is the book after every message stamped at or\n"
                 "                          before that time (ITCH timestamps, not the clock)\n"
                 "  --snapshot-every N      book snapshot every N ticker messages\n"
                 "  --output FILE           also write the snapshots to FILE as CSV, one row each\n"
                 "  --date YYYY-MM-DD       trading date for snapshots (default: from the file\n"
                 "                          name, e.g. 12302019.NASDAQ_ITCH50.gz)\n"
                 "  --strict                stop at the first decode error, replay problem or\n"
                 "                          invariant failure (exit 2)\n"
                 "  --verbose               report every error (not just the first 10 of each\n"
                 "                          kind) and progress every 10M frames, on stderr\n"
                 "  --check-every N         check book invariants every N applied messages\n"
                 "  --limit FRAMES          stop after FRAMES frames\n"
                 "  --stop-at-open          give up at 09:30 if the ticker has no directory entry\n"
                 "  --summary-csv FILE      (--all-symbols) one row per symbol\n"
                 "  --top N                 (--all-symbols) busiest symbols to list (default 20)\n"
                 "  --timing                also print a phase breakdown (decompression, decode,\n"
                 "                          routing + book), sampled per-message latency\n"
                 "                          percentiles and the peak memory\n"
                 "  --sample-every N        (--timing) time every Nth frame (default 64)\n"
                 "  --validate-all          decode and validate every frame's fields, including\n"
                 "                          other stocks' messages (default: their type and\n"
                 "                          length are checked, their fields are not decoded)\n"
                 "  --reader-thread         decompress on a second thread, overlapping gunzip\n"
                 "                          with decoding and the books (same results)\n"
                 "  -h, --help              show this help\n"
                 "\n"
                 "Exit code: 0 clean; 1 usage or file error; 2 replay errors or feed ended\n"
                 "early; 3 ticker not in the feed.\n",
                 argv0, argv0);
}

std::string clock_time(std::uint64_t ns) {
    return format_time_of_day(ns);
}

std::string dollars(ob::Price ticks) {
    return format_price(ticks);
}

std::string optional_time(const std::optional<std::uint64_t>& ns) {
    return ns ? clock_time(*ns) : std::string("-");
}

struct FileCloser {
    void operator()(std::FILE* f) const {
        if (f != nullptr) std::fclose(f);
    }
};
using File = std::unique_ptr<std::FILE, FileCloser>;

// Command-line settings shared by both modes.
struct Cli {
    std::string path;
    std::optional<std::string> ticker;
    bool all_symbols = false;
    bool stop_at_open = false;
    bool strict = false;
    bool verbose = false;
    std::size_t levels = 5;
    std::size_t top = 20;
    std::vector<std::uint64_t> snapshot_times;  // ns since midnight, ascending, unique
    std::string output_path;                    // snapshot CSV
    std::string trading_date;                   // YYYY-MM-DD from --date or the file name
    std::string summary_path;                   // --all-symbols CSV
    bool timing = false;                        // --timing
    bool reader_thread = false;                 // --reader-thread
    std::uint64_t sample_every = 64;            // --sample-every
    ReplayOptions opt;
};

void write_snapshot_csv(std::FILE* out, const BookSnapshot& snap, std::size_t levels) {
    std::fputs(snapshot_csv_row(snap, levels).c_str(), out);
}

void print_levels(const std::vector<ob::OrderBook::LevelSummary>& bids,
                  const std::vector<ob::OrderBook::LevelSummary>& asks) {
    for (std::size_t i = 0; i < std::max(bids.size(), asks.size()); ++i) {
        std::string left, right;
        if (i < bids.size()) {
            left = std::to_string(bids[i].quantity) + " @ " + dollars(bids[i].price);
        }
        if (i < asks.size()) {
            right = dollars(asks[i].price) + " x " + std::to_string(asks[i].quantity);
        }
        std::printf("  %24s | %-24s\n", left.c_str(), right.c_str());
    }
    if (bids.empty() && asks.empty()) std::printf("  (empty book)\n");
}

std::string with_commas(std::uint64_t n) {
    std::string digits = std::to_string(n), out;
    for (std::size_t i = 0; i < digits.size(); ++i) {
        if (i != 0 && (digits.size() - i) % 3 == 0) out += ',';
        out += digits[i];
    }
    return out;
}

void print_snapshot(const BookSnapshot& s) {
    auto price = [](const std::optional<ob::Price>& p) {
        return p ? dollars(*p) : std::string("-");
    };
    std::printf("\n  %s %s ET  %s (locate %u)\n",
                s.trading_date.empty() ? "(date unknown)" : s.trading_date.c_str(),
                clock_time(s.time_ns).c_str(), s.symbol.c_str(), s.stock_locate);
    std::printf("    last %s update  %s\n", s.symbol.c_str(),
                s.last_update_ns != 0 ? clock_time(s.last_update_ns).c_str() : "-");
    std::printf("    best bid %-12s best ask %-12s spread %s\n", price(s.best_bid).c_str(),
                price(s.best_ask).c_str(), price(s.spread()).c_str());
    std::printf("    live orders %s (bids %s, asks %s)\n", with_commas(s.orders).c_str(),
                with_commas(s.bid_total.orders).c_str(), with_commas(s.ask_total.orders).c_str());
    std::printf("    total shares: bid %s on %zu levels, ask %s on %zu levels\n",
                with_commas(s.bid_total.quantity).c_str(), s.bid_total.levels,
                with_commas(s.ask_total.quantity).c_str(), s.ask_total.levels);
    std::printf("    %10s %7s %12s | %-12s %-7s %-10s\n", "bid shares", "orders", "bid", "ask",
                "orders", "ask shares");
    for (std::size_t i = 0; i < std::max(s.bids.size(), s.asks.size()); ++i) {
        char left[64] = "", right[64] = "";
        if (i < s.bids.size()) {
            std::snprintf(left, sizeof left, "%10" PRIu64 " %7zu %12s", s.bids[i].quantity,
                          s.bids[i].orders, dollars(s.bids[i].price).c_str());
        }
        if (i < s.asks.size()) {
            std::snprintf(right, sizeof right, "%-12s %-7zu %-10" PRIu64,
                          dollars(s.asks[i].price).c_str(), s.asks[i].orders, s.asks[i].quantity);
        }
        std::printf("    %31s | %s\n", left, right);
    }
    if (s.bids.empty() && s.asks.empty()) std::printf("    (empty book)\n");
}

// Reports decode errors and replay problems on stderr as they happen: the first kShown of each
// kind, or all of them with --verbose.
class ErrorLog {
  public:
    static constexpr std::uint64_t kShown = 10;
    explicit ErrorLog(bool verbose) : verbose_(verbose) {}

    void decode_error(const DecodeIssue& d) {
        if (!show(decode_errors_)) return;
        const char type = d.type >= 0x20 && d.type < 0x7f ? d.type : '?';
        std::fprintf(stderr, "decode error: frame %" PRIu64 ", type '%c' (0x%02x), %zu bytes: %s\n",
                     d.frame, type, static_cast<unsigned>(static_cast<unsigned char>(d.type)),
                     d.length, d.reason);
    }
    void problem(const BookProblem& p) {
        if (!show(problems_)) return;
        std::fprintf(stderr, "replay problem: %s %.*s (locate %u) %c ref %" PRIu64 ": %s\n",
                     clock_time(p.timestamp_ns).c_str(), static_cast<int>(p.symbol.size()),
                     p.symbol.data(), p.stock_locate, p.type, p.order_ref,
                     replay_problem_name(p.kind));
    }
    // A note for whatever was not shown.
    void finish() const {
        if (decode_errors_ > kShown && !verbose_) {
            std::fprintf(stderr,
                         "(%" PRIu64 " more decode errors not shown; --verbose shows all)\n",
                         decode_errors_ - kShown);
        }
        if (problems_ > kShown && !verbose_) {
            std::fprintf(stderr,
                         "(%" PRIu64 " more replay problems not shown; --verbose shows all)\n",
                         problems_ - kShown);
        }
    }

  private:
    bool show(std::uint64_t& count) { return ++count <= kShown || verbose_; }
    bool verbose_;
    std::uint64_t decode_errors_ = 0;
    std::uint64_t problems_ = 0;
};

// Hooks the error log, strict mode and --verbose progress into the replay options.
void wire_reporting(const Cli& cli, ReplayOptions& opt, ErrorLog& log) {
    opt.stop_on_error = cli.strict;
    opt.on_decode_error = [&log](const DecodeIssue& d) { log.decode_error(d); };
    if (cli.verbose) {
        opt.progress_every = 10'000'000;
        opt.on_progress = [](const ReplayReport& r) {
            std::fprintf(stderr, "progress: %" PRIu64 " frames, %" PRIu64 " applied\n", r.frames,
                         r.applied_messages);
        };
    }
}

// The end of the summary common to both modes: a --strict stop. Returns true if it stopped.
bool print_strict_stop(const ReplayReport& rep) {
    if (!rep.stopped_on_error) return false;
    std::printf("\nSTOPPED (--strict) after frame %" PRIu64 ": %s\n", rep.frames,
                rep.stop_reason.c_str());
    std::fprintf(stderr, "error: --strict: %s\n", rep.stop_reason.c_str());
    return true;
}

std::uint64_t total_messages(const ReplayStats& s) {
    std::uint64_t n = 0;
    for (const auto c : s.messages) n += c;
    return n;
}

std::uint64_t sum_types(const ReplayStats& s, std::initializer_list<char> types) {
    std::uint64_t n = 0;
    for (const char c : types) n += s.messages[static_cast<unsigned char>(c)];
    return n;
}

void count_line(const char* label, std::uint64_t n, const char* note = "") {
    std::printf("  %-34s %15s  %s\n", label, with_commas(n).c_str(), note);
}

double per_second(std::uint64_t n, double secs) {
    return secs > 0 ? static_cast<double>(n) / secs : 0.0;
}

// Wall time of replay() on std::chrono::steady_clock, and rates derived from it. Nothing here
// is estimated: every number is this run's count divided by this run's time.
void print_performance(double secs, const ReplayReport& rep, const char* stock_label,
                       std::uint64_t stock_messages, std::uint64_t modifications) {
    const std::uint64_t decoded = rep.frames - rep.decode_errors;
    std::printf(
        "\nPerformance (measured with std::chrono::steady_clock around the whole replay:\n"
        "gunzip, framing, decoding, filtering and book updates; each rate is a count from\n"
        "this run divided by this run's duration)\n");
    std::printf("  %-34s %15.3f s\n", "replay duration", secs);
    std::printf("  %-34s %15s /s\n", "decoded messages processed",
                with_commas(static_cast<std::uint64_t>(per_second(decoded, secs))).c_str());
    std::printf("  %-34s %15s /s\n", stock_label,
                with_commas(static_cast<std::uint64_t>(per_second(stock_messages, secs))).c_str());
    std::printf("  %-34s %15s /s\n", "order book modifications",
                with_commas(static_cast<std::uint64_t>(per_second(modifications, secs))).c_str());
}

// Notes on how the replay ended, if not at a clean end of file.
void print_stream_notes(const std::string& path, const ReplayReport& rep) {
    if (rep.stopped_at_limit) std::printf("  stopped at --limit\n");
    if (!rep.source_error.empty()) {
        std::printf("  SOURCE ERROR: %s\n", rep.source_error.c_str());
        std::fprintf(stderr, "error: %s: %s\n", path.c_str(), rep.source_error.c_str());
    }
    if (rep.final_status == FrameStatus::TruncatedLength ||
        rep.final_status == FrameStatus::TruncatedPayload) {
        std::printf("  FEED ENDED EARLY: the last frame is cut off\n");
        std::fprintf(stderr, "error: %s ends in the middle of a frame (truncated file?)\n",
                     path.c_str());
    }
}

void print_invariants(const ReplayReport& rep) {
    std::printf("  invariant checks %" PRIu64 ", failures %" PRIu64 "%s%s\n", rep.invariant_checks,
                rep.invariant_failures, rep.first_invariant_error.empty() ? "" : ": ",
                rep.first_invariant_error.c_str());
}

const char* kPhases[] = {"pre-market", "regular hours", "post-market"};
constexpr int kRegular = static_cast<int>(MarketPhase::RegularHours);

// The requested ticker never got a Stock Directory entry. Say why the search ended, so a missing
// symbol is never confused with a file that ended early. Returns the exit code.
int report_unresolved(const std::string& ticker, const SingleStockFilter& replayer,
                      const ReplayReport& rep) {
    const std::size_t known = replayer.directory().size();
    int code = 3;
    if (!rep.source_error.empty() || rep.final_status == FrameStatus::TruncatedLength ||
        rep.final_status == FrameStatus::TruncatedPayload) {
        std::fprintf(stderr,
                     "error: ticker %s could not be resolved: the feed ended early (%s) after "
                     "%" PRIu64 " frames and %zu directory entries\n",
                     ticker.c_str(),
                     rep.source_error.empty() ? "truncated frame" : rep.source_error.c_str(),
                     rep.frames, known);
        code = 2;
    } else if (rep.stopped_at_limit) {
        std::fprintf(stderr,
                     "error: ticker %s was not in the first %" PRIu64
                     " frames (--limit); %zu directory entries seen so far, more may follow\n",
                     ticker.c_str(), rep.frames, known);
    } else if (rep.stopped_early) {
        std::fprintf(stderr,
                     "error: ticker %s had no Stock Directory entry by the market open at %s "
                     "(%zu symbols); stopped there because of --stop-at-open\n",
                     ticker.c_str(), clock_time(replayer.last_timestamp_ns()).c_str(), known);
    } else {
        std::fprintf(stderr,
                     "error: ticker %s is not in this feed: none of its %zu Stock Directory "
                     "entries (whole file read) names it\n",
                     ticker.c_str(), known);
    }
    const auto similar = replayer.directory().suggest(ticker, 10);
    if (!similar.empty()) {
        std::fprintf(stderr, "  symbols starting with \"%.2s\":", ticker.c_str());
        for (const auto& sym : similar) std::fprintf(stderr, " %s", sym.c_str());
        std::fprintf(stderr, "\n");
    }
    return code;
}

// ------------------------------------------------------------------------------------------
// --ticker
// ------------------------------------------------------------------------------------------
int run_single(const Cli& cli, ByteSource& source, const ThreadedSource* threaded) {
    const std::string& ticker = *cli.ticker;
    const std::string& path = cli.path;
    const std::size_t levels = cli.levels;
    ReplayOptions opt = cli.opt;
    ErrorLog log(cli.verbose);
    wire_reporting(cli, opt, log);
    ReplayTiming timing;
    timing.sample_every = cli.sample_every;
    timing.input_threaded = threaded != nullptr;
    if (cli.timing) opt.timing = &timing;

    // The ticker is stored as given (normalised) and resolved to its stock locate when its
    // Stock Directory message arrives; from then on every message is matched by that cached
    // 16-bit locate, never by string.
    SingleStockFilter replayer(ticker);
    replayer.problem_listener = [&log](const BookProblem& p) { log.problem(p); };
    // A ticker is only reported missing once no more directory messages can arrive: at the end
    // of the feed. Directory messages normally all precede the open, but a stock listed during
    // the day gets its entry later, so stopping at the open is opt-in (--stop-at-open).
    if (cli.stop_at_open) {
        opt.stop_if = [&] {
            return !replayer.locate() && replayer.phase() != MarketPhase::PreMarket;
        };
    }

    File csv;
    if (!cli.output_path.empty()) {
        csv.reset(std::fopen(cli.output_path.c_str(), "w"));
        if (!csv) {
            std::fprintf(stderr, "error: cannot write %s\n", cli.output_path.c_str());
            return 1;
        }
        std::fputs(snapshot_csv_header(levels).c_str(), csv.get());
    }
    // A snapshot of the ticker's book now, labelled with time `t` (ITCH time, never the clock).
    auto snapshot_at = [&](std::uint64_t t, bool timed) {
        BookSnapshot snap = capture_snapshot(replayer.book(), levels);
        snap.trading_date = cli.trading_date;
        snap.symbol = ticker;
        snap.stock_locate = replayer.locate().value_or(0);
        snap.timed = timed;
        snap.time_ns = t;
        snap.last_update_ns = replayer.engine().last_update_ns();
        return snap;
    };
    std::vector<BookSnapshot> timed;  // --snapshot-times, kept for the summary
    if (opt.snapshot_every != 0) {
        opt.on_snapshot = [&] {
            write_snapshot_csv(csv.get(), snapshot_at(replayer.engine().last_update_ns(), false),
                               levels);
        };
    }
    opt.snapshot_times_ns = cli.snapshot_times;
    opt.on_snapshot_time = [&](std::uint64_t t) {
        timed.push_back(snapshot_at(t, true));
        if (csv) write_snapshot_csv(csv.get(), timed.back(), levels);
        if (cli.verbose) std::fprintf(stderr, "snapshot at %s\n", clock_time(t).c_str());
    };

    const auto t0 = std::chrono::steady_clock::now();
    const ReplayReport rep = replay(source, replayer, opt);
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    std::printf("ITCH 5.0 replay: %s, ticker %s\n", path.c_str(), ticker.c_str());
    print_stream_notes(path, rep);
    if (!replayer.locate()) return report_unresolved(ticker, replayer, rep);

    const ReplayStats& s = replayer.stats();
    const ob::OrderBook& book = replayer.book();
    const std::uint64_t decoded = rep.frames - rep.decode_errors;
    const std::uint64_t ticker_messages = total_messages(s);

    std::printf("\nReplay statistics\n");
    std::printf("  %-34s %15s\n", "selected ticker", ticker.c_str());
    std::printf("  %-34s %15s\n", "trading date",
                cli.trading_date.empty() ? "unknown" : cli.trading_date.c_str());
    std::printf("  %-34s %15u  (from the feed's Stock Directory)\n", "resolved stock locate",
                *replayer.locate());

    std::printf("\nMessages (each indented line is a part of the line above it)\n");
    count_line("frames read", rep.frames);
    count_line("  decode errors", rep.decode_errors, "(malformed frames, skipped)");
    count_line("  decoded messages", decoded);
    count_line("    market-wide", replayer.market_wide_messages(),
               "(Stock Directory, and locate 0: System Event, ...)");
    count_line("    other stocks, skipped",
               replayer.other_stock_messages() + replayer.pending_discarded(),
               "(unrelated stock messages)");
    count_line("    held, stock never resolved", replayer.pending().held());
    const std::string ticker_label = "    " + ticker + " messages";
    count_line(ticker_label.c_str(), ticker_messages, "(stock-specific: routed to the book)");
    count_line("      order book modifications", s.book_modifications,
               "(A/F/E/C/X/D/U that changed the book)");
    count_line("      no book change", ticker_messages - s.book_modifications,
               "(H, trades, NOII, ..., and rejected messages)");
    const std::uint64_t parts = replayer.market_wide_messages() + replayer.other_stock_messages() +
                                replayer.pending_discarded() + replayer.pending().held() +
                                ticker_messages;
    std::printf("  check: parts add up to decoded messages: %s\n",
                parts == decoded ? "yes" : "NO (counting bug)");

    std::printf("\nOrder book operations (%s messages received -> applied to the book)\n",
                ticker.c_str());
    auto op = [](const char* label, std::uint64_t received, std::uint64_t applied) {
        std::printf("  %-22s %15s -> %-12s\n", label, with_commas(received).c_str(),
                    with_commas(applied).c_str());
    };
    op("adds (A/F)", sum_types(s, {'A', 'F'}), s.added_orders);
    op("executions (E/C)", sum_types(s, {'E', 'C'}), s.executions);
    op("cancellations (X)", sum_types(s, {'X'}), s.partial_cancels);
    op("deletions (D)", sum_types(s, {'D'}), s.deleted_orders);
    op("replacements (U)", sum_types(s, {'U'}), s.replaced_orders);
    std::printf(
        "  shares: added %s, executed %s (E %s, C printable %s, C non-printable %s), "
        "cancelled %s\n",
        with_commas(s.added_shares).c_str(),
        with_commas(s.executed_shares_e + s.executed_shares_c_printable +
                    s.executed_shares_c_non_printable)
            .c_str(),
        with_commas(s.executed_shares_e).c_str(),
        with_commas(s.executed_shares_c_printable).c_str(),
        with_commas(s.executed_shares_c_non_printable).c_str(),
        with_commas(s.cancelled_shares).c_str());
    std::printf("  orders emptied by E/C/X %s; C at a price != resting price %s\n",
                with_commas(s.orders_removed_by_execution_or_cancel).c_str(),
                with_commas(s.c_price_differs).c_str());

    std::printf("\nLive orders\n");
    std::printf("  %-34s %15s  at %s\n", "peak", with_commas(s.peak_orders).c_str(),
                s.peak_orders != 0 ? clock_time(s.peak_orders_ns).c_str() : "-");
    std::printf("  %-34s %15s  at %s\n", "final", with_commas(book.order_count()).c_str(),
                clock_time(replayer.last_timestamp_ns()).c_str());

    std::printf("\nMarket state\n");
    std::printf("  system events         ");
    for (const auto& e : replayer.feed().system_events()) {
        std::printf(" %c@%s", e.code, clock_time(e.timestamp_ns).substr(0, 8).c_str());
    }
    std::printf("\n  trading actions (H) %" PRIu64 ": halts %" PRIu64 ", pauses %" PRIu64
                ", quotation-only %" PRIu64 ", resumes %" PRIu64 ", final state %c\n",
                s.trading_actions, s.halts, s.pauses, s.quotation_only, s.resumes,
                replayer.trading_state() != 0 ? replayer.trading_state() : '-');
    std::printf("  executions while halted/paused %" PRIu64 "\n", s.executions_while_halted);
    std::printf("  held before the directory entry: applied %" PRIu64
                ", other stocks dropped %" PRIu64 ", still held %zu, overflow %" PRIu64 "\n",
                s.applied_from_pending, replayer.pending_discarded(), replayer.pending().held(),
                replayer.pending().overflow());

    std::printf("\nIntegrity (each should be 0)\n");
    count_line("unknown order references", s.unknown_ref);
    count_line("invariant violations", rep.invariant_failures);
    std::printf("  other problems: over-reduction %" PRIu64 ", zero-share reduce %" PRIu64
                ", duplicate add %" PRIu64 ", invalid add %" PRIu64 ", replace ref reused %" PRIu64
                ", symbol mismatch %" PRIu64 "\n",
                s.over_reduction, s.zero_share_reduction, s.duplicate_add_ref, s.invalid_add,
                s.replace_ref_reused, s.symbol_mismatch);
    print_invariants(rep);

    std::printf("\nLocked / crossed book (messages after which bid == ask / bid > ask)\n");
    for (int p = 0; p < 3; ++p) {
        std::printf("  %-14s locked %10" PRIu64 "   crossed %10" PRIu64 "\n", kPhases[p],
                    s.locked[p], s.crossed[p]);
    }
    std::printf("  first locked %s, first crossed %s\n", optional_time(s.first_locked_ns).c_str(),
                optional_time(s.first_crossed_ns).c_str());

    if (!timed.empty() || rep.snapshots_missed != 0) {
        std::printf(
            "\nSnapshots (exchange time from ITCH timestamps; each is the book after every message "
            "stamped at or before its time; top %zu levels)\n",
            levels);
        for (const BookSnapshot& snap : timed) print_snapshot(snap);
        if (rep.snapshots_missed != 0) {
            std::printf("\n  %" PRIu64 " snapshot time(s) not reached (the replay stopped first)\n",
                        rep.snapshots_missed);
        }
    }
    if (csv) std::printf("\nSnapshots written to %s\n", cli.output_path.c_str());

    std::printf("\nBook at %s: %zu orders resting\n",
                clock_time(replayer.last_timestamp_ns()).c_str(), book.order_count());
    print_levels(book.depth(ob::Side::Buy, levels), book.depth(ob::Side::Sell, levels));
    print_performance(secs, rep, (ticker + " messages").c_str(), ticker_messages,
                      s.book_modifications);
    if (cli.timing) {
        if (threaded != nullptr) timing.input_thread_ns = threaded->producer_ns();
        print_timing(stdout, timing);
    }
    log.finish();

    if (print_strict_stop(rep)) return 2;
    const bool clean = rep.decode_errors == 0 && s.problems() == 0 && rep.invariant_failures == 0 &&
                       rep.source_error.empty() && s.crossed[kRegular] == 0 &&
                       replayer.pending().overflow() == 0 &&
                       rep.final_status != FrameStatus::TruncatedLength &&
                       rep.final_status != FrameStatus::TruncatedPayload;
    return clean ? 0 : 2;
}

// ------------------------------------------------------------------------------------------
// --all-symbols
// ------------------------------------------------------------------------------------------
int run_all(const Cli& cli, ByteSource& source, const ThreadedSource* threaded) {
    const std::string& path = cli.path;
    const std::string& summary_path = cli.summary_path;
    const std::size_t top = cli.top;
    ReplayOptions opt = cli.opt;
    ErrorLog log(cli.verbose);
    wire_reporting(cli, opt, log);
    ReplayTiming timing;
    timing.sample_every = cli.sample_every;
    timing.input_threaded = threaded != nullptr;
    if (cli.timing) opt.timing = &timing;
    AllStocksFilter multi;
    multi.problem_listener = [&log](const BookProblem& p) { log.problem(p); };
    const auto t0 = std::chrono::steady_clock::now();
    const ReplayReport rep = replay(source, multi, opt);
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    std::printf("ITCH 5.0 replay: %s, all symbols (one book per stock locate)\n", path.c_str());
    print_stream_notes(path, rep);
    std::printf("  %-34s %15s\n", "trading date",
                cli.trading_date.empty() ? "unknown" : cli.trading_date.c_str());
    std::printf("  %-34s %15zu\n", "symbols (books)", multi.symbol_count());
    std::printf("  held for a locate with no entry yet: %zu still held, %" PRIu64 " overflow\n",
                multi.pending().held(), multi.pending().overflow());
    std::printf("  messages for a locate with no directory entry %" PRIu64
                ", duplicate locate entries %" PRIu64 ", invalid symbols %" PRIu64 "\n",
                multi.unregistered_locate_messages(), multi.duplicate_locate_entries(),
                multi.invalid_directory_symbols());

    ReplayStats sum;
    std::uint64_t books_with_problems = 0, books_crossed_regular = 0, books_left_open = 0;
    std::uint64_t orders_left = 0;
    struct Row {
        const ReplayEngine* book;
        std::uint64_t messages;
    };
    std::vector<Row> rows;
    multi.for_each([&](const ReplayEngine& b) {
        const ReplayStats& s = b.stats();
        for (std::size_t t = 0; t < s.messages.size(); ++t) sum.messages[t] += s.messages[t];
        sum.added_orders += s.added_orders;
        sum.executions += s.executions;
        sum.partial_cancels += s.partial_cancels;
        sum.deleted_orders += s.deleted_orders;
        sum.replaced_orders += s.replaced_orders;
        sum.book_modifications += s.book_modifications;
        sum.unknown_ref += s.unknown_ref;
        sum.over_reduction += s.over_reduction;
        sum.zero_share_reduction += s.zero_share_reduction;
        sum.duplicate_add_ref += s.duplicate_add_ref;
        sum.invalid_add += s.invalid_add;
        sum.replace_ref_reused += s.replace_ref_reused;
        sum.symbol_mismatch += s.symbol_mismatch;
        for (int p = 0; p < 3; ++p) {
            sum.locked[p] += s.locked[p];
            sum.crossed[p] += s.crossed[p];
        }
        if (s.problems() != 0) ++books_with_problems;
        if (s.crossed[kRegular] != 0) ++books_crossed_regular;
        if (b.book().order_count() != 0) ++books_left_open;
        orders_left += b.book().order_count();
        rows.push_back({&b, total_messages(s)});
    });

    const std::uint64_t decoded = rep.frames - rep.decode_errors;
    const std::uint64_t stock_messages = total_messages(sum);
    std::printf("\nMessages (each indented line is a part of the line above it)\n");
    count_line("frames read", rep.frames);
    count_line("  decode errors", rep.decode_errors, "(malformed frames, skipped)");
    count_line("  decoded messages", decoded);
    count_line("    market-wide", multi.market_wide_messages(),
               "(Stock Directory, and locate 0: System Event, ...)");
    count_line("    held, stock never resolved", multi.pending().held());
    count_line("    stock messages", stock_messages, "(routed to their stock's book)");
    count_line("      order book modifications", sum.book_modifications,
               "(A/F/E/C/X/D/U that changed a book)");
    count_line("      no book change", stock_messages - sum.book_modifications,
               "(H, trades, NOII, ..., and rejected messages)");
    std::printf("  check: parts add up to decoded messages: %s\n",
                multi.market_wide_messages() + multi.pending().held() + stock_messages == decoded
                    ? "yes"
                    : "NO (counting bug)");

    std::printf("\nOrder book operations, all books (messages received -> applied)\n");
    auto op = [](const char* label, std::uint64_t received, std::uint64_t applied) {
        std::printf("  %-22s %15s -> %-12s\n", label, with_commas(received).c_str(),
                    with_commas(applied).c_str());
    };
    op("adds (A/F)", sum_types(sum, {'A', 'F'}), sum.added_orders);
    op("executions (E/C)", sum_types(sum, {'E', 'C'}), sum.executions);
    op("cancellations (X)", sum_types(sum, {'X'}), sum.partial_cancels);
    op("deletions (D)", sum_types(sum, {'D'}), sum.deleted_orders);
    op("replacements (U)", sum_types(sum, {'U'}), sum.replaced_orders);

    std::printf("\nLive orders, all books\n");
    std::printf(
        "  %-34s %15s  at %s\n", "peak", with_commas(multi.peak_live_orders()).c_str(),
        multi.peak_live_orders() != 0 ? clock_time(multi.peak_live_orders_ns()).c_str() : "-");
    std::printf("  %-34s %15s  at %s, in %s books\n", "final", with_commas(orders_left).c_str(),
                clock_time(multi.last_timestamp_ns()).c_str(),
                with_commas(books_left_open).c_str());

    std::printf("\nIntegrity, all books (each should be 0)\n");
    count_line("unknown order references", sum.unknown_ref);
    count_line("invariant violations", rep.invariant_failures);
    std::printf("\nProblems, all books (each should be 0)\n");
    std::printf("  unknown ref %" PRIu64 ", over-reduction %" PRIu64 ", zero-share reduce %" PRIu64
                ", duplicate add %" PRIu64 ", invalid add %" PRIu64 ", replace ref reused %" PRIu64
                ", symbol mismatch %" PRIu64 "\n",
                sum.unknown_ref, sum.over_reduction, sum.zero_share_reduction,
                sum.duplicate_add_ref, sum.invalid_add, sum.replace_ref_reused,
                sum.symbol_mismatch);
    std::printf("  books with any problem %" PRIu64 "\n", books_with_problems);
    print_invariants(rep);
    std::printf(
        "\nLocked / crossed (message count summed over books; books crossed in regular "
        "hours: %" PRIu64 ")\n",
        books_crossed_regular);
    for (int p = 0; p < 3; ++p) {
        std::printf("  %-14s locked %12" PRIu64 "   crossed %12" PRIu64 "\n", kPhases[p],
                    sum.locked[p], sum.crossed[p]);
    }

    std::sort(rows.begin(), rows.end(),
              [](const Row& a, const Row& b) { return a.messages > b.messages; });
    std::printf("\nBusiest %zu symbols\n  %-8s %6s %12s %10s %10s\n", std::min(top, rows.size()),
                "symbol", "locate", "messages", "problems", "resting");
    for (std::size_t i = 0; i < std::min(top, rows.size()); ++i) {
        const ReplayEngine& b = *rows[i].book;
        std::printf("  %-8s %6u %12" PRIu64 " %10" PRIu64 " %10zu\n", b.symbol().c_str(),
                    b.locate(), rows[i].messages, b.stats().problems(), b.book().order_count());
    }

    if (!summary_path.empty()) {
        File out(std::fopen(summary_path.c_str(), "w"));
        if (!out) {
            std::fprintf(stderr, "error: cannot write %s\n", summary_path.c_str());
            return 1;
        }
        std::fprintf(out.get(),
                     "symbol,locate,messages,adds,unknown_ref,over_reduction,duplicate_add,"
                     "locked_regular,crossed_regular,resting_orders,best_bid,best_ask\n");
        multi.for_each([&](const ReplayEngine& b) {
            const ReplayStats& s = b.stats();
            const auto bid = b.book().best_bid();
            const auto ask = b.book().best_ask();
            std::fprintf(out.get(),
                         "%s,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                         ",%" PRIu64 ",%" PRIu64 ",%zu,%s,%s\n",
                         b.symbol().c_str(), b.locate(), total_messages(s), s.added_orders,
                         s.unknown_ref, s.over_reduction, s.duplicate_add_ref, s.locked[kRegular],
                         s.crossed[kRegular], b.book().order_count(),
                         bid ? std::to_string(*bid).c_str() : "",
                         ask ? std::to_string(*ask).c_str() : "");
        });
        std::printf("\nPer-symbol summary written to %s\n", summary_path.c_str());
    }

    print_performance(secs, rep, "stock messages", stock_messages, sum.book_modifications);
    if (cli.timing) {
        if (threaded != nullptr) timing.input_thread_ns = threaded->producer_ns();
        print_timing(stdout, timing);
    }
    log.finish();
    if (print_strict_stop(rep)) return 2;
    const bool clean = rep.decode_errors == 0 && books_with_problems == 0 &&
                       rep.invariant_failures == 0 && rep.source_error.empty() &&
                       books_crossed_regular == 0 && multi.pending().overflow() == 0 &&
                       rep.final_status != FrameStatus::TruncatedLength &&
                       rep.final_status != FrameStatus::TruncatedPayload;
    return clean ? 0 : 2;
}

// Parses a whole non-negative decimal number; nullopt for anything else.
std::optional<std::uint64_t> parse_count(const char* text) {
    if (text == nullptr || *text < '0' || *text > '9') return std::nullopt;
    char* end = nullptr;
    errno = 0;
    const unsigned long long v = std::strtoull(text, &end, 10);
    if (errno != 0 || *end != '\0') return std::nullopt;
    return v;
}

// "09:30,12:00,16:00" -> sorted, unique ns-since-midnight values; nullopt on any bad entry.
std::optional<std::vector<std::uint64_t>> parse_times(const std::string& list) {
    std::vector<std::uint64_t> out;
    std::size_t pos = 0;
    while (true) {
        const std::size_t comma = list.find(',', pos);
        std::string item = list.substr(pos, comma == std::string::npos ? comma : comma - pos);
        while (!item.empty() && item.front() == ' ') item.erase(item.begin());
        while (!item.empty() && item.back() == ' ') item.pop_back();
        const auto t = parse_time_of_day(item);
        if (!t) {
            std::fprintf(stderr,
                         "error: \"%s\" is not a time of day (HH:MM[:SS[.fraction]], or 4:00 PM)\n",
                         item.c_str());
            return std::nullopt;
        }
        out.push_back(*t);
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// Fills `cli` from argv. Returns an exit code to stop with (0 after --help), or nullopt to run.
std::optional<int> parse_args(int argc, char** argv, Cli& cli) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            usage(stdout, argv[0]);
            return 0;
        }
    }
    if (argc < 2 || argv[1][0] == '-') {
        std::fprintf(stderr, "error: the first argument must be the ITCH file\n");
        usage(stderr, argv[0]);
        return 1;
    }
    cli.path = argv[1];
    std::optional<std::string> ticker_arg;
    bool sample_every_given = false;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        const char* value = i + 1 < argc ? argv[i + 1] : nullptr;
        // Options that take a value.
        auto count = [&](std::uint64_t& dst, bool positive) {
            const auto v = parse_count(value);
            if (!v || (positive && *v == 0)) {
                std::fprintf(stderr, "error: %s needs a %s number\n", arg.c_str(),
                             positive ? "positive" : "whole");
                return false;
            }
            dst = *v;
            ++i;
            return true;
        };
        auto text = [&](std::string& dst) {
            if (value == nullptr) {
                std::fprintf(stderr, "error: %s needs a value\n", arg.c_str());
                return false;
            }
            dst = value;
            ++i;
            return true;
        };
        bool ok = true;
        std::uint64_t n = 0;
        std::string str;
        if (arg == "--ticker") {
            ok = text(str);
            ticker_arg = str;
        } else if (arg == "--all-symbols") {
            cli.all_symbols = true;
        } else if (arg == "--stop-at-open") {
            cli.stop_at_open = true;
        } else if (arg == "--strict") {
            cli.strict = true;
        } else if (arg == "--verbose" || arg == "-v") {
            cli.verbose = true;
        } else if (arg == "--limit") {
            ok = count(cli.opt.max_frames, true);
        } else if (arg == "--check-every") {
            ok = count(cli.opt.check_every, false);
        } else if (arg == "--snapshot-every") {
            ok = count(cli.opt.snapshot_every, true);
        } else if (arg == "--snapshot-times") {
            ok = text(str);
            if (ok) {
                auto times = parse_times(str);
                ok = times.has_value();
                if (ok) cli.snapshot_times = std::move(*times);
            }
        } else if (arg == "--date") {
            ok = text(str);
            if (ok) {
                const auto date = parse_trading_date(str);
                if (!date)
                    std::fprintf(stderr, "error: --date needs YYYY-MM-DD, got \"%s\"\n",
                                 str.c_str());
                ok = date.has_value();
                if (ok) cli.trading_date = *date;
            }
        } else if (arg == "--output" || arg == "--snapshot-csv") {
            ok = text(cli.output_path);
        } else if (arg == "--depth") {
            ok = count(n, true);
            cli.levels = static_cast<std::size_t>(n);
        } else if (arg == "--summary-csv") {
            ok = text(cli.summary_path);
        } else if (arg == "--validate-all") {
            cli.opt.validate_all = true;
        } else if (arg == "--reader-thread") {
            cli.reader_thread = true;
        } else if (arg == "--timing") {
            cli.timing = true;
        } else if (arg == "--sample-every") {
            ok = count(cli.sample_every, true);
            sample_every_given = true;
        } else if (arg == "--top") {
            ok = count(n, false);
            cli.top = static_cast<std::size_t>(n);
        } else {
            std::fprintf(stderr, "error: unknown option %s\n", arg.c_str());
            ok = false;
        }
        if (!ok) {
            std::fprintf(stderr, "run %s --help for the options\n", argv[0]);
            return 1;
        }
    }

    auto fail = [&](const char* message) {
        std::fprintf(stderr, "error: %s\n", message);
        return 1;
    };
    if (cli.all_symbols == ticker_arg.has_value()) {
        return fail("give exactly one of --ticker SYMBOL or --all-symbols");
    }
    if (cli.all_symbols &&
        (!cli.snapshot_times.empty() || cli.opt.snapshot_every != 0 || !cli.output_path.empty())) {
        return fail("snapshots (--snapshot-times, --snapshot-every, --output) need --ticker");
    }
    if (sample_every_given && !cli.timing) return fail("--sample-every needs --timing");
    if (cli.opt.snapshot_every != 0 && cli.output_path.empty()) {
        return fail("--snapshot-every needs --output FILE");
    }
    if (!cli.output_path.empty() && cli.snapshot_times.empty() && cli.opt.snapshot_every == 0) {
        return fail("--output writes snapshots: add --snapshot-times or --snapshot-every");
    }
    if (cli.trading_date.empty()) {
        // ITCH messages carry no date: take it from Nasdaq's MMDDYYYY file name.
        cli.trading_date = trading_date_from_path(cli.path).value_or("");
        const bool snapshots = !cli.snapshot_times.empty() || cli.opt.snapshot_every != 0;
        if (cli.trading_date.empty() && snapshots) {
            std::fprintf(stderr,
                         "warning: no trading date in the file name (MMDDYYYY...); snapshots "
                         "will have an empty date (pass --date YYYY-MM-DD)\n");
        }
    }
    if (ticker_arg) {
        cli.ticker = normalize_ticker(*ticker_arg);
        if (!cli.ticker) {
            std::fprintf(stderr,
                         "error: \"%s\" is not a valid ITCH symbol (1 to 8 printable ASCII "
                         "characters)\n",
                         ticker_arg->c_str());
            return 1;
        }
    }
    return std::nullopt;
}

}  // namespace

int main(int argc, char** argv) {
    Cli cli;
    if (const auto code = parse_args(argc, argv, cli)) return *code;

    // Streams the file, so memory use does not depend on its size. A .gz file is inflated in
    // chunks as the replay reads; an already decompressed file (detected by its first bytes, not
    // its name) is read directly.
    std::string open_error;
    const std::unique_ptr<ByteSource> input_file = open_itch_file(cli.path, open_error);
    if (!input_file) {
        std::fprintf(stderr, "error: %s\n", open_error.c_str());
        return 1;
    }
    ByteSource& source = *input_file;
    // --reader-thread: gunzip runs on a second thread and hands over 1 MiB chunks; the bytes,
    // and so every result, are the same.
    std::optional<ThreadedSource> threaded;
    if (cli.reader_thread) threaded.emplace(source);
    ByteSource& input = threaded ? static_cast<ByteSource&>(*threaded) : source;
    const ThreadedSource* t = threaded ? &*threaded : nullptr;
    return cli.all_symbols ? run_all(cli, input, t) : run_single(cli, input, t);
}
