#pragma once

// SymbolDirectory: the two-way mapping between ticker symbols and stock locate codes for ONE
// trading day, built from Stock Directory ('R') messages.
//
// A stock locate is a 2-byte code Nasdaq assigns per security per day; every order message
// carries only that code. Codes are not stable across days (in the 30 Dec 2019 file they are
// the symbols in alphabetical order), so a directory belongs to one day's replay and must be
// cleared before replaying another day.
//
// Data structures:
//   std::unordered_map<std::string, std::uint16_t>  symbol -> locate (getLocate, contains)
//   std::unordered_map<std::uint16_t, std::string>  locate -> symbol (getSymbol)
// Both are hash tables: a lookup hashes the key and inspects one bucket, so it costs O(1) on
// average, O(k) for an 8-byte symbol key of length k, and O(n) only in the degenerate case of
// every key landing in one bucket. Symbols are at most 8 characters, so std::string keeps them
// inline (small-string optimisation): building a lookup key does not allocate.
//
// Every symbol is stored in canonical form: no right padding (see normalize_symbol). Lookups
// ignore right padding in their argument, so "AAPL" and "AAPL    " find the same entry.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "orderbook/itch.hpp"

namespace ob::itch {

class SymbolDirectory {
  public:
    enum class RegisterResult : std::uint8_t {
        Added,              // new symbol and new locate
        AlreadyRegistered,  // the same symbol with the same locate again: harmless, no change
        SymbolConflict,     // symbol already mapped to a DIFFERENT locate: rejected, first kept
        LocateConflict,     // locate already mapped to a DIFFERENT symbol: rejected, first kept
        InvalidSymbol,      // empty, longer than 8, or not printable ASCII without spaces
        InvalidLocate,      // 0, which ITCH reserves for market-wide messages
    };

    // registerSymbol. `symbol` may carry right padding; it is stored without it. A rejected
    // registration leaves both maps unchanged.
    RegisterResult register_symbol(std::string_view symbol, std::uint16_t locate);
    // Registers a decoded Stock Directory message (its 8-byte Stock field and header locate).
    RegisterResult add(const StockDirectory& d);

    // getLocate / getSymbol / containsSymbol. Missing entries give std::nullopt / false.
    std::optional<std::uint16_t> locate(std::string_view symbol) const;
    // The view points into the directory; valid until clear() or destruction.
    std::optional<std::string_view> symbol(std::uint16_t locate) const;
    bool contains(std::string_view symbol) const;

    // Forgets every mapping (call before replaying a different trading day).
    void clear();

    std::size_t size() const { return by_symbol_.size(); }
    bool empty() const { return by_symbol_.empty(); }

    // Up to `max` known symbols that start with the first two characters of `symbol` (one if it
    // is a single character), sorted. Used to suggest a ticker when one is not found.
    std::vector<std::string> suggest(std::string_view symbol, std::size_t max) const;

  private:
    std::unordered_map<std::string, std::uint16_t> by_symbol_;
    std::unordered_map<std::uint16_t, std::string> by_locate_;
};

const char* register_result_name(SymbolDirectory::RegisterResult r);

// Normalises a ticker given by a user (e.g. on the command line) to the form normalize_symbol()
// produces from an ITCH Stock field: surrounding spaces removed, letters upper-cased. Returns
// nullopt if the result is empty, longer than the 8-character ITCH field, or contains a space or
// a character that is not printable ASCII.
std::optional<std::string> normalize_ticker(std::string_view input);

}  // namespace ob::itch
