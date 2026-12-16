#pragma once

// Rebuilds order books from an ITCH 5.0 stream (stage 2): one ticker (Replayer) or every stock,
// each in its own book (MultiReplayer).
//
// Each order-level message is applied to an ob::OrderBook in feed order:
//
//   ITCH  meaning                     OrderBook operation
//   R     Stock Directory             register symbol -> stock locate (selects the ticker)
//   A/F   Add Order (F: with MPID)    add_resting: passive insert at the back of its level
//   E     Order Executed              reduce: execution at the order's resting price
//   C     Order Executed With Price   reduce: execution at a different price (kept separately)
//   X     Order Cancel                reduce: partial cancel
//   D     Order Delete                cancel: remove the whole remaining order
//   U     Order Replace               replace: re-key the original to the new ref with the new
//                                     price and shares on the original's side; it joins the
//                                     back of its level (new time priority)
//
// The ITCH order reference number is the book's OrderId. Prices stay integer: one book tick is
// one unit of ITCH Price(4), i.e. $0.0001. Nothing here matches orders: ITCH reports events that
// already happened at the exchange, so replay never generates trades of its own.
//
// Problems (unknown references, over-executions, duplicate adds, a locked or crossed book) are
// counted, never fatal, so a whole day can be audited in one pass.

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "orderbook/itch.hpp"
#include "orderbook/itch_stats.hpp"
#include "orderbook/itch_stream.hpp"
#include "orderbook/order_book.hpp"
#include "orderbook/symbol_directory.hpp"

namespace ob::itch {

// ITCH Price(4) to book ticks. 1 tick = $0.0001, so the value is unchanged; this only widens it.
constexpr Price to_ticks(std::uint32_t price4) {
    return static_cast<Price>(price4);
}

// One execution of a resting order (E or C).
struct Execution {
    std::uint64_t timestamp_ns = 0;
    std::uint16_t stock_locate = 0;
    std::uint64_t order_ref = 0;
    std::uint64_t match_number = 0;
    Side side = Side::Buy;      // side of the resting order
    Price resting_price = 0;    // the order's display price in the book
    Price execution_price = 0;  // E: same as resting_price. C: the price the message carries.
    Quantity shares = 0;
    bool with_price = false;  // true for C
    bool printable = true;    // C only: false means the shares print later in a cross
};

// Market phase from System Event messages ('Q' start of market hours, 'M' end of market hours).
enum class MarketPhase : std::uint8_t { PreMarket, RegularHours, PostMarket };

struct ReplayStats {
    // This stock's messages, by type byte (whether or not they changed the book).
    TypeCounts messages{};

    std::uint64_t added_orders = 0;
    std::uint64_t added_shares = 0;
    std::uint64_t executed_shares_e = 0;
    std::uint64_t executed_shares_c_printable = 0;
    std::uint64_t executed_shares_c_non_printable = 0;
    std::uint64_t c_price_differs = 0;   // C whose execution price != the resting price
    std::uint64_t cancelled_shares = 0;  // X
    std::uint64_t deleted_orders = 0;    // D
    std::uint64_t replaced_orders = 0;   // U
    std::uint64_t orders_removed_by_execution_or_cancel = 0;  // E/C/X that emptied an order

    // Problems. Each should be 0 on a clean, complete file.
    std::uint64_t unknown_ref = 0;     // E/C/X/D/U for a ref that is not resting
    std::uint64_t over_reduction = 0;  // E/C/X for more shares than remain (book unchanged)
    std::uint64_t zero_share_reduction = 0;
    std::uint64_t duplicate_add_ref = 0;   // A/F for a ref already resting
    std::uint64_t invalid_add = 0;         // A/F/U with price 0 or zero shares
    std::uint64_t replace_ref_reused = 0;  // U whose new ref is already resting
    std::uint64_t symbol_mismatch = 0;     // A/F/H whose Stock field disagrees with the directory

    // Stock Trading Action ('H'): messages and entries into each state.
    std::uint64_t trading_actions = 0;
    std::uint64_t halts = 0;           // entries into 'H' (halted)
    std::uint64_t pauses = 0;          // entries into 'P' (paused)
    std::uint64_t quotation_only = 0;  // entries into 'Q' (quotation only, e.g. before a cross)
    std::uint64_t resumes = 0;         // entries into 'T' (trading) after another state
    std::uint64_t executions_while_halted = 0;  // E/C while 'H' or 'P': should not happen

