#include "orderbook/itch_stream.hpp"

// Inflate library, chosen at build time (CMake OB_INFLATE). zlib-ng's native API is zlib's with
// a zng_ prefix and the same gzip-file semantics (including the error codes used below).
#if defined(OB_USE_ZLIB_NG)
#ifndef WITH_GZFILEOP
#define WITH_GZFILEOP  // the installed header guards the gz* file functions with it
#endif
#include <zlib-ng.h>
#define OB_GZ(fn) zng_##fn
#else
#include <zlib.h>
#define OB_GZ(fn) fn
#endif

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>

namespace ob::itch {

const char* inflate_library() {
#if defined(OB_USE_ZLIB_NG)
    return "zlib-ng " ZLIBNG_VERSION;
#else
    return "zlib " ZLIB_VERSION;
#endif
}

// ---------------------------------------------------------------------------------------------
// MemorySource
// ---------------------------------------------------------------------------------------------
std::ptrdiff_t MemorySource::read(std::uint8_t* dst, std::size_t n) {
    const std::size_t count = std::min({n, max_chunk_, data_.size() - pos_});
    if (count > 0) std::memcpy(dst, data_.data() + pos_, count);
    pos_ += count;
    return static_cast<std::ptrdiff_t>(count);
}

// ---------------------------------------------------------------------------------------------
// GzipFileSource
// ---------------------------------------------------------------------------------------------
GzipFileSource::GzipFileSource(const std::string& path) {
    file_ = OB_GZ(gzopen)(path.c_str(), "rb");
    if (file_ == nullptr) {
        error_ = "cannot open " + path;
        return;
    }
    OB_GZ(gzbuffer)(file_, 1u << 20);  // zlib's own input buffer: fewer, larger file reads
}

GzipFileSource::~GzipFileSource() {
    if (file_ != nullptr) OB_GZ(gzclose)(file_);
}

std::ptrdiff_t GzipFileSource::read(std::uint8_t* dst, std::size_t n) {
    if (file_ == nullptr) return -1;
    // gzread takes an unsigned length and returns an int, so cap one call at INT_MAX bytes.
    const auto len = static_cast<unsigned>(std::min<std::size_t>(n, INT_MAX));
    const int got = OB_GZ(gzread)(file_, dst, len);
    if (got > 0) return got;  // hand over what was decoded; a pending error shows on the next call
    int err = Z_OK;
    const char* msg = OB_GZ(gzerror)(file_, &err);
    if (got < 0 || err != Z_OK) {
        // Z_BUF_ERROR here means the compressed stream ended in the middle ("unexpected end of
        // file"): the .gz itself is truncated. Report it instead of pretending the data ended.
        error_ = std::string("gzip read failed: ") + (msg != nullptr ? msg : "unknown error");
        return -1;
    }
    return 0;  // clean end of data
}

// ---------------------------------------------------------------------------------------------
// RawFileSource
// ---------------------------------------------------------------------------------------------
RawFileSource::RawFileSource(const std::string& path) {
    fd_ = ::open(path.c_str(), O_RDONLY);
    if (fd_ < 0) {
        error_ = "cannot open " + path + ": " + std::strerror(errno);
        return;
    }
#if defined(POSIX_FADV_SEQUENTIAL)
    (void)::posix_fadvise(fd_, 0, 0, POSIX_FADV_SEQUENTIAL);  // a hint: larger read-ahead
#endif
}

RawFileSource::~RawFileSource() {
    if (fd_ >= 0) ::close(fd_);
}

std::ptrdiff_t RawFileSource::read(std::uint8_t* dst, std::size_t n) {
    if (fd_ < 0) return -1;
    while (true) {
        const ssize_t got = ::read(fd_, dst, std::min<std::size_t>(n, INT_MAX));
        if (got >= 0) return static_cast<std::ptrdiff_t>(got);
        if (errno == EINTR) continue;
        error_ = std::string("read failed: ") + std::strerror(errno);
        return -1;
    }
}

std::unique_ptr<ByteSource> open_itch_file(const std::string& path, std::string& error,
                                           const char** kind) {
    unsigned char magic[2] = {0, 0};
    std::size_t got = 0;
    if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
        got = std::fread(magic, 1, 2, f);
        std::fclose(f);
    } else {
        error = "cannot open " + path + ": " + std::strerror(errno);
        return nullptr;
    }
    const bool gzip = got == 2 && magic[0] == 0x1f && magic[1] == 0x8b;
    if (kind != nullptr) *kind = gzip ? "gzip" : "raw";
    if (gzip) {
        auto src = std::make_unique<GzipFileSource>(path);
        if (!src->is_open()) {
            error = src->error();
            return nullptr;
        }
        return src;
    }
    auto src = std::make_unique<RawFileSource>(path);
    if (!src->is_open()) {
        error = src->error();
        return nullptr;
    }
    return src;
}

// ---------------------------------------------------------------------------------------------
// FrameReader
// ---------------------------------------------------------------------------------------------
namespace {
constexpr std::size_t kLengthPrefix = 2;
constexpr std::size_t kMaxFrame = kLengthPrefix + 0xFFFF;
}  // namespace

FrameReader::FrameReader(ByteSource& source, std::size_t buffer_size)
    : source_(source), buffer_(std::max(buffer_size, kMaxFrame)) {}

bool FrameReader::fill(std::size_t need) {
    while (available() < need) {
        if (source_ended_ || source_failed_) return false;
        // Slide the unread tail to the front so the free space is contiguous. The tail is shorter
        // than one frame, so this copies at most ~64 KiB once per buffer refill.
        if (begin_ > 0) {
            std::memmove(buffer_.data(), buffer_.data() + begin_, available());
            end_ -= begin_;
            begin_ = 0;
        }
        const std::ptrdiff_t got = source_.read(buffer_.data() + end_, buffer_.size() - end_);
        if (got < 0) {
            source_failed_ = true;
        } else if (got == 0) {
            source_ended_ = true;
        } else {
            end_ += static_cast<std::size_t>(got);
        }
    }
    return true;
}

FrameStatus FrameReader::next(Bytes& payload) {
    payload = {};
    if (!fill(kLengthPrefix)) {
        if (source_failed_) return FrameStatus::SourceError;
        if (available() == 0) return FrameStatus::EndOfStream;
        begin_ = end_;  // drop the lone byte so repeated calls stay final
        return FrameStatus::TruncatedLength;
    }

    const std::uint8_t* p = buffer_.data() + begin_;
    const std::size_t length = (std::size_t{p[0]} << 8) | p[1];  // big-endian, excludes itself
    if (length == 0) {
        begin_ += kLengthPrefix;
        consumed_ += kLengthPrefix;
        return FrameStatus::EndOfSession;
    }

    if (!fill(kLengthPrefix + length)) {
        if (source_failed_) return FrameStatus::SourceError;
        begin_ = end_;
        return FrameStatus::TruncatedPayload;
    }

    payload = Bytes(buffer_.data() + begin_ + kLengthPrefix, length);
    begin_ += kLengthPrefix + length;
    consumed_ += kLengthPrefix + length;
    return FrameStatus::Frame;
}

}  // namespace ob::itch
