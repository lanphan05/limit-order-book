#include "orderbook/stock_filter.hpp"

#include <utility>
#include <variant>

namespace ob::itch {

// ---------------------------------------------------------------------------------------------
// FeedState
// ---------------------------------------------------------------------------------------------
const StockDirectory* FeedState::observe(const Message& msg) {
    const Header* h = message_header(msg);
    if (h == nullptr) return nullptr;
    last_ts_ = h->timestamp_ns;
    if (const auto* s = std::get_if<SystemEvent>(&msg)) {
        system_events_.push_back({s->event_code, h->timestamp_ns});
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
    system_events_.clear();
}

// ---------------------------------------------------------------------------------------------
// PendingMessages
// ---------------------------------------------------------------------------------------------
bool PendingMessages::hold(std::uint16_t locate, const Message& msg, MarketPhase phase) {
    if (held_ >= capacity_) {
        ++overflow_;
        return false;
    }
    by_locate_[locate].push_back({msg, phase});
    ++held_;
    return true;
}

std::vector<PendingMessages::Item> PendingMessages::release(std::uint16_t locate) {
    auto it = by_locate_.find(locate);
    if (it == by_locate_.end()) return {};
    std::vector<Item> out = std::move(it->second);
    by_locate_.erase(it);
    held_ -= out.size();
    return out;
}

std::uint64_t PendingMessages::discard_all() {
    const std::uint64_t n = held_;
    by_locate_.clear();
    held_ = 0;
    return n;
}

void PendingMessages::reset() {
    discard_all();
    overflow_ = 0;
}

std::uint64_t FeedState::invalid_symbols() const {
    return directory_results(SymbolDirectory::RegisterResult::InvalidSymbol) +
           directory_results(SymbolDirectory::RegisterResult::InvalidLocate);
}

// ---------------------------------------------------------------------------------------------
// SingleStockFilter (one ticker)
// ---------------------------------------------------------------------------------------------
SingleStockFilter::SingleStockFilter(std::string ticker, std::size_t pending_capacity)
    : book_(std::move(ticker), 0), pending_(pending_capacity) {}

bool SingleStockFilter::on_message(const Message& msg) {
    // 1. Market-wide messages (System Event, Stock Directory) are always processed, whatever
    //    stock is selected: they carry locate 0 or define locates.
    if (const StockDirectory* r = feed_.observe(msg)) {
        ++market_wide_;
        if (locate_) return false;  // already resolved: a new entry is another stock
        const std::uint16_t locate = r->header.stock_locate;
        if (normalize_symbol(r->stock).symbol == book_.symbol()) {
            // Resolved. Cache the locate, then apply what arrived for it before its entry,
            // in the original order, before any later message.
            locate_ = locate;
            book_.set_locate(locate);
            for (auto& item : pending_.release(locate)) {
                book_.apply(item.msg, item.phase, &execution_listener, &problem_listener);
                book_.count_pending_applied();
            }
            pending_discarded_ += pending_.discard_all();  // the rest are other stocks
        } else {
            // This locate is another stock: anything held for it is not ours.
            pending_discarded_ += pending_.release(locate).size();
        }
        return false;
    }
    const Header* h = message_header(msg);
    if (h == nullptr) return false;
    if (std::holds_alternative<StockDirectory>(msg) || h->stock_locate == 0) {
        ++market_wide_;  // a rejected R entry, or locate 0 (e.g. 'S', 'W')
        return false;
    }

    // 2-3. Stock-specific: compare the message's locate with the cached one.
    if (locate_) {
        if (h->stock_locate != *locate_) {
            ++other_stock_messages_;
            return false;
        }
        // 4-5. Forward to the selected stock's book.
        book_.apply(msg, feed_.phase(), &execution_listener, &problem_listener);
        return true;
    }
    // Not resolved yet. A locate the directory already gives to another stock is not ours;
    // a locate with no entry yet might be, so hold the message instead of losing it.
    if (feed_.directory().symbol(h->stock_locate)) {
        ++other_stock_messages_;
    } else {
        pending_.hold(h->stock_locate, msg, feed_.phase());
    }
    return false;
}

bool SingleStockFilter::check_invariants(std::string* error) const {
    return book_.book().check_invariants(error);
}

void SingleStockFilter::reset() {
    feed_.reset();
    book_ = ReplayEngine(book_.symbol(), 0);
    locate_.reset();
    pending_.reset();
    other_stock_messages_ = 0;
    pending_discarded_ = 0;
    market_wide_ = 0;
}

// ---------------------------------------------------------------------------------------------
// AllStocksFilter (every stock, one book each)
// ---------------------------------------------------------------------------------------------
AllStocksFilter::AllStocksFilter(std::size_t pending_capacity)
    : books_(std::size_t{1} << 16), pending_(pending_capacity) {}

void AllStocksFilter::apply(ReplayEngine& book, const Message& msg, MarketPhase phase) {
    const std::uint64_t before = book.stats().problems();
    const std::size_t orders_before = book.book().order_count();
    book.apply(msg, phase, &execution_listener, &problem_listener);
    problems_ += book.stats().problems() - before;
    live_orders_ = live_orders_ - orders_before + book.book().order_count();
    if (live_orders_ > peak_live_orders_) {
        peak_live_orders_ = live_orders_;
        peak_live_orders_ns_ = book.last_update_ns();
    }
}

bool AllStocksFilter::on_message(const Message& msg) {
    if (const StockDirectory* r = feed_.observe(msg)) {
        ++market_wide_;
        // Added: the directory guarantees a valid, non-zero locate used by no other symbol, so
        // the slot is empty and two stocks can never share a book.
        const std::uint16_t locate = r->header.stock_locate;
        books_[locate] =
            std::make_unique<ReplayEngine>(std::string(normalize_symbol(r->stock).symbol), locate);
        ++symbol_count_;
        // Apply what arrived for this locate before its entry, in the original order.
        for (auto& item : pending_.release(locate)) {
            apply(*books_[locate], item.msg, item.phase);
            books_[locate]->count_pending_applied();
        }
        return false;
    }
    const Header* h = message_header(msg);
    if (h == nullptr) return false;
    if (std::holds_alternative<StockDirectory>(msg) || h->stock_locate == 0) {
        ++market_wide_;  // a rejected R entry (see FeedState), or locate 0
        return false;
    }
    ReplayEngine* book = books_[h->stock_locate].get();
    if (book == nullptr) {
        ++unregistered_;
        pending_.hold(h->stock_locate, msg, feed_.phase());
        return false;
    }
    apply(*book, msg, feed_.phase());
    return true;
}

void AllStocksFilter::reset() {
    feed_.reset();
    for (auto& b : books_) b.reset();
    symbol_count_ = 0;
    unregistered_ = 0;
    problems_ = 0;
    market_wide_ = 0;
    live_orders_ = 0;
    peak_live_orders_ = 0;
    peak_live_orders_ns_ = 0;
    pending_.reset();
}

const ReplayEngine* AllStocksFilter::find(std::string_view symbol) const {
    const auto locate = feed_.directory().locate(symbol);
    return locate ? books_[*locate].get() : nullptr;
}

bool AllStocksFilter::check_invariants(std::string* error) const {
    for (const auto& b : books_) {
        if (b && !b->book().check_invariants(error)) {
            if (error != nullptr) *error = b->symbol() + ": " + *error;
            return false;
        }
    }
    return true;
}

}  // namespace ob::itch