    // Applied late: messages for this stock that arrived before its Stock Directory entry,
    // held and replayed in their original order once the entry arrived.
    std::uint64_t applied_from_pending = 0;

    // Book state after each applied message. Locked: best bid == best ask. Crossed: bid > ask.
    std::uint64_t locked[3] = {0, 0, 0};  // indexed by MarketPhase
    std::uint64_t crossed[3] = {0, 0, 0};
    std::optional<std::uint64_t> first_crossed_ns;
    std::optional<std::uint64_t> first_locked_ns;

    std::uint64_t problems() const {
        return unknown_ref + over_reduction + zero_share_reduction + duplicate_add_ref +
               invalid_add + replace_ref_reused + symbol_mismatch;
    }
};

// Normalises a ticker given by a user (e.g. on the command line) to the form normalize_symbol()
// produces from an ITCH Stock field: surrounding spaces removed, letters upper-cased. Returns
// nullopt if the result is empty, longer than the 8-character ITCH field, or contains a space or
// a character that is not printable ASCII.
std::optional<std::string> normalize_ticker(std::string_view input);

// The order book of one stock and the counters of what was applied to it. It applies messages
// it is given; choosing which messages belong to the stock is the caller's job (by stock
// locate, see Replayer and MultiReplayer).
class SymbolBook {
  public:
    SymbolBook(std::string symbol, std::uint16_t locate)
        : symbol_(std::move(symbol)), locate_(locate) {}

    // Applies one message of this stock: A/F/E/C/X/D/U change the book, H updates the stock's
    // trading state, anything else (trades, NOII, ...) is only counted. `phase` labels
    // locked/crossed counts. `listener` (may be null) is called for every E and C that executed
    // shares.
    void apply(const Message& msg, MarketPhase phase,
               const std::function<void(const Execution&)>* listener);

    const OrderBook& book() const { return book_; }
    const ReplayStats& stats() const { return stats_; }
    const std::string& symbol() const { return symbol_; }
    std::uint16_t locate() const { return locate_; }
    void set_locate(std::uint16_t locate) { locate_ = locate; }
    // Latest Stock Trading Action state: 'T' trading, 'H' halted, 'P' paused, 'Q' quotation
    // only; 0 before the first H message.
    char trading_state() const { return trading_state_; }
    void count_pending_applied() { ++stats_.applied_from_pending; }

  private:
    void on_trading_action(const StockTradingAction& t);
    void on_add(const AddOrder& a);
    void on_execution(const Header& h, std::uint64_t ref, Quantity shares, std::uint64_t match,
                      bool with_price, bool printable, std::uint32_t price4,
                      const std::function<void(const Execution&)>* listener);
    void on_cancel(const OrderCancel& x);
    void on_delete(const OrderDelete& d);
    void on_replace(const OrderReplace& u);
    // Applies a reduce and records its problems. Returns true if shares were removed.
    bool reduce(std::uint64_t ref, Quantity shares);
    void check_top_of_book(std::uint64_t ts, MarketPhase phase);

    std::string symbol_;
    std::uint16_t locate_;
    OrderBook book_;
    ReplayStats stats_;
    char trading_state_ = 0;
};

// Stock messages whose stock locate has no Stock Directory entry yet. They cannot be routed, but
// dropping them would lose history (an add dropped now makes every later execute of it an
// "unknown ref"). So they are held, per locate and in arrival order, and handed back when the
// locate's entry arrives. Capacity is bounded; what does not fit is counted, never hidden.
class PendingMessages {
  public:
    struct Item {
        Message msg;
        MarketPhase phase;  // market phase when the message arrived (for locked/crossed labels)
    };

    explicit PendingMessages(std::size_t capacity) : capacity_(capacity) {}

    // Holds `msg`. False (and counted as overflow) if the buffer is full.
    bool hold(std::uint16_t locate, const Message& msg, MarketPhase phase);
    // Removes and returns the messages held for `locate`, oldest first.
    std::vector<Item> release(std::uint16_t locate);
    // Drops everything still held; returns how many messages that was.
    std::uint64_t discard_all();
    void reset();

