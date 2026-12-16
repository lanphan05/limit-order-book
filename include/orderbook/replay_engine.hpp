#pragma once

// ReplayEngine: the Adapter between the Nasdaq ITCH protocol and the protocol-neutral OrderBook.
//
//   NASDAQ ITCH file -> Streaming Reader -> ITCH Parser -> Symbol Directory / Stock Filter
//                    -> **Replay Engine** -> OrderBook
//
// It receives decoded ITCH messages that already belong to its stock (the Stock Filter decides
// that) and translates each into OrderBook calls. All ITCH knowledge on the book side lives
// here: message types, Price(4) -> ticks, order reference -> OrderId, replace semantics, the
// trading state from 'H'. OrderBook itself knows nothing about ITCH.
//
// Each order-level message is applied to an ob::OrderBook in feed order:
//
//   ITCH  meaning                     OrderBook operation
//   A/F   Add Order (F: with MPID)    add_resting: passive insert at the back of its level
//   E     Order Executed              reduce: execution at the order's resting price
//   C     Order Executed With Price   reduce: execution at a different price (kept separately)
//   X     Order Cancel                reduce: partial cancel
//   D     Order Delete                cancel: remove the whole remaining order
//   U     Order Replace               replace: re-key the original to the new ref with the new
//                                     price and shares on the original's side; it joins the
//                                     back of its level (new time priority)
//   H     Stock Trading Action        no book change; tracks the stock's trading state
//
// (R, Stock Directory, is handled before the engine by the SymbolDirectory and Stock Filter.)
//
// The ITCH order reference number is the book's OrderId. Prices stay integer: one book tick is
// one unit of ITCH Price(4), i.e. $0.0001. Nothing here matches orders: ITCH reports events that
// already happened at the exchange, so replay never generates trades of its own.
//
// Problems (unknown references, over-executions, duplicate adds, a locked or crossed book) are
// counted, never fatal, so a whole day can be audited in one pass.

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "orderbook/itch.hpp"
#include "orderbook/itch_stats.hpp"
#include "orderbook/order_book.hpp"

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

// A message the book could not apply as given (the counters in ReplayStats, one by one).
enum class ReplayProblem : std::uint8_t {
    UnknownRef,          // E/C/X/D/U for a ref that is not resting
    OverReduction,       // E/C/X for more shares than remain
    ZeroShareReduction,  // E/C/X for 0 shares
    DuplicateAdd,        // A/F for a ref already resting
    InvalidAdd,          // A/F/U with price 0 or zero shares
    ReplaceRefReused,    // U whose new ref is already resting
    SymbolMismatch,      // A/F/H whose Stock field disagrees with the directory
};

const char* replay_problem_name(ReplayProblem p);

// One replay problem, as reported to a problem listener.
struct BookProblem {
    ReplayProblem kind = ReplayProblem::UnknownRef;
    char type = 0;  // ITCH message type
    std::uint64_t timestamp_ns = 0;
    std::uint16_t stock_locate = 0;
    std::uint64_t order_ref = 0;  // the ref the message names (U: the original ref)
    std::string_view symbol;      // the book's symbol; valid during the call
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
    std::uint64_t executions = 0;       // E/C messages that executed shares of a resting order
    std::uint64_t partial_cancels = 0;  // X messages that removed shares

    // Messages that changed the book (a successful A/F/E/C/X/D/U). The stock's other messages
    // (H, trades, NOII, ...) and rejected ones (problems) leave it unchanged.
    std::uint64_t book_modifications = 0;
    // Most orders resting at once, and the timestamp of the message that first reached it.
    std::size_t peak_orders = 0;
    std::uint64_t peak_orders_ns = 0;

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

// The order book of one stock and the counters of what was applied to it. It applies messages
// it is given; choosing which messages belong to the stock is the caller's job (by stock
// locate, see SingleStockFilter and AllStocksFilter).
class ReplayEngine {
  public:
    ReplayEngine(std::string symbol, std::uint16_t locate)
        : symbol_(std::move(symbol)), locate_(locate) {}

    // Applies one message of this stock: A/F/E/C/X/D/U change the book, H updates the stock's
    // trading state, anything else (trades, NOII, ...) is only counted. `phase` labels
    // locked/crossed counts. `listener` (may be null) is called for every E and C that executed
    // shares. `problems` (may be null) is called for every message counted as a problem.
    void apply(const Message& msg, MarketPhase phase,
               const std::function<void(const Execution&)>* listener,
               const std::function<void(const BookProblem&)>* problems = nullptr);

    const OrderBook& book() const { return book_; }
    const ReplayStats& stats() const { return stats_; }
    const std::string& symbol() const { return symbol_; }
    std::uint16_t locate() const { return locate_; }
    void set_locate(std::uint16_t locate) { locate_ = locate; }
    // Latest Stock Trading Action state: 'T' trading, 'H' halted, 'P' paused, 'Q' quotation
    // only; 0 before the first H message.
    char trading_state() const { return trading_state_; }
    // Timestamp of the last message applied to this stock (0 before the first).
    std::uint64_t last_update_ns() const { return last_update_ns_; }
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
    // Counts a problem for the message being applied and tells the problem listener.
    void note(ReplayProblem kind, std::uint64_t ref);
    void check_top_of_book(std::uint64_t ts, MarketPhase phase);

    std::string symbol_;
    std::uint16_t locate_;
    OrderBook book_;
    ReplayStats stats_;
    char trading_state_ = 0;
    std::uint64_t last_update_ns_ = 0;
    bool changed_ = false;  // set by the handlers when the current message changed the book
    // Set for the duration of apply(): the message being applied and the problem listener.
    const Header* current_ = nullptr;
    const std::function<void(const BookProblem&)>* problems_ = nullptr;
};

}  // namespace ob::itch
