#include "orderbook/itch_replay.hpp"

#include <memory>
#include <tuple>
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

std::optional<std::string> normalize_ticker(std::string_view input) {
    while (!input.empty() && input.front() == ' ') input.remove_prefix(1);
    while (!input.empty() && input.back() == ' ') input.remove_suffix(1);
    if (input.empty() || input.size() > std::tuple_size_v<Symbol>) return std::nullopt;
    std::string out(input);
    for (char& c : out) {
        // Same character rule as normalize_symbol: printable ASCII, no inner space.
        if (c < 0x21 || c > 0x7e) return std::nullopt;
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// FeedState
// ---------------------------------------------------------------------------------------------
const StockDirectory* FeedState::observe(const Message& msg) {
    const Header* h = header_of(msg);
    if (h == nullptr) return nullptr;
    last_ts_ = h->timestamp_ns;
    if (const auto* s = std::get_if<SystemEvent>(&msg)) {
        if (s->event_code == 'Q') phase_ = MarketPhase::RegularHours;
        if (s->event_code == 'M') phase_ = MarketPhase::PostMarket;
        return nullptr;
    }
    if (const auto* r = std::get_if<StockDirectory>(&msg)) {
        const auto result = directory_.add(*r);
        ++results_[static_cast<std::size_t>(result)];
        // Only a new, valid, non-conflicting entry may create or select a book: never route
        // messages to a stock we cannot name or whose identity is ambiguous.
        return result == SymbolDirectory::RegisterResult::Added ? r : nullptr;
    }
    return nullptr;
}

void FeedState::reset() {
    directory_.clear();
    phase_ = MarketPhase::PreMarket;
    last_ts_ = 0;
    results_.fill(0);
}

std::uint64_t FeedState::invalid_symbols() const {
    return directory_results(SymbolDirectory::RegisterResult::InvalidSymbol) +
           directory_results(SymbolDirectory::RegisterResult::InvalidLocate);
}

// ---------------------------------------------------------------------------------------------
// SymbolBook
// ---------------------------------------------------------------------------------------------
void SymbolBook::apply(const Message& msg, MarketPhase phase,
                       const std::function<void(const Execution&)>* listener) {
    const Header* h = header_of(msg);
    if (h == nullptr) return;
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
    } else {
        return;  // trades, halts, etc. for this stock: counted, the book is unchanged
    }
    check_top_of_book(h->timestamp_ns, phase);
}

void SymbolBook::on_add(const AddOrder& a) {
    if (normalize_symbol(a.stock).symbol != symbol_) ++stats_.symbol_mismatch;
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

bool SymbolBook::reduce(std::uint64_t ref, Quantity shares) {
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

void SymbolBook::on_execution(const Header& h, std::uint64_t ref, Quantity shares,
                              std::uint64_t match, bool with_price, bool printable,
                              std::uint32_t price4,
                              const std::function<void(const Execution&)>* listener) {
    // The resting order's side and display price must be read before the reduce, which may
    // remove the order (and invalidate the pointer).
    const Order* resting = book_.find(ref);
    const Side side = resting != nullptr ? resting->side : Side::Buy;
    const Price resting_price = resting != nullptr ? resting->price : 0;
    if (!reduce(ref, shares)) return;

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

void SymbolBook::on_cancel(const OrderCancel& x) {
    if (reduce(x.order_ref, x.cancelled_shares)) stats_.cancelled_shares += x.cancelled_shares;
}

void SymbolBook::on_delete(const OrderDelete& d) {
    if (book_.cancel(d.order_ref)) {
        ++stats_.deleted_orders;
    } else {
        ++stats_.unknown_ref;
    }
}

void SymbolBook::on_replace(const OrderReplace& u) {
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

void SymbolBook::check_top_of_book(std::uint64_t ts, MarketPhase phase) {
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

// ---------------------------------------------------------------------------------------------
// Replayer (one ticker)
// ---------------------------------------------------------------------------------------------
Replayer::Replayer(std::string ticker) : book_(std::move(ticker), 0) {}

bool Replayer::on_message(const Message& msg) {
    if (const StockDirectory* r = feed_.observe(msg)) {
        // Added entries are unique per symbol and per locate, so this matches at most once.
        if (!locate_ && normalize_symbol(r->stock).symbol == book_.symbol()) {
            locate_ = r->header.stock_locate;
            book_.set_locate(*locate_);
        }
        return false;
    }
    // An R that failed validation is consumed here too: it is not a message for a stock.
    if (std::holds_alternative<StockDirectory>(msg)) return false;
    const Header* h = header_of(msg);
    if (h == nullptr || h->stock_locate == 0) return false;  // locate 0: market-wide
    if (!locate_ || h->stock_locate != *locate_) {
        ++other_stock_messages_;
        return false;
    }
    book_.apply(msg, feed_.phase(), &execution_listener);
    return true;
}

bool Replayer::check_invariants(std::string* error) const {
    return book_.book().check_invariants(error);
}

void Replayer::reset() {
    feed_.reset();
    book_ = SymbolBook(book_.symbol(), 0);
    locate_.reset();
    other_stock_messages_ = 0;
}

// ---------------------------------------------------------------------------------------------
// MultiReplayer (every stock, one book each)
// ---------------------------------------------------------------------------------------------
MultiReplayer::MultiReplayer() : books_(std::size_t{1} << 16) {}

bool MultiReplayer::on_message(const Message& msg) {
    if (const StockDirectory* r = feed_.observe(msg)) {
        // Added: the directory guarantees a valid, non-zero locate used by no other symbol, so
        // the slot is empty and two stocks can never share a book.
        const std::uint16_t locate = r->header.stock_locate;
        books_[locate] =
            std::make_unique<SymbolBook>(std::string(normalize_symbol(r->stock).symbol), locate);
        ++symbol_count_;
        return false;
    }
    if (std::holds_alternative<StockDirectory>(msg)) return false;  // rejected R, see FeedState
    const Header* h = header_of(msg);
    if (h == nullptr || h->stock_locate == 0) return false;
    SymbolBook* book = books_[h->stock_locate].get();
    if (book == nullptr) {
        ++unregistered_;
        return false;
    }
    book->apply(msg, feed_.phase(), &execution_listener);
    return true;
}

void MultiReplayer::reset() {
    feed_.reset();
    for (auto& b : books_) b.reset();
    symbol_count_ = 0;
    unregistered_ = 0;
}

const SymbolBook* MultiReplayer::find(std::string_view symbol) const {
    const auto locate = feed_.directory().locate(symbol);
    return locate ? books_[*locate].get() : nullptr;
}

bool MultiReplayer::check_invariants(std::string* error) const {
    for (const auto& b : books_) {
        if (b && !b->book().check_invariants(error)) {
            if (error != nullptr) *error = b->symbol() + ": " + *error;
            return false;
        }
    }
    return true;
}

ReplayReport replay(ByteSource& source, ReplaySink& sink, const ReplayOptions& options) {
    ReplayReport r;
    FrameReader reader(source);
    Message msg;
    Bytes payload;

    sink.reset();  // one source = one trading day: locates from an earlier day mean nothing here

    auto audit = [&] {
        ++r.invariant_checks;
        std::string error;
        if (!sink.check_invariants(&error)) {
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
        const bool applied = sink.on_message(msg);
        if (options.stop_if && options.stop_if()) {
            r.stopped_early = true;
            break;
        }
        if (!applied) continue;

        ++r.applied_messages;
        if (options.check_every != 0 && r.applied_messages % options.check_every == 0) audit();
        if (options.snapshot_every != 0 && options.on_snapshot &&
            r.applied_messages % options.snapshot_every == 0) {
            options.on_snapshot();
        }
    }
    audit();
    return r;
}

}  // namespace ob::itch
