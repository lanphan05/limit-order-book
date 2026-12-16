#pragma once

// Rebuilds one stock's order book from an ITCH 5.0 stream (stage 2).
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
//   U     Order Replace               find + cancel the original, add_resting a new order with
//                                     the new ref, price and shares on the original's side;
//                                     the new order joins the back of its level (new priority)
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

#include "orderbook/itch.hpp"
#include "orderbook/itch_stats.hpp"
#include "orderbook/itch_stream.hpp"
#include "orderbook/order_book.hpp"

namespace ob::itch {

// ITCH Price(4) to book ticks. 1 tick = $0.0001, so the value is unchanged; this only widens it.
constexpr Price to_ticks(std::uint32_t price4) {
    return static_cast<Price>(price4);
}

// One execution of a resting order (E or C).
struct Execution {
    std::uint64_t timestamp_ns = 0;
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
    // The selected ticker's messages, by type byte (whether or not they changed the book).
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
    std::uint64_t symbol_mismatch = 0;     // A/F whose stock field is not the ticker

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

// Applies decoded messages, in the order given, to the book of one ticker.
class Replayer {
  public:
    explicit Replayer(std::string ticker);

    // Feeds the next decoded message from the stream. Messages for other stocks are skipped
    // (but Stock Directory and System Event messages are always read). Returns true if the
    // message belonged to the ticker.
    bool on_message(const Message& msg);

    // Called for every E and C that executed shares of a resting order.
    std::function<void(const Execution&)> execution_listener;

    const OrderBook& book() const { return book_; }
    const ReplayStats& stats() const { return stats_; }
    const StockDirectoryIndex& directory() const { return directory_; }
    const std::string& ticker() const { return ticker_; }
    std::optional<std::uint16_t> locate() const { return locate_; }
    MarketPhase phase() const { return phase_; }
    std::uint64_t last_timestamp_ns() const { return last_ts_; }

  private:
    void on_add(const AddOrder& a);
    void on_execution(const Header& h, std::uint64_t ref, Quantity shares, std::uint64_t match,
                      bool with_price, bool printable, std::uint32_t price4);
    void on_cancel(const OrderCancel& x);
    void on_delete(const OrderDelete& d);
    void on_replace(const OrderReplace& u);
    // Applies a reduce and records its problems. Returns true if shares were removed.
    bool reduce(std::uint64_t ref, Quantity shares);
    void check_top_of_book(std::uint64_t ts);

    std::string ticker_;
    std::optional<std::uint16_t> locate_;
    StockDirectoryIndex directory_;
    OrderBook book_;
    ReplayStats stats_;
    MarketPhase phase_ = MarketPhase::PreMarket;
    std::uint64_t last_ts_ = 0;
};

struct ReplayOptions {
    std::uint64_t max_frames = 0;   // stop after this many frames; 0 = read everything
    std::uint64_t check_every = 0;  // run OrderBook::check_invariants every N applied messages
                                    // (and once at the end); 0 = only at the end
    // Called after every `snapshot_every` applied messages (0 = never).
    std::uint64_t snapshot_every = 0;
    std::function<void(const Replayer&)> on_snapshot;
};

struct ReplayReport {
    std::uint64_t frames = 0;
    std::uint64_t decode_errors = 0;  // truncated + malformed + unsupported frames (skipped)
    FrameStatus final_status = FrameStatus::EndOfStream;
    std::string source_error;
    bool stopped_at_limit = false;

    std::uint64_t applied_messages = 0;
    std::uint64_t invariant_checks = 0;
    std::uint64_t invariant_failures = 0;
    std::string first_invariant_error;
};

// Reads `source` in order and feeds every decoded message to `replayer`.
ReplayReport replay(ByteSource& source, Replayer& replayer, const ReplayOptions& options);

}  // namespace ob::itch
