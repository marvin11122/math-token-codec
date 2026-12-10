// stream_codec.hpp — block-framed incremental interface over the LZ codec.
//
// WHY BLOCKS
//   The range coder in math_codec.hpp encodes the whole input and is
//   self-contained: it takes the byte span and produces one container. That is
//   fine for an MCP call with a bounded payload, and wrong for a pipe: peak
//   memory would grow with the entire stream.
//
//   This layer cuts the stream into fixed-size blocks and compresses each one
//   independently. Memory is bounded by the block size, decoding can start as
//   soon as a block has arrived, and no random access is needed.
//
//   The cost is real and is not hidden: matches cannot cross a block boundary,
//   so the ratio is worse than whole-buffer compression by the amount of
//   redundancy that happened to straddle a boundary. `--stream-bench` measures
//   it on the same input instead of asserting that it is negligible.
//
// WIRE FORMAT ("MTS1")
//   magic   "MTS1"                     4 bytes
//   varint  block_size                  encoder's nominal block size
//   repeat until terminator:
//     varint raw_len                   0 marks the terminator
//     varint comp_len
//     bytes  comp_len of compressed block
//
//   A zero raw_len cannot occur for a real block: empty input produces no
//   blocks at all and an immediate terminator.

#pragma once

#include "math_codec.hpp"

#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace mls {

using u8  = mlc::u8;
using u32 = mlc::u32;
using u64 = mlc::u64;

inline constexpr std::size_t kDefaultBlock = 64 * 1024;

inline void put_varint(std::vector<u8>& out, u64 v) {
    do {
        u8 b = static_cast<u8>(v & 0x7F);
        v >>= 7;
        if (v) b |= 0x80;
        out.push_back(b);
    } while (v);
}

inline bool get_varint(const u8* p, std::size_t n, std::size_t& i, u64& v) {
    v = 0;
    int shift = 0;
    while (i < n) {
        const u8 b = p[i++];
        v |= static_cast<u64>(b & 0x7F) << shift;
        if ((b & 0x80) == 0) return true;
        shift += 7;
        if (shift > 63) return false;
    }
    return false;
}

struct StreamStats {
    std::size_t blocks = 0;
    std::size_t raw_bytes = 0;
    std::size_t packed_bytes = 0;   // incl. framing
    std::size_t max_block_raw = 0;
    std::size_t max_block_packed = 0;
};

// ─────────────────────────────────────────────────────────────────────────────
// Streaming encoder: feed arbitrary chunks, receive framed bytes as they become
// available. No chunk needs to be retained once it has been emitted.
// ─────────────────────────────────────────────────────────────────────────────
class Encoder {
public:
    explicit Encoder(std::size_t block = kDefaultBlock) : block_(block ? block : kDefaultBlock) {
        pending_.reserve(block_);
    }

    std::vector<u8> header() const {
        std::vector<u8> h;
        h.insert(h.end(), {'M', 'T', 'S', '1'});
        put_varint(h, block_);
        return h;
    }

    // Compresses whatever completes a block and appends the framed bytes to `out`.
    void push(const char* data, std::size_t n, std::vector<u8>& out) {
        std::size_t off = 0;
        while (off < n) {
            const std::size_t take = std::min(block_ - pending_.size(), n - off);
            pending_.append(data + off, take);
            off += take;
            if (pending_.size() == block_) emit(out);
        }
    }

    void push(const std::string& s, std::vector<u8>& out) { push(s.data(), s.size(), out); }

    // Flushes the final partial block and writes the terminator.
    void finish(std::vector<u8>& out) {
        if (!pending_.empty()) emit(out);
        put_varint(out, 0);   // raw_len 0 = terminator
        finished_ = true;
    }

    StreamStats stats() const { return st_; }

private:
    void emit(std::vector<u8>& out) {
        // One Codec for the whole stream: constructing it allocates ~4.7 MB of
        // model tables, which must not happen per block.
        const std::vector<u8> packed = codec_.compress(pending_);
        const std::string check = codec_.decompress(packed.data(), packed.size());
        if (check != pending_) throw std::runtime_error("stream: block roundtrip mismatch");

        put_varint(out, pending_.size());
        put_varint(out, packed.size());
        out.insert(out.end(), packed.begin(), packed.end());

        st_.blocks += 1;
        st_.raw_bytes += pending_.size();
        st_.packed_bytes += packed.size() + 6;
        st_.max_block_raw = std::max(st_.max_block_raw, pending_.size());
        st_.max_block_packed = std::max(st_.max_block_packed, packed.size());
        pending_.clear();
    }

