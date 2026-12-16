#include "orderbook/symbol_directory.hpp"

#include <algorithm>
#include <tuple>

namespace ob::itch {

namespace {

std::string_view strip_padding(std::string_view s) {
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    return s;
}

// Same rule as normalize_symbol, for a symbol given as text: 1..8 printable ASCII, no space.
bool valid_symbol(std::string_view s) {
    if (s.empty() || s.size() > std::tuple_size_v<Symbol>) return false;
    return std::all_of(s.begin(), s.end(), [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return u >= 0x21 && u <= 0x7e;
    });
}

}  // namespace

SymbolDirectory::RegisterResult SymbolDirectory::register_symbol(std::string_view symbol,
                                                                 std::uint16_t locate) {
    symbol = strip_padding(symbol);
    if (!valid_symbol(symbol)) return RegisterResult::InvalidSymbol;
    if (locate == 0) return RegisterResult::InvalidLocate;

    const std::string key(symbol);
    if (const auto it = by_symbol_.find(key); it != by_symbol_.end()) {
        return it->second == locate ? RegisterResult::AlreadyRegistered
                                    : RegisterResult::SymbolConflict;
    }
    if (by_locate_.contains(locate)) return RegisterResult::LocateConflict;

    by_symbol_.emplace(key, locate);
    by_locate_.emplace(locate, key);
    return RegisterResult::Added;
}

SymbolDirectory::RegisterResult SymbolDirectory::add(const StockDirectory& d) {
    const NormalizedSymbol sym = normalize_symbol(d.stock);
    if (!sym.ok()) return RegisterResult::InvalidSymbol;
    return register_symbol(sym.symbol, d.header.stock_locate);
}

std::optional<std::uint16_t> SymbolDirectory::locate(std::string_view symbol) const {
    const auto it = by_symbol_.find(std::string(strip_padding(symbol)));
    if (it == by_symbol_.end()) return std::nullopt;
    return it->second;
}

std::optional<std::string_view> SymbolDirectory::symbol(std::uint16_t locate) const {
    const auto it = by_locate_.find(locate);
    if (it == by_locate_.end()) return std::nullopt;
    return std::string_view(it->second);
}

bool SymbolDirectory::contains(std::string_view symbol) const {
    return by_symbol_.contains(std::string(strip_padding(symbol)));
}

void SymbolDirectory::clear() {
    by_symbol_.clear();
    by_locate_.clear();
}

std::vector<std::string> SymbolDirectory::suggest(std::string_view symbol, std::size_t max) const {
    const std::string_view prefix = symbol.substr(0, std::min<std::size_t>(symbol.size(), 2));
    std::vector<std::string> out;
    if (prefix.empty()) return out;
    for (const auto& [known, locate] : by_symbol_) {
        if (std::string_view(known).substr(0, prefix.size()) == prefix) out.push_back(known);
    }
    std::sort(out.begin(), out.end());
    if (out.size() > max) out.resize(max);
    return out;
}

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

const char* register_result_name(SymbolDirectory::RegisterResult r) {
    using R = SymbolDirectory::RegisterResult;
    switch (r) {
        case R::Added:
            return "added";
        case R::AlreadyRegistered:
            return "already registered";
        case R::SymbolConflict:
            return "symbol already has another locate";
        case R::LocateConflict:
            return "locate already has another symbol";
        case R::InvalidSymbol:
            return "invalid symbol";
        case R::InvalidLocate:
            return "invalid locate (0)";
    }
    return "?";
}

}  // namespace ob::itch
