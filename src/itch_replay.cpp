#include "orderbook/itch_replay.hpp"

#include <type_traits>
#include <utility>
#include <variant>

namespace ob::itch {

namespace {

using Result = OrderBook::ReplayResult;

const Header* header_of(const Message& m) {
    return std::visit(
        [](const auto& msg) -> const Header* {
            if constexpr (std::is_same_v<std::decay_t<decltype(msg)>, std::monostate>) {
                return nullptr;
            } else {
                return &msg.header;
            }
        },
        m);
}

std::size_t phase_index(MarketPhase p) {
    return static_cast<std::size_t>(p);
}

}  // namespace

Replayer::Replayer(std::string ticker) : ticker_(std::move(ticker)) {}

bool Replayer::on_message(const Message& msg) {
    const Header* h = header_of(msg);
    if (h == nullptr) return false;
    last_ts_ = h->timestamp_ns;

    // Market-wide messages (stock locate 0) and the directory are read for every stock.
    if (const auto* s = std::get_if<SystemEvent>(&msg)) {
        if (s->event_code == 'Q') phase_ = MarketPhase::RegularHours;
        if (s->event_code == 'M') phase_ = MarketPhase::PostMarket;
        return false;
    }
    if (const auto* r = std::get_if<StockDirectory>(&msg)) {
        directory_.add(*r);
        if (!locate_ && trim_symbol(r->stock) == ticker_) locate_ = r->header.stock_locate;
        return false;
    }

    if (!locate_ || h->stock_locate != *locate_) return false;
    ++stats_.messages[static_cast<unsigned char>(h->type)];

    if (const auto* a = std::get_if<AddOrder>(&msg)) {
        on_add(*a);
    } else if (const auto* e = std::get_if<OrderExecuted>(&msg)) {
        on_execution(e->header, e->order_ref, e->executed_shares, e->match_number,
                     /*with_price=*/false, /*printable=*/true, /*price4=*/0);
    } else if (const auto* c = std::get_if<OrderExecutedWithPrice>(&msg)) {
        on_execution(c->header, c->order_ref, c->executed_shares, c->match_number,
                     /*with_price=*/true, c->printable, c->execution_price);
    } else if (const auto* x = std::get_if<OrderCancel>(&msg)) {
        on_cancel(*x);
    } else if (const auto* d = std::get_if<OrderDelete>(&msg)) {
        on_delete(*d);
    } else if (const auto* u = std::get_if<OrderReplace>(&msg)) {
        on_replace(*u);
    } else {
        return true;  // trades, halts, etc. for this stock: counted, the book is unchanged
    }
    check_top_of_book(h->timestamp_ns);
    return true;
}

void Replayer::on_add(const AddOrder& a) {
    if (trim_symbol(a.stock) != ticker_) ++stats_.symbol_mismatch;
    switch (book_.add_resting(a.order_ref, a.side, to_ticks(a.price), a.shares)) {
        case Result::Ok:
            ++stats_.added_orders;
            stats_.added_shares += a.shares;
            break;
        case Result::DuplicateId:
            ++stats_.duplicate_add_ref;
            break;
        default:
            ++stats_.invalid_add;
            break;  // InvalidPrice / ZeroQuantity
    }
}

bool Replayer::reduce(std::uint64_t ref, Quantity shares) {
    switch (book_.reduce(ref, shares)) {
        case Result::Ok:
            return true;
        case Result::Removed:
            ++stats_.orders_removed_by_execution_or_cancel;
            return true;
        case Result::UnknownId:
            ++stats_.unknown_ref;
            return false;
        case Result::QuantityTooLarge:
            ++stats_.over_reduction;
            return false;
        case Result::ZeroQuantity:
            ++stats_.zero_share_reduction;
            return false;
        default:
            return false;  // not returned by reduce
    }
}

void Replayer::on_execution(const Header& h, std::uint64_t ref, Quantity shares,
                            std::uint64_t match, bool with_price, bool printable,
                            std::uint32_t price4) {
    // The resting order's side and display price must be read before the reduce, which may
    // remove the order (and invalidate the pointer).
    const Order* resting = book_.find(ref);
    const Side side = resting != nullptr ? resting->side : Side::Buy;
    const Price resting_price = resting != nullptr ? resting->price : 0;
    if (!reduce(ref, shares)) return;

    Execution ex;
    ex.timestamp_ns = h.timestamp_ns;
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
    if (execution_listener) execution_listener(ex);
}

void Replayer::on_cancel(const OrderCancel& x) {
    if (reduce(x.order_ref, x.cancelled_shares)) stats_.cancelled_shares += x.cancelled_shares;
}

void Replayer::on_delete(const OrderDelete& d) {
    if (book_.cancel(d.order_ref)) {
        ++stats_.deleted_orders;
    } else {
        ++stats_.unknown_ref;
    }
}

void Replayer::on_replace(const OrderReplace& u) {
    // The book keeps the original's side (U carries none) and this book holds one stock, so the
    // replacement inherits both. It takes the new ref, price and shares, and new time priority.
    switch (book_.replace(u.original_order_ref, u.new_order_ref, to_ticks(u.price), u.shares)) {
        case Result::Ok:
            ++stats_.replaced_orders;
            break;
        case Result::UnknownId:
            ++stats_.unknown_ref;
            break;
        case Result::DuplicateId:
            ++stats_.replace_ref_reused;
            break;
        default:
            ++stats_.invalid_add;
            break;  // InvalidPrice / ZeroQuantity
    }
}

void Replayer::check_top_of_book(std::uint64_t ts) {
    const auto bid = book_.best_bid();
    const auto ask = book_.best_ask();
    if (!bid || !ask) return;
    const std::size_t p = phase_index(phase_);
    if (*bid == *ask) {
        ++stats_.locked[p];
        if (!stats_.first_locked_ns) stats_.first_locked_ns = ts;
    } else if (*bid > *ask) {
        ++stats_.crossed[p];
        if (!stats_.first_crossed_ns) stats_.first_crossed_ns = ts;
    }
}

ReplayReport replay(ByteSource& source, Replayer& replayer, const ReplayOptions& options) {
    ReplayReport r;
    FrameReader reader(source);
    Message msg;
    Bytes payload;

    auto audit = [&] {
        ++r.invariant_checks;
        std::string error;
        if (!replayer.book().check_invariants(&error)) {
            if (r.invariant_failures++ == 0) r.first_invariant_error = error;
        }
    };

    while (true) {
        if (options.max_frames != 0 && r.frames >= options.max_frames) {
            r.stopped_at_limit = true;
            break;
        }
        const FrameStatus fs = reader.next(payload);
        if (fs == FrameStatus::EndOfSession) continue;
        if (fs != FrameStatus::Frame) {
            r.final_status = fs;
            if (fs == FrameStatus::SourceError) r.source_error = source.error();
            break;
        }
        ++r.frames;
        if (decode(payload, msg).status != DecodeStatus::Ok) {
            ++r.decode_errors;
            continue;
        }
        if (!replayer.on_message(msg)) continue;

        ++r.applied_messages;
        if (options.check_every != 0 && r.applied_messages % options.check_every == 0) audit();
        if (options.snapshot_every != 0 && options.on_snapshot &&
            r.applied_messages % options.snapshot_every == 0) {
            options.on_snapshot(replayer);
        }
    }
    audit();
    return r;
}

}  // namespace ob::itch