    std::size_t block_;
    std::string pending_;
    StreamStats st_;
    mlc::Codec codec_;
    bool finished_ = false;
};

// ─────────────────────────────────────────────────────────────────────────────
// Streaming decoder: append bytes as they arrive, drain complete blocks.
// ─────────────────────────────────────────────────────────────────────────────
class Decoder {
public:
    // True once the terminator has been consumed.
    bool finished() const { return finished_; }

    // Consumes as many whole blocks as `n` bytes allow. Returns false on a
    // malformed stream; already-decoded output stays valid in `out`.
    bool push(const u8* data, std::size_t n, std::string& out) {
        // Compact the consumed prefix in bulk. Erasing on every call is O(n^2)
        // over the stream, which is exactly the kind of thing this class exists
        // to avoid. Never compact before the magic has been parsed, or the
        // header would be discarded while half-read.
        if (header_done_ && head_ > 0 && (head_ >= 65536 || head_ == buf_.size())) {
            buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(head_));
            head_ = 0;
        }
        buf_.insert(buf_.end(), data, data + n);
        std::size_t i = head_;

        if (!header_done_) {
            if (buf_.size() < 4) return true;
            if (std::memcmp(buf_.data(), "MTS1", 4) != 0) return false;
            std::size_t j = 4;
            u64 bs = 0;
            if (!get_varint(buf_.data(), buf_.size(), j, bs)) return true;   // keep everything
            if (bs == 0 || bs > (1u << 28)) return false;
            block_ = static_cast<std::size_t>(bs);
            header_done_ = true;
            i = j;
        }

        while (true) {
            const std::size_t start = i;
            u64 raw_len = 0;
            if (!get_varint(buf_.data(), buf_.size(), i, raw_len)) { i = start; break; }
            if (raw_len == 0) {
                finished_ = true;
                head_ = i;
                break;
            }
            if (raw_len > block_) return false;
            u64 comp_len = 0;
            if (!get_varint(buf_.data(), buf_.size(), i, comp_len)) { i = start; break; }
            if (comp_len == 0 || comp_len > (1u << 28)) return false;
            if (i + comp_len > buf_.size()) { i = start; break; }   // need more bytes

            std::string block;
            try {
                block = codec_.decompress(buf_.data() + i, static_cast<std::size_t>(comp_len));
            } catch (...) {
                return false;
            }
            if (block.size() != raw_len) return false;
            out += block;
            i += static_cast<std::size_t>(comp_len);

            st_.blocks += 1;
            st_.raw_bytes += block.size();
            st_.packed_bytes += comp_len;
            st_.max_block_raw = std::max(st_.max_block_raw, block.size());
            st_.max_block_packed = std::max(st_.max_block_packed, static_cast<std::size_t>(comp_len));
        }

        head_ = i;
        return true;
    }

    // Final check: every block decoded and the terminator was seen.
    bool complete() const { return finished_ && head_ == buf_.size(); }

    StreamStats stats() const { return st_; }

private:
    std::vector<u8> buf_;
    std::size_t head_ = 0;
    mlc::Codec codec_;
    std::size_t block_ = 0;
    bool header_done_ = false;
    bool finished_ = false;
    StreamStats st_;
};

// Convenience one-shot wrappers. These exist so the MCP tools do not have to
// duplicate framing logic; the streaming classes remain the primary API.
inline std::vector<u8> compress(const std::string& input, std::size_t block = kDefaultBlock,
                                StreamStats* st = nullptr) {
    Encoder enc(block);
    std::vector<u8> out = enc.header();
    enc.push(input, out);
    enc.finish(out);
    if (st) *st = enc.stats();
    return out;
}

inline std::string decompress(const u8* data, std::size_t size, StreamStats* st = nullptr) {
    Decoder dec;
    std::string out;
    if (!dec.push(data, size, out)) throw std::runtime_error("stream: malformed container");
    if (!dec.complete()) throw std::runtime_error("stream: truncated container");
    if (st) *st = dec.stats();
    return out;
}

inline std::string decompress(const std::vector<u8>& in, StreamStats* st = nullptr) {
    return decompress(in.data(), in.size(), st);
}

} // namespace mls
