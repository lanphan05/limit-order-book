#include "orderbook/replay_engine.hpp"

#include <variant>

namespace ob::itch {

namespace {

using Result = OrderBook::ReplayResult;

std::size_t phase_index(MarketPhase p) {
    return static_cast<std::size_t>(p);
}

}  // namespace

const char* replay_problem_name(ReplayProblem p) {
    switch (p) {
        case ReplayProblem::UnknownRef:
            return "unknown order ref";
        case ReplayProblem::OverReduction:
            return "more shares than remain";
        case ReplayProblem::ZeroShareReduction:
            return "zero-share reduce";
        case ReplayProblem::DuplicateAdd:
            return "add for a ref already resting";
        case ReplayProblem::InvalidAdd:
            return "zero price or zero shares";
        case ReplayProblem::ReplaceRefReused:
            return "replace to a ref already resting";
        case ReplayProblem::SymbolMismatch:
            return "stock field differs from the directory";
    }
    return "?";
}

// ---------------------------------------------------------------------------------------------
// ReplayEngine
// ---------------------------------------------------------------------------------------------
void ReplayEngine::apply(const Message& msg, MarketPhase phase,
                         const std::function<void(const Execution&)>* listener,
                         const std::function<void(const BookProblem&)>* problems) {
    const Header* h = message_header(msg);
    if (h == nullptr) return;
    current_ = h;
    problems_ = problems;
    // Both point at the caller's objects: never keep them past this call.
    struct ClearOnExit {
        ReplayEngine* engine;
        ~ClearOnExit() {
            engine->current_ = nullptr;
            engine->problems_ = nullptr;
        }
    } clear_on_exit{this};
    last_update_ns_ = h->timestamp_ns;
    changed_ = false;
    ++stats_.messages[static_cast<unsigned char>(h->type)];

    if (const auto* a = std::get_if<AddOrder>(&msg)) {
        on_add(*a);
    } else if (const auto* e = std::get_if<OrderExecuted>(&msg)) {
        on_execution(e->header, e->order_ref, e->executed_shares, e->match_number,
                     /*with_price=*/false, /*printable=*/true, /*price4=*/0, listener);
    } else if (const auto* c = std::get_if<OrderExecutedWithPrice>(&msg)) {
        on_execution(c->header, c->order_ref, c->executed_shares, c->match_number,
                     /*with_price=*/true, c->printable, c->execution_price, listener);
    } else if (const auto* x = std::get_if<OrderCancel>(&msg)) {
        on_cancel(*x);
    } else if (const auto* d = std::get_if<OrderDelete>(&msg)) {
        on_delete(*d);
    } else if (const auto* u = std::get_if<OrderReplace>(&msg)) {
        on_replace(*u);
    } else if (const auto* t = std::get_if<StockTradingAction>(&msg)) {
        on_trading_action(*t);
        return;  // market state only: the book itself is unchanged
    } else {
        return;  // trades, NOII, etc. for this stock: counted, the book is unchanged
    }
    if (changed_) {
        ++stats_.book_modifications;
        if (book_.order_count() > stats_.peak_orders) {
            stats_.peak_orders = book_.order_count();
            stats_.peak_orders_ns = h->timestamp_ns;
        }
    }
    check_top_of_book(h->timestamp_ns, phase);
}

void ReplayEngine::note(ReplayProblem kind, std::uint64_t ref) {
    switch (kind) {
        case ReplayProblem::UnknownRef:
            ++stats_.unknown_ref;
            break;
        case ReplayProblem::OverReduction:
            ++stats_.over_reduction;
            break;
        case ReplayProblem::ZeroShareReduction:
            ++stats_.zero_share_reduction;
            break;
        case ReplayProblem::DuplicateAdd:
            ++stats_.duplicate_add_ref;
            break;
        case ReplayProblem::InvalidAdd:
            ++stats_.invalid_add;
            break;
        case ReplayProblem::ReplaceRefReused:
            ++stats_.replace_ref_reused;
            break;
        case ReplayProblem::SymbolMismatch:
            ++stats_.symbol_mismatch;
            break;
    }
    if (problems_ != nullptr && *problems_ && current_ != nullptr) {
        (*problems_)(BookProblem{kind, current_->type, current_->timestamp_ns,
                                 current_->stock_locate, ref, symbol_});
    }
}

void ReplayEngine::on_trading_action(const StockTradingAction& t) {
    ++stats_.trading_actions;
    if (normalize_symbol(t.stock).symbol != symbol_) note(ReplayProblem::SymbolMismatch, 0);
    if (t.trading_state == trading_state_) return;  // repeated state: not a transition
    switch (t.trading_state) {
        case 'H':
            ++stats_.halts;
            break;
        case 'P':
            ++stats_.pauses;
            break;
        case 'Q':
            ++stats_.quotation_only;
            break;
        case 'T':
            if (trading_state_ != 0) ++stats_.resumes;  // the first 'T' of the day is no resume
            break;
        default:
            break;  // decode() rejects any other value
    }
    trading_state_ = t.trading_state;
}

void ReplayEngine::on_add(const AddOrder& a) {
    if (normalize_symbol(a.stock).symbol != symbol_) {
        note(ReplayProblem::SymbolMismatch, a.order_ref);
    }
    switch (book_.add_resting(a.order_ref, a.side, to_ticks(a.price), a.shares)) {
        case Result::Ok:
            changed_ = true;
            ++stats_.added_orders;
            stats_.added_shares += a.shares;
            break;
        case Result::DuplicateId:
            note(ReplayProblem::DuplicateAdd, a.order_ref);
            break;
        default:
            note(ReplayProblem::InvalidAdd, a.order_ref);
            break;  // InvalidPrice / ZeroQuantity
    }
}

bool ReplayEngine::reduce(std::uint64_t ref, Quantity shares) {
    switch (book_.reduce(ref, shares)) {
        case Result::Ok:
            changed_ = true;
            return true;
        case Result::Removed:
            changed_ = true;
            ++stats_.orders_removed_by_execution_or_cancel;
            return true;
        case Result::UnknownId:
            note(ReplayProblem::UnknownRef, ref);
            return false;
        case Result::QuantityTooLarge:
            note(ReplayProblem::OverReduction, ref);
            return false;
        case Result::ZeroQuantity:
            note(ReplayProblem::ZeroShareReduction, ref);
            return false;
        default:
            return false;  // not returned by reduce
    }
}

void ReplayEngine::on_execution(const Header& h, std::uint64_t ref, Quantity shares,
                                std::uint64_t match, bool with_price, bool printable,
                                std::uint32_t price4,
                                const std::function<void(const Execution&)>* listener) {
    // The resting order's side and display price must be read before the reduce, which may
    // remove the order (and invalidate the pointer).
    const Order* resting = book_.find(ref);
    const Side side = resting != nullptr ? resting->side : Side::Buy;
    const Price resting_price = resting != nullptr ? resting->price : 0;
    if (!reduce(ref, shares)) return;
    ++stats_.executions;
    if (trading_state_ == 'H' || trading_state_ == 'P') ++stats_.executions_while_halted;

    Execution ex;
    ex.timestamp_ns = h.timestamp_ns;
    ex.stock_locate = h.stock_locate;
    ex.order_ref = ref;
    ex.match_number = match;
    ex.side = side;
    ex.resting_price = resting_price;
    ex.execution_price = with_price ? to_ticks(price4) : resting_price;
    ex.shares = shares;
    ex.with_price = with_price;
    ex.printable = printable;

    if (!with_price) {
        stats_.executed_shares_e += shares;
    } else {
        (printable ? stats_.executed_shares_c_printable : stats_.executed_shares_c_non_printable) +=
            shares;
        if (ex.execution_price != ex.resting_price) ++stats_.c_price_differs;
    }
    if (listener != nullptr && *listener) (*listener)(ex);
}

void ReplayEngine::on_cancel(const OrderCancel& x) {
    if (reduce(x.order_ref, x.cancelled_shares)) {
        ++stats_.partial_cancels;
        stats_.cancelled_shares += x.cancelled_shares;
    }
}

void ReplayEngine::on_delete(const OrderDelete& d) {
    if (book_.cancel(d.order_ref)) {
        changed_ = true;
        ++stats_.deleted_orders;
    } else {
        note(ReplayProblem::UnknownRef, d.order_ref);
    }
}

void ReplayEngine::on_replace(const OrderReplace& u) {
    // The book keeps the original's side (U carries none) and this book holds one stock, so the
    // replacement inherits both. It takes the new ref, price and shares, and new time priority.
    switch (book_.replace(u.original_order_ref, u.new_order_ref, to_ticks(u.price), u.shares)) {
        case Result::Ok:
            changed_ = true;
            ++stats_.replaced_orders;
            break;
        case Result::UnknownId:
            note(ReplayProblem::UnknownRef, u.original_order_ref);
            break;
        case Result::DuplicateId:
            note(ReplayProblem::ReplaceRefReused, u.new_order_ref);
            break;
        default:
            note(ReplayProblem::InvalidAdd, u.new_order_ref);
            break;  // InvalidPrice / ZeroQuantity
    }
}

void ReplayEngine::check_top_of_book(std::uint64_t ts, MarketPhase phase) {
    const auto bid = book_.best_bid();
    const auto ask = book_.best_ask();
    if (!bid || !ask) return;
    const std::size_t p = phase_index(phase);
    if (*bid == *ask) {
        ++stats_.locked[p];
        if (!stats_.first_locked_ns) stats_.first_locked_ns = ts;
    } else if (*bid > *ask) {
        ++stats_.crossed[p];
        if (!stats_.first_crossed_ns) stats_.first_crossed_ns = ts;
    }
}

}  // namespace ob::itch
