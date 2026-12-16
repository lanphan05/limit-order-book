#pragma once

// One pass over an ITCH stream that counts messages and checks the data, without building a book.
//
// What it records:
//   - every frame, counted by message type, split into decoded / truncated / malformed /
//     unsupported (each reported separately, never folded into one "error" number)
//   - stream-level problems: a cut-off length prefix or payload, a source (gzip) error,
//     and whether the BinaryFILE end-of-session marker was seen
//   - the Stock Directory: symbol -> stock locate for the day
//   - for one requested ticker (e.g. AAPL): per-type counts, execution totals and an order
//     reference check (every E/C/X/D/U must refer to a live order; U re-keys it to the new ref)

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "orderbook/itch.hpp"
#include "orderbook/itch_stream.hpp"

namespace ob::itch {

using TypeCounts = std::array<std::uint64_t, 256>;  // indexed by the type byte

// Symbol -> stock locate, built from Stock Directory ('R') messages.
class StockDirectoryIndex {
  public:
    enum class AddResult : std::uint8_t { Added, Duplicate, InvalidSymbol };
    // Registers the normalised symbol (padding removed). A symbol already present keeps its
    // first entry (Duplicate); an invalid Stock field (see normalize_symbol) is not registered.
    AddResult add(const StockDirectory& d);
    // Locate of a symbol. Right padding in `symbol` is ignored, so "AAPL" and "AAPL    " both
    // find AAPL.
    std::optional<std::uint16_t> locate(std::string_view symbol) const;
    std::size_t size() const { return by_symbol_.size(); }
    // Up to `max` known symbols that start with the first two characters of `symbol` (one if it
    // is a single character), sorted. Used to suggest a ticker when one is not found.
    std::vector<std::string> suggest(std::string_view symbol, std::size_t max) const;

  private:
    std::unordered_map<std::string, std::uint16_t> by_symbol_;
};

struct TickerStats {
    std::string symbol;
    bool found = false;  // a Stock Directory entry for `symbol` was seen
    std::uint16_t locate = 0;
    StockDirectory directory;

    TypeCounts messages{};  // decoded messages whose stock locate is `locate`
    std::uint64_t added_shares = 0;            // A/F
    std::uint64_t executed_shares_e = 0;       // E: at the resting price
    std::uint64_t executed_shares_c_printable = 0;
    std::uint64_t executed_shares_c_non_printable = 0;
    std::uint64_t c_printable = 0;
    std::uint64_t c_non_printable = 0;
    std::uint64_t cancelled_shares = 0;        // X

    // Order reference check. Each counter should be zero on a clean, complete file.
    std::uint64_t unknown_ref = 0;       // E/C/X/D/U for a ref that is not live
    std::uint64_t over_reduction = 0;    // E/C/X removing more shares than remain
    std::uint64_t duplicate_add_ref = 0; // A/F reusing a live ref
    std::uint64_t replace_ref_reused = 0;  // U whose new ref is already live
    std::uint64_t live_orders_at_end = 0;
    std::uint64_t live_shares_at_end = 0;
};

struct ScanReport {
    std::uint64_t frames = 0;         // non-empty frames read
    std::uint64_t bytes_consumed = 0; // from the decompressed stream, length prefixes included

    TypeCounts decoded{};      // decoded OK, by type
    TypeCounts truncated{};    // known type, payload shorter than the spec length
    TypeCounts malformed{};    // known type, too long or an invalid field value
    TypeCounts unsupported{};  // type byte not in the spec (index = that byte)

    FrameStatus final_status = FrameStatus::EndOfStream;  // why the scan stopped
    std::string source_error;
    bool stopped_at_limit = false;

    bool end_of_session_seen = false;
    std::uint64_t frames_after_end_of_session = 0;

    std::uint64_t timestamp_regressions = 0;  // decoded message with an earlier time than the last
    std::uint64_t first_timestamp_ns = 0;
    std::uint64_t last_timestamp_ns = 0;

    StockDirectoryIndex directory;
    std::uint64_t duplicate_directory_symbols = 0;
    std::uint64_t invalid_directory_symbols = 0;  // empty / badly padded / non-printable Stock

    TickerStats ticker;

    std::uint64_t total(const TypeCounts& c) const;
    // A length prefix or payload cut off by the end of the stream (not tied to a message type).
    bool stream_truncated() const {
        return final_status == FrameStatus::TruncatedLength ||
               final_status == FrameStatus::TruncatedPayload;
    }
};

struct ScanOptions {
    std::string ticker;              // empty: no per-ticker section
    std::uint64_t max_frames = 0;    // stop after this many frames; 0 = read everything
};

// Reads `source` to the end (or to max_frames) and returns the report.
ScanReport scan(ByteSource& source, const ScanOptions& options);

}  // namespace ob::itch
