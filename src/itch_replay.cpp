#include "orderbook/itch_replay.hpp"

#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <string>

#include "orderbook/replay_timing.hpp"

namespace ob::itch {

std::optional<std::uint64_t> parse_time_of_day(std::string_view t) {
    // 12-hour form: "4:00 PM", "09:30AM", "12:00 pm".
    if (t.size() > 2) {
        const char a = static_cast<char>(t[t.size() - 2] | 0x20);
        const char m = static_cast<char>(t[t.size() - 1] | 0x20);
        if ((a == 'a' || a == 'p') && m == 'm') {
            std::string_view clock = t.substr(0, t.size() - 2);
            if (!clock.empty() && clock.back() == ' ') clock.remove_suffix(1);
            const auto ns = parse_time_of_day(clock);
            constexpr std::uint64_t kHour = 3'600'000'000'000;
            if (!ns || *ns < kHour || *ns >= 13 * kHour) return std::nullopt;  // 1:00 to 12:59
            const std::uint64_t hour = *ns / kHour;
            const std::uint64_t rest = *ns % kHour;
            const std::uint64_t h24 = (hour % 12) + (a == 'p' ? 12 : 0);
            return h24 * kHour + rest;
        }
    }
    // Reads exactly two digits at t[pos].
    auto two = [&](std::size_t pos) -> std::optional<std::uint64_t> {
        if (pos + 2 > t.size() || t[pos] < '0' || t[pos] > '9' || t[pos + 1] < '0' ||
            t[pos + 1] > '9') {
            return std::nullopt;
        }
        return std::uint64_t(t[pos] - '0') * 10 + std::uint64_t(t[pos + 1] - '0');
    };
    // "9:30" is accepted as 09:30.
    std::string padded;
    if (t.size() >= 2 && t[1] == ':') {
        padded = "0" + std::string(t);
        t = padded;
    }
    const auto h = two(0);
    if (!h || t.size() < 5 || t[2] != ':') return std::nullopt;
    const auto m = two(3);
    if (!m || *m > 59) return std::nullopt;
    std::uint64_t sec = 0, frac_ns = 0;
    if (t.size() > 5) {
        if (t[5] != ':') return std::nullopt;
        const auto sv = two(6);
        if (!sv || *sv > 59) return std::nullopt;
        sec = *sv;
        if (t.size() > 8) {
            if (t[8] != '.' || t.size() == 9 || t.size() > 18) return std::nullopt;
            std::uint64_t scale = 100'000'000;
            for (std::size_t i = 9; i < t.size(); ++i, scale /= 10) {
                if (t[i] < '0' || t[i] > '9') return std::nullopt;
                frac_ns += std::uint64_t(t[i] - '0') * scale;
            }
        }
    }
    const std::uint64_t ns = ((*h * 60 + *m) * 60 + sec) * 1'000'000'000 + frac_ns;
    if (ns > 24ull * 3600 * 1'000'000'000) return std::nullopt;
    return ns;
}

std::string format_time_of_day(std::uint64_t ns) {
    const std::uint64_t s = ns / 1'000'000'000;
    char buf[40];
    std::snprintf(buf, sizeof buf, "%02" PRIu64 ":%02" PRIu64 ":%02" PRIu64 ".%09" PRIu64, s / 3600,
                  (s / 60) % 60, s % 60, ns % 1'000'000'000);
    return buf;
}

ReplayReport replay(ByteSource& source, StockFilter& sink, const ReplayOptions& options) {
    ReplayReport r;
    using Clock = std::chrono::steady_clock;
    const auto started = Clock::now();
    ReplayTiming* const timing = options.timing;
    TimedSource timed(source);  // used only when timing is on
    FrameReader reader(timing != nullptr ? static_cast<ByteSource&>(timed) : source);
    std::uint64_t sample_every = 0;  // 0 = no sampling
    std::uint64_t countdown = 0;
    if (timing != nullptr) {
        timing->clear_results();
        sample_every = timing->sample_every == 0 ? 1 : timing->sample_every;
        countdown = sample_every;
    }
    auto ns_between = [](Clock::time_point a, Clock::time_point b) {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
    };
    Message msg;
    Bytes payload;

    sink.reset();  // one source = one trading day: locates from an earlier day mean nothing here

    const auto& times = options.snapshot_times_ns;
    std::size_t next_time = 0;
    auto snapshot_until = [&](std::uint64_t ts) {  // every snapshot time before ts
        while (next_time < times.size() && times[next_time] < ts) {
            if (options.on_snapshot_time) options.on_snapshot_time(times[next_time]);
            ++r.snapshots_taken;
            ++next_time;
        }
    };

    auto fail = [&](std::string reason) {
        if (!options.stop_on_error) return false;
        r.stopped_on_error = true;
        r.stop_reason = std::move(reason);
        return true;
    };

    auto audit = [&] {
        ++r.invariant_checks;
        std::string error;
        if (!sink.check_invariants(&error)) {
            if (r.invariant_failures++ == 0) r.first_invariant_error = error;
            return fail("invariant check failed: " + error);
        }
        return false;
    };

    std::uint64_t problems = 0;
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
        if (options.progress_every != 0 && options.on_progress &&
            r.frames % options.progress_every == 0) {
            options.on_progress(r);
        }
        bool sampled = false;
        if (sample_every != 0 && --countdown == 0) {
            countdown = sample_every;
            sampled = true;
        }
        // Header-first filtering: type and length are checked for every frame; a frame the
        // filter has no use for is counted from its header alone, without decoding its fields.
        if (!options.validate_all && payload.size() >= 11) {
            const char type = static_cast<char>(payload[0]);
            const auto length = message_length(type);
            if (length && *length == payload.size()) {
                const auto locate = static_cast<std::uint16_t>((payload[1] << 8) | payload[2]);
                std::uint64_t ts = 0;
                for (std::size_t i = 5; i < 11; ++i) ts = (ts << 8) | payload[i];
                const auto t0 = sampled ? Clock::now() : Clock::time_point{};
                if (sink.try_skip(type, locate, ts)) {
                    if (sampled) timing->skip.add(ns_between(t0, Clock::now()));
                    ++r.header_only;
                    if (next_time < times.size()) snapshot_until(ts);
                    if (options.stop_if && options.stop_if()) {
                        r.stopped_early = true;
                        break;
                    }
                    continue;
                }
            }
        }
        DecodeResult d;
        if (sampled) {
            const auto t0 = Clock::now();
            d = decode(payload, msg);
            timing->decode.add(ns_between(t0, Clock::now()));
        } else {
            d = decode(payload, msg);
        }
        if (d.status != DecodeStatus::Ok) {
            ++r.decode_errors;
            if (options.on_decode_error) {
                options.on_decode_error(
                    DecodeIssue{r.frames, payload.empty() ? '\0' : static_cast<char>(payload[0]),
                                payload.size(), d.status, d.reason});
            }
            if (fail("frame " + std::to_string(r.frames) + " could not be decoded: " + d.reason)) {
                break;
            }
            continue;
        }
        if (next_time < times.size()) {
            if (const Header* h = message_header(msg)) snapshot_until(h->timestamp_ns);
        }
        bool applied;
        if (sampled) {
            const auto t0 = Clock::now();
            applied = sink.on_message(msg);
            const std::uint64_t ns = ns_between(t0, Clock::now());
            if (applied) {
                timing->apply_routed.add(ns);
                timing->apply_by_type[payload[0]].add(ns);
            } else {
                timing->apply_other.add(ns);
            }
        } else {
            applied = sink.on_message(msg);
        }
        if (sink.problem_count() != problems) {
            problems = sink.problem_count();
            if (fail("replay problem at frame " + std::to_string(r.frames))) break;
        }
        if (options.stop_if && options.stop_if()) {
            r.stopped_early = true;
            break;
        }
        if (!applied) continue;

        ++r.applied_messages;
        if (options.check_every != 0 && r.applied_messages % options.check_every == 0 && audit()) {
            break;
        }
        if (options.snapshot_every != 0 && options.on_snapshot &&
            r.applied_messages % options.snapshot_every == 0) {
            options.on_snapshot();
        }
    }
    if (!r.stopped_on_error) audit();
    r.replay_problems = sink.problem_count();
    // Times after the last message: the book is final, so they can be taken now, but only if
    // nothing more could have arrived.
    if (r.complete()) snapshot_until(UINT64_MAX);
    r.snapshots_missed = times.size() - next_time;
    if (timing != nullptr) {
        timing->total_ns = ns_between(started, Clock::now());
        timing->source_ns = timed.ns();
        timing->source_bytes = timed.bytes();
        timing->source_reads = timed.reads();
        timing->frames = r.frames;
        timing->decoded = r.frames - r.decode_errors;
        timing->routed = r.applied_messages;
        timing->header_only = r.header_only;
    }
    return r;
}

}  // namespace ob::itch