    std::size_t held() const { return held_; }
    std::uint64_t overflow() const { return overflow_; }
    std::size_t capacity() const { return capacity_; }

  private:
    std::unordered_map<std::uint16_t, std::vector<Item>> by_locate_;
    std::size_t capacity_;
    std::size_t held_ = 0;
    std::uint64_t overflow_ = 0;
};

// One System Event ('S'), kept in feed order: 'O' start of messages, 'S' start of system hours,
// 'Q' start of market hours, 'M' end of market hours, 'E' end of system hours, 'C' end of
// messages.
struct SystemEventRecord {
    char code;
    std::uint64_t timestamp_ns;
};

// Feed-wide state every replayer tracks: the Stock Directory (symbol <-> locate), the market
// phase from System Events and the latest timestamp.
class FeedState {
  public:
    // Handles market-wide messages. For a Stock Directory message, registers it and returns it
    // only if it was newly Added (a stock the caller has not seen); nullptr otherwise. Rejected
    // and repeated entries are counted by result, never routed.
    const StockDirectory* observe(const Message& msg);

    // Forgets the directory, phase, events and counters: a new trading day starts from nothing.
    void reset();

    // Every System Event of the day so far, in feed order. They carry stock locate 0 and are
    // processed whatever stock is being replayed.
    const std::vector<SystemEventRecord>& system_events() const { return system_events_; }

    const SymbolDirectory& directory() const { return directory_; }
    MarketPhase phase() const { return phase_; }
    std::uint64_t last_timestamp_ns() const { return last_ts_; }
    bool market_opened() const { return phase_ != MarketPhase::PreMarket; }
    // Stock Directory messages by registration result.
    std::uint64_t directory_results(SymbolDirectory::RegisterResult r) const {
        return results_[static_cast<std::size_t>(r)];
    }
    // Entries not registered because the symbol or locate was invalid.
    std::uint64_t invalid_symbols() const;

  private:
    SymbolDirectory directory_;
    MarketPhase phase_ = MarketPhase::PreMarket;
    std::uint64_t last_ts_ = 0;
    std::array<std::uint64_t, 6> results_{};  // indexed by RegisterResult
    std::vector<SystemEventRecord> system_events_;
};

// Default bound for PendingMessages (messages, about 100 bytes each).
constexpr std::size_t kDefaultPendingCapacity = 1'000'000;

// What replay() drives.
class ReplaySink {
  public:
    virtual ~ReplaySink() = default;
    // Feeds the next decoded message. Returns true if it was applied to (or counted by) a book.
    virtual bool on_message(const Message& msg) = 0;
    // Runs OrderBook::check_invariants on every book. False and the first error on failure.
    virtual bool check_invariants(std::string* error) const = 0;
    // Back to the freshly constructed state (empty directory and books). replay() calls it first,
    // because stock locates are only valid for the trading day that assigned them.
    virtual void reset() = 0;
};

// Replays ONE ticker. The ticker is stored at construction and resolved to its stock locate when
// its Stock Directory ('R') message arrives (never hard-coded); the locate is then cached, so
// each later message is routed by one 16-bit compare, with no string lookup. Only messages
// with that locate touch the book; messages before the ticker's directory entry, and all other
// stocks, are skipped. A ticker can be resolved at any point in the feed (an intraday listing).
class Replayer final : public ReplaySink {
  public:
    // `ticker` must already be normalised (see normalize_ticker).
    explicit Replayer(std::string ticker, std::size_t pending_capacity = kDefaultPendingCapacity);

    bool on_message(const Message& msg) override;
    bool check_invariants(std::string* error) const override;
    void reset() override;

    // Called for every E and C that executed shares of a resting order.
    std::function<void(const Execution&)> execution_listener;

    const OrderBook& book() const { return book_.book(); }
    const ReplayStats& stats() const { return book_.stats(); }
    const SymbolDirectory& directory() const { return feed_.directory(); }
    const FeedState& feed() const { return feed_; }
    const std::string& ticker() const { return book_.symbol(); }
    // The ticker's stock locate, once its Stock Directory message has been seen.
    std::optional<std::uint16_t> locate() const { return locate_; }
    MarketPhase phase() const { return feed_.phase(); }
    std::uint64_t last_timestamp_ns() const { return feed_.last_timestamp_ns(); }
    std::uint64_t invalid_directory_symbols() const { return feed_.invalid_symbols(); }
    // Messages for other stocks that were skipped.
    std::uint64_t other_stock_messages() const { return other_stock_messages_; }
    // Before-resolution buffer: messages held for locates with no directory entry yet.
    const PendingMessages& pending() const { return pending_; }
    // Held messages that turned out to belong to other stocks (dropped at resolution).
    std::uint64_t pending_discarded() const { return pending_discarded_; }
    // Latest trading state of the ticker (see SymbolBook::trading_state).
    char trading_state() const { return book_.trading_state(); }

