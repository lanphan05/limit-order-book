#pragma once

// Stock Filter: decides which decoded messages reach which ReplayEngine.
//
//   NASDAQ ITCH file -> Streaming Reader -> ITCH Parser -> Symbol Directory / **Stock Filter**
//                    -> Replay Engine -> OrderBook
//
// Market-wide messages (System Event 'S', Stock Directory 'R') are handled first, for every
// stock (FeedState). Stock-specific messages are routed by their 16-bit stock locate:
// SingleStockFilter keeps one ticker, AllStocksFilter gives every stock its own engine. A
// message whose locate has no directory entry yet is held (PendingMessages) rather than lost.

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "orderbook/itch.hpp"
#include "orderbook/replay_engine.hpp"
#include "orderbook/symbol_directory.hpp"

namespace ob::itch {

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

// Feed-wide state every filter tracks: the Stock Directory (symbol <-> locate), the market
// phase from System Events and the latest timestamp.
class FeedState {
  public:
    // A day has six System Events; room for them up front keeps the end of the day (the last
    // three arrive after 16:00) free of allocation.
    FeedState() { system_events_.reserve(16); }

    // Handles market-wide messages. For a Stock Directory message, registers it and returns it
    // only if it was newly Added (a stock the caller has not seen); nullptr otherwise. Rejected
    // and repeated entries are counted by result, never routed.
    const StockDirectory* observe(const Message& msg);
    // What observe() records for a message it has no other use for: its timestamp.
    void note_timestamp(std::uint64_t ts) { last_ts_ = ts; }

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
class StockFilter {
  public:
    virtual ~StockFilter() = default;
    // Feeds the next decoded message. Returns true if it was applied to (or counted by) a book.
    virtual bool on_message(const Message& msg) = 0;
    // Runs OrderBook::check_invariants on every book. False and the first error on failure.
    virtual bool check_invariants(std::string* error) const = 0;
    // Back to the freshly constructed state (empty directory and books). replay() calls it first,
    // because stock locates are only valid for the trading day that assigned them.
    virtual void reset() = 0;
    // Replay problems so far, over all books (see ReplayStats::problems).
    virtual std::uint64_t problem_count() const = 0;
    // Header-first filtering (Stage 3): called with a frame's type, stock locate and timestamp
    // before its fields are decoded. Returns true if the filter certainly has no use for the
    // message and has counted it exactly as on_message would have; replay() then skips the
    // field decode. The default keeps every message.
    virtual bool try_skip(char /*type*/, std::uint16_t /*locate*/, std::uint64_t /*ts*/) {
        return false;
    }
};

// Replays ONE ticker. The ticker is stored at construction and resolved to its stock locate when
// its Stock Directory ('R') message arrives (never hard-coded); the locate is then cached, so
// each later message is routed by one 16-bit compare, with no string lookup. Only messages
// with that locate touch the book; messages before the ticker's directory entry, and all other
// stocks, are skipped. A ticker can be resolved at any point in the feed (an intraday listing).
class SingleStockFilter final : public StockFilter {
  public:
    // `ticker` must already be normalised (see normalize_ticker).
    explicit SingleStockFilter(std::string ticker,
                               std::size_t pending_capacity = kDefaultPendingCapacity);

    bool on_message(const Message& msg) override;
    bool check_invariants(std::string* error) const override;
    void reset() override;
    // Once the ticker's locate is known, a stock message with another locate is only counted
    // (other_stock_messages), so it can be skipped. System Event and Stock Directory messages,
    // locate 0, and everything before the ticker resolves still go through on_message.
    bool try_skip(char type, std::uint16_t locate, std::uint64_t ts) override {
        if (!locate_ || locate == *locate_ || locate == 0 || type == 'S' || type == 'R') {
            return false;
        }
        feed_.note_timestamp(ts);
        ++other_stock_messages_;
        return true;
    }

    // Called for every E and C that executed shares of a resting order.
    std::function<void(const Execution&)> execution_listener;
    // Called for every message counted as a replay problem.
    std::function<void(const BookProblem&)> problem_listener;
    std::uint64_t problem_count() const override { return book_.stats().problems(); }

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
    // Market-wide messages: Stock Directory ('R') and every message with stock locate 0
    // (System Event, MWCB, IPO ...). Processed by the feed state, never by a book.
    std::uint64_t market_wide_messages() const { return market_wide_; }
    // Before-resolution buffer: messages held for locates with no directory entry yet.
    const PendingMessages& pending() const { return pending_; }
    // Held messages that turned out to belong to other stocks (dropped at resolution).
    std::uint64_t pending_discarded() const { return pending_discarded_; }
    // Latest trading state of the ticker (see ReplayEngine::trading_state).
    char trading_state() const { return book_.trading_state(); }
    // The ticker's engine (symbol, locate, last update time, book and stats).
    const ReplayEngine& engine() const { return book_; }

  private:
    FeedState feed_;
    ReplayEngine book_;
    std::optional<std::uint16_t> locate_;
    PendingMessages pending_;
    std::uint64_t other_stock_messages_ = 0;
    std::uint64_t pending_discarded_ = 0;
    std::uint64_t market_wide_ = 0;
};

// Replays EVERY stock, each into its own independent book, keyed by stock locate. A book is
// created when the stock's Stock Directory message arrives; dispatch is a direct array index
// (locate is 16-bit), so there is no per-message hash or symbol lookup.
class AllStocksFilter final : public StockFilter {
  public:
    explicit AllStocksFilter(std::size_t pending_capacity = kDefaultPendingCapacity);

    bool on_message(const Message& msg) override;
    bool check_invariants(std::string* error) const override;
    void reset() override;

    std::function<void(const Execution&)> execution_listener;
    std::function<void(const BookProblem&)> problem_listener;
    std::uint64_t problem_count() const override { return problems_; }

    // The book for a symbol / locate, or nullptr if the stock is not in the directory.
    const ReplayEngine* find(std::string_view symbol) const;
    const ReplayEngine* find(std::uint16_t locate) const { return books_[locate].get(); }

    // Calls f(const ReplayEngine&) for every stock, in locate order.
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
    // Market-wide messages (see SingleStockFilter::market_wide_messages).
    std::uint64_t market_wide_messages() const { return market_wide_; }
    // Orders resting over all books now, and the most at once (with the time it was reached).
    std::size_t live_orders() const { return live_orders_; }
    std::size_t peak_live_orders() const { return peak_live_orders_; }
    std::uint64_t peak_live_orders_ns() const { return peak_live_orders_ns_; }
    const PendingMessages& pending() const { return pending_; }
    // Directory entries rejected because their symbol or locate was already mapped elsewhere.
    std::uint64_t duplicate_locate_entries() const {
        return feed_.directory_results(SymbolDirectory::RegisterResult::SymbolConflict) +
               feed_.directory_results(SymbolDirectory::RegisterResult::LocateConflict);
    }
    std::uint64_t invalid_directory_symbols() const { return feed_.invalid_symbols(); }

  private:
    FeedState feed_;
    std::vector<std::unique_ptr<ReplayEngine>> books_;  // indexed by stock locate, 65536 slots
    std::size_t symbol_count_ = 0;
    std::uint64_t unregistered_ = 0;
    std::uint64_t problems_ = 0;
    std::uint64_t market_wide_ = 0;
    std::size_t live_orders_ = 0;
    std::size_t peak_live_orders_ = 0;
    std::uint64_t peak_live_orders_ns_ = 0;
    PendingMessages pending_;
    void apply(ReplayEngine& book, const Message& msg, MarketPhase phase);
};

}  // namespace ob::itch
