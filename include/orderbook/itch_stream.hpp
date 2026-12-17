#pragma once

// Streaming input for ITCH files: a byte source (gzip file or memory) and a frame reader.
//
// File framing. Nasdaq's historical ITCH files use the BinaryFILE format (Nasdaq "BinaryFILE"
// spec, v1.00): each message is preceded by a 2-byte big-endian payload length that does NOT
// include the 2 length bytes. A zero-length message marks the end of the session; a file that
// does not end with one is incomplete. Confirmed on 12302019.NASDAQ_ITCH50.gz: the first bytes
// are 00 0C 'S' ... (12-byte System Event) then 00 27 'R' ... (39-byte Stock Directory).
//
// Memory use is bounded: FrameReader keeps one fixed buffer (1 MiB by default) and refills it
// from the source as it goes, so a whole trading day (~8 GB uncompressed) is never in memory.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "orderbook/itch.hpp"

struct gzFile_s;  // zlib's opaque file handle; keeps <zlib.h> out of this header.

namespace ob::itch {

// Something that produces bytes in order.
class ByteSource {
  public:
    virtual ~ByteSource() = default;
    // Reads up to `n` bytes into `dst`. Returns the number read (> 0), 0 at the end of the data,
    // or -1 on an error (details in error()).
    virtual std::ptrdiff_t read(std::uint8_t* dst, std::size_t n) = 0;
    virtual std::string error() const { return {}; }
};

// Bytes already in memory. `max_chunk` limits each read so tests can force frames to be split
// across refills (e.g. max_chunk = 1 delivers one byte per read).
class MemorySource final : public ByteSource {
  public:
    explicit MemorySource(Bytes data, std::size_t max_chunk = SIZE_MAX)
        : data_(data), max_chunk_(max_chunk == 0 ? 1 : max_chunk) {}
    std::ptrdiff_t read(std::uint8_t* dst, std::size_t n) override;

  private:
    Bytes data_;
    std::size_t pos_ = 0;
    std::size_t max_chunk_;
};

// The inflate library this build uses, e.g. "zlib 1.2.11" or "zlib-ng 2.3.3" (CMake OB_INFLATE).
const char* inflate_library();

// A gzip-compressed file, decompressed incrementally with zlib (or zlib-ng, see OB_INFLATE). (zlib also reads a file that is
// not compressed as-is, so an already-decompressed .itch file works too.)
// A corrupt or cut-off gzip stream is reported as an error, not as a clean end of data.
class GzipFileSource final : public ByteSource {
  public:
    explicit GzipFileSource(const std::string& path);
    ~GzipFileSource() override;
    GzipFileSource(const GzipFileSource&) = delete;
    GzipFileSource& operator=(const GzipFileSource&) = delete;

    bool is_open() const { return file_ != nullptr; }
    std::ptrdiff_t read(std::uint8_t* dst, std::size_t n) override;
    std::string error() const override { return error_; }

  private:
    gzFile_s* file_ = nullptr;
    std::string error_;
};

// An uncompressed file (e.g. 12302019.NASDAQ_ITCH50, after `gunzip -k`), read with plain
// read() calls straight into the caller's buffer: no inflate and no extra copy. Read errors
// are reported, never treated as the end of the data.
class RawFileSource final : public ByteSource {
  public:
    explicit RawFileSource(const std::string& path);
    ~RawFileSource() override;
    RawFileSource(const RawFileSource&) = delete;
    RawFileSource& operator=(const RawFileSource&) = delete;

    bool is_open() const { return fd_ >= 0; }
    std::ptrdiff_t read(std::uint8_t* dst, std::size_t n) override;
    std::string error() const override { return error_; }

  private:
    int fd_ = -1;
    std::string error_;
};

// Opens an ITCH file by content, not by name: a file that starts with the gzip magic bytes
// (1f 8b) is read through GzipFileSource, anything else through RawFileSource. Returns
// nullptr and sets `error` if the file cannot be opened. `kind`, if not null, receives
// "gzip" or "raw".
std::unique_ptr<ByteSource> open_itch_file(const std::string& path, std::string& error,
                                           const char** kind = nullptr);

enum class FrameStatus : std::uint8_t {
    Frame,             // `payload` holds one message
    EndOfSession,      // zero-length message (BinaryFILE end-of-session marker)
    EndOfStream,       // source ended cleanly on a frame boundary
    TruncatedLength,   // source ended after 1 byte of a 2-byte length prefix
    TruncatedPayload,  // source ended before the payload the length prefix promised
    SourceError,       // the source reported an error (e.g. corrupt gzip)
};

// Splits a byte stream into BinaryFILE frames.
class FrameReader {
  public:
    // The buffer must hold the largest possible frame (2 + 65535 bytes); smaller sizes are raised.
    explicit FrameReader(ByteSource& source, std::size_t buffer_size = 1u << 20);

    // Reads the next frame. For Frame, `payload` views the message bytes and stays valid until
    // the next call. EndOfStream, TruncatedLength, TruncatedPayload and SourceError are final.
    FrameStatus next(Bytes& payload);

    // Bytes taken from the source and consumed as frames so far (length prefixes included).
    std::uint64_t bytes_consumed() const { return consumed_; }

  private:
    // Ensures at least `need` unread bytes are buffered. False if the source ended or failed
    // first (source_failed_ tells which).
    bool fill(std::size_t need);
    std::size_t available() const { return end_ - begin_; }

    ByteSource& source_;
    std::vector<std::uint8_t> buffer_;
    std::size_t begin_ = 0;  // first unread byte
    std::size_t end_ = 0;    // one past the last buffered byte
    bool source_ended_ = false;
    bool source_failed_ = false;
    std::uint64_t consumed_ = 0;
};

}  // namespace ob::itch