  private:
    FeedState feed_;
    SymbolBook book_;
    std::optional<std::uint16_t> locate_;
    PendingMessages pending_;
    std::uint64_t other_stock_messages_ = 0;
    std::uint64_t pending_discarded_ = 0;
};

// Replays EVERY stock, each into its own independent book, keyed by stock locate. A book is
// created when the stock's Stock Directory message arrives; dispatch is a direct array index
// (locate is 16-bit), so there is no per-message hash or symbol lookup.
class MultiReplayer final : public ReplaySink {
  public:
    explicit MultiReplayer(std::size_t pending_capacity = kDefaultPendingCapacity);

    bool on_message(const Message& msg) override;
    bool check_invariants(std::string* error) const override;
    void reset() override;

    std::function<void(const Execution&)> execution_listener;

    // The book for a symbol / locate, or nullptr if the stock is not in the directory.
    const SymbolBook* find(std::string_view symbol) const;
    const SymbolBook* find(std::uint16_t locate) const { return books_[locate].get(); }

    // Calls f(const SymbolBook&) for every stock, in locate order.
    template <typename F>
    void for_each(F&& f) const {
        for (const auto& b : books_) {
            if (b) f(*b);
        }
    }

    std::size_t symbol_count() const { return symbol_count_; }
    const SymbolDirectory& directory() const { return feed_.directory(); }
    const FeedState& feed() const { return feed_; }
    MarketPhase phase() const { return feed_.phase(); }
    std::uint64_t last_timestamp_ns() const { return feed_.last_timestamp_ns(); }
    // Stock messages whose locate had no Stock Directory entry when they arrived. They are held
    // (see pending()) and applied if the entry arrives later.
    std::uint64_t unregistered_locate_messages() const { return unregistered_; }
    const PendingMessages& pending() const { return pending_; }
    // Directory entries rejected because their symbol or locate was already mapped elsewhere.
    std::uint64_t duplicate_locate_entries() const {
        return feed_.directory_results(SymbolDirectory::RegisterResult::SymbolConflict) +
               feed_.directory_results(SymbolDirectory::RegisterResult::LocateConflict);
    }
    std::uint64_t invalid_directory_symbols() const { return feed_.invalid_symbols(); }

  private:
    FeedState feed_;
    std::vector<std::unique_ptr<SymbolBook>> books_;  // indexed by stock locate, 65536 slots
    std::size_t symbol_count_ = 0;
    std::uint64_t unregistered_ = 0;
    PendingMessages pending_;
};

struct ReplayOptions {
    std::uint64_t max_frames = 0;   // stop after this many frames; 0 = read everything
    std::uint64_t check_every = 0;  // run OrderBook::check_invariants every N applied messages
                                    // (and once at the end); 0 = only at the end
    // Called after every `snapshot_every` applied messages (0 = never).
    std::uint64_t snapshot_every = 0;
    std::function<void()> on_snapshot;
    // Checked after every frame; replay stops early (stopped_early) when it returns true.
    std::function<bool()> stop_if;
};

struct ReplayReport {
    std::uint64_t frames = 0;
    std::uint64_t decode_errors = 0;  // truncated + malformed + unsupported frames (skipped)
    FrameStatus final_status = FrameStatus::EndOfStream;
    std::string source_error;
    bool stopped_at_limit = false;
    bool stopped_early = false;  // ReplayOptions::stop_if returned true

    std::uint64_t applied_messages = 0;
    std::uint64_t invariant_checks = 0;
    std::uint64_t invariant_failures = 0;
    std::string first_invariant_error;
};

// Reads `source` in order and feeds every decoded message to `sink`.
ReplayReport replay(ByteSource& source, ReplaySink& sink, const ReplayOptions& options);

}  // namespace ob::itch
