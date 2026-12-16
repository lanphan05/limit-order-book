#include "orderbook/itch_replay.hpp"

#include <string>

namespace ob::itch {

ReplayReport replay(ByteSource& source, StockFilter& sink, const ReplayOptions& options) {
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
