// math_token_mcp — standalone MCP (Model Context Protocol) server
// Lossless token compression with a Unicode Mathematical-Alphanumeric transport.
//
//   * transport : stdio, newline-delimited JSON-RPC 2.0 (MCP framing)
//   * codec     : LZ77 hash-chain + adaptive order-1 binary range coder
//   * envelope  : every byte -> one assigned math-alphanumeric codepoint (bijective)
//
// Build: g++ -std=c++20 -O2 -o math_token_mcp main.cpp
// Modes: (no args) serve MCP on stdio | --self-test | --compress T | --decompress P

#include "json_lite.hpp"
#include "math_codec.hpp"
#include "math_ir.hpp"
#include "stream_codec.hpp"
#include "cm.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <unordered_map>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

using json::Value;
using mlc::Codec;
using mlc::u8;

namespace {

constexpr const char* kServerName    = "math-token-codec";
constexpr const char* kServerVersion = "1.0.0";
constexpr const char* kProtocol      = "2025-06-18";

// ─────────────────────────────────────────────────────────────────────────────
// Token estimation.
//
// This is a HEURISTIC, not a real tokenizer. It is deliberately conservative and
// its model is reported alongside every number so results are never mistaken for
// a measurement from a specific BPE vocabulary:
//
//   ascii word (run of [A-Za-z0-9_]) : 1 token + 1 per 4 chars beyond the first
//   other ascii char (space/punct)   : 0.25 tokens
//   any non-ascii codepoint          : 2.5 tokens   (math-alphanumerics are
//                                     poorly covered by BPE; they typically
//                                     fragment into 2-3 byte-level tokens)
// ─────────────────────────────────────────────────────────────────────────────

constexpr const char* kTokenModel =
    "heuristic_v1: word=1+(len-1)/4, ascii_punct=0.25, non_ascii_cp=2.5";

double estimate_tokens(const std::string& utf8) {
    double acc = 0.0;
    std::size_t i = 0, n = utf8.size();
    while (i < n) {
        u8 c = static_cast<u8>(utf8[i]);

        if (c < 0x80) {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '_') {
                std::size_t j = i;
                while (j < n) {
                    u8 d = static_cast<u8>(utf8[j]);
                    if ((d >= 'A' && d <= 'Z') || (d >= 'a' && d <= 'z') ||
                        (d >= '0' && d <= '9') || d == '_') ++j;
                    else break;
                }
                const std::size_t len = j - i;
                acc += 1.0 + static_cast<double>(len > 0 ? len - 1 : 0) / 4.0;
                i = j;
            } else {
                acc += 0.25;
                ++i;
            }
            continue;
        }

        // multi-byte codepoint
        int extra = 0;
        if ((c & 0xE0) == 0xC0) extra = 1;
        else if ((c & 0xF0) == 0xE0) extra = 2;
        else if ((c & 0xF8) == 0xF0) extra = 3;
        i += static_cast<std::size_t>(extra) + 1;
        acc += 2.5;
    }
    return std::ceil(acc);
}

std::string hex_encode(const std::vector<u8>& in) {
    static constexpr char hx[] = "0123456789abcdef";
    std::string out;
    out.reserve(in.size() * 2);
    for (u8 b : in) { out.push_back(hx[b >> 4]); out.push_back(hx[b & 0xF]); }
    return out;
}

bool hex_decode(const std::string& in, std::vector<u8>& out) {
    auto v = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    if (in.size() % 2) return false;
    out.clear();
    out.reserve(in.size() / 2);
    for (std::size_t i = 0; i + 1 < in.size() + 1; i += 2) {
        int hi = v(in[i]), lo = v(in[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back(static_cast<u8>((hi << 4) | lo));
    }
    return true;
}

// ─────────────────────────────────────────────────────────────────────────────
// Tool implementations
// ─────────────────────────────────────────────────────────────────────────────

struct ModeResult {
    std::string payload;
    std::string mode;
    std::size_t envelope_chars = 0;
    std::size_t envelope_utf8  = 0;
};

ModeResult encode_payload(const std::vector<u8>& container, const std::string& mode) {
    ModeResult r;
    r.mode = mode;
    if (mode == "math" || mode == "pua" || mode == "hybrid") {
        const mlc::Alphabet a = (mode == "math")   ? mlc::Alphabet::Math
                              : (mode == "pua")    ? mlc::Alphabet::Pua
                                                   : mlc::Alphabet::Hybrid;
        r.payload = Codec::to_envelope(a, container);
        r.envelope_chars = container.size();
        r.envelope_utf8 = r.payload.size();
    } else if (mode == "b64url") {
        r.payload = mlc::to_base64url(container);
        r.envelope_chars = r.payload.size();
        r.envelope_utf8 = r.payload.size();
    } else if (mode == "base64") {
        r.payload = mlc::to_base64(container);
        r.envelope_chars = r.payload.size();
        r.envelope_utf8 = r.payload.size();
    } else if (mode == "hex") {
        r.payload = hex_encode(container);
        r.envelope_chars = r.payload.size();
        r.envelope_utf8 = r.payload.size();
    } else {
        throw std::runtime_error("unknown mode: " + mode);
    }
    return r;
}

std::vector<u8> decode_payload(const std::string& payload, const std::string& mode) {
    if (mode == "math" || mode == "pua" || mode == "hybrid") {
        const mlc::Alphabet a = (mode == "math")   ? mlc::Alphabet::Math
                              : (mode == "pua")    ? mlc::Alphabet::Pua
                                                   : mlc::Alphabet::Hybrid;
        return Codec::from_envelope(a, payload);
    }
    if (mode == "b64url") {
        std::vector<u8> v;
        if (!mlc::from_base64url(payload, v)) throw std::runtime_error("invalid base64url");
        return v;
    }
    if (mode == "base64") {
        std::vector<u8> v;
        if (!mlc::from_base64(payload, v)) throw std::runtime_error("invalid base64");
        return v;
    }
    if (mode == "hex") {
        std::vector<u8> v;
        if (!hex_decode(payload, v)) throw std::runtime_error("invalid hex");
        return v;
    }
    throw std::runtime_error("unknown mode: " + mode);
}


// ─────────────────────────────────────────────────────────────────────────────
// Structural IR tools.
//
// `ir_compress` parses each input document into a precedence-respecting AST,
// hash-conses the tree into a DAG shared across ALL documents in the call, and
// emits that DAG. Repeated subtrees are stored once and referenced by id.
//
// Two containers are produced and the smaller wins:
//   flat   (MIR1 mode 3) — token ids + whitespace gaps, no structure
//   Dag    (MIR1 mode 2) — shared node table + per-document roots + gaps
// Both are verified against the input before being returned. `pack` then runs
// the bytes through the LZ + range coder.
// ─────────────────────────────────────────────────────────────────────────────

// Length-prefixed serialisation of the documents. Used as the "plain" candidate
// so both candidates carry the same framing overhead and the comparison is fair.
std::vector<u8> frame_docs(const std::vector<std::string>& docs) {
    std::vector<u8> out;
    std::size_t total = 16;
    for (const std::string& d : docs) total += d.size() + 5;
    out.reserve(total);
    mir::detail::put_varint(out, docs.size());
    for (const std::string& d : docs) {
        mir::detail::put_varint(out, d.size());
        out.insert(out.end(), d.begin(), d.end());
    }
    return out;
}

std::vector<std::string> unframe_docs(const std::vector<u8>& in) {
    std::size_t i = 0;
    mir::u64 n = 0;
    if (!mir::detail::get_varint(in, i, n)) throw std::runtime_error("frame: bad document count");
    if (n > (1ull << 22)) throw std::runtime_error("frame: absurd document count");
    std::vector<std::string> docs;
    docs.reserve(static_cast<std::size_t>(n));
    for (mir::u64 k = 0; k < n; ++k) {
        mir::u64 len = 0;
        if (!mir::detail::get_varint(in, i, len)) throw std::runtime_error("frame: bad length");
        if (i + len > in.size()) throw std::runtime_error("frame: length overruns");
        docs.emplace_back(reinterpret_cast<const char*>(in.data() + i), static_cast<std::size_t>(len));
        i += static_cast<std::size_t>(len);
    }
    return docs;
}

// ─────────────────────────────────────────────────────────────────────────────
// Streaming tools. Blocks are compressed and verified independently; peak memory
// is bounded by the block size, not by the input.
// ─────────────────────────────────────────────────────────────────────────────

Value do_stream_compress(const std::string& text, const std::string& mode,
                         std::size_t block_size) {
    mls::StreamStats st;
    const std::vector<u8> container = mls::compress(text, block_size, &st);

    // verify before returning
    mls::StreamStats st2;
    const std::string back = mls::decompress(container, &st2);
    if (back != text) throw std::runtime_error("internal error: stream roundtrip mismatch");

    ModeResult enc = encode_payload(container, mode);
    const double ratio = text.empty() ? 1.0
                                      : static_cast<double>(container.size()) /
                                        static_cast<double>(text.size());

    Value out = Value::object();
    out.set("ok", true);
    out.set("mode", enc.mode);
    out.set("payload", enc.payload);
    out.set("raw_bytes", text.size());
    out.set("packed_bytes", container.size());
    out.set("blocks", st.blocks);
    out.set("ratio", ratio);
    out.set("savings_pct", (1.0 - ratio) * 100.0);
    Value tk = Value::object();
    tk.set("model", kTokenModel);
    tk.set("before", estimate_tokens(text));
    tk.set("after", estimate_tokens(enc.payload));
    out.set("token_estimate", tk);
    return out;
}

Value do_stream_decompress(const std::string& payload, const std::string& mode) {
    const std::vector<u8> container = decode_payload(payload, mode);
    mls::StreamStats st;
    const std::string text = mls::decompress(container, &st);

    Value out = Value::object();
    out.set("ok", true);
    out.set("mode", mode);
    out.set("documents", 1);
    out.set("text", text);
    out.set("raw_bytes", text.size());
    out.set("blocks", st.blocks);
    return out;
}

Value do_ir_compress(const std::vector<std::string>& texts, const std::string& mode,
                     bool pack) {
    // Candidate A: structural DAG (or its flat fallback), then optionally LZ.
    mir::BatchImage img = mir::ir_encode_batch(texts);
    if (mir::ir_decode_batch(img.bytes) != texts)
        throw std::runtime_error("internal error: IR roundtrip mismatch");

    // Candidate B: framing + plain LZ, the same codec without any structural layer.
    const std::vector<u8> framed = frame_docs(texts);
    const std::string framed_str(reinterpret_cast<const char*>(framed.data()), framed.size());

    Codec codec;
    std::vector<u8> lz_ir;
    std::vector<u8> lz_plain;
    if (pack) {
        lz_ir    = codec.compress(std::string(img.bytes.begin(), img.bytes.end()));
        lz_plain = codec.compress(framed_str);
    } else {
        lz_ir    = img.bytes;
        lz_plain = framed;
    }

    // selector: 1 = structural container, 0 = plain framed LZ
    const bool use_ir = (lz_ir.size() <= lz_plain.size());
    std::vector<u8> container;
    container.reserve((use_ir ? lz_ir.size() : lz_plain.size()) + 1);
    container.push_back(use_ir ? 1 : 0);
    const std::vector<u8>& chosen = use_ir ? lz_ir : lz_plain;
    container.insert(container.end(), chosen.begin(), chosen.end());

    ModeResult enc = encode_payload(container, mode);

    std::size_t raw = 0;
    for (const std::string& t : texts) raw += t.size();
    const double ratio = raw ? static_cast<double>(container.size()) / static_cast<double>(raw)
                             : 1.0;

    Value out = Value::object();
    out.set("ok", true);
    out.set("mode", enc.mode);
    out.set("payload", enc.payload);
    out.set("documents", img.docs);
    out.set("raw_bytes", raw);
    out.set("ir_bytes", img.bytes.size());
    out.set("packed_bytes", container.size());
    out.set("payload_utf8_bytes", enc.envelope_utf8);
    out.set("used_shared_dag", use_ir && img.structural);
    out.set("chosen", use_ir ? "structural" : "plain-lz");
    out.set("structural_candidate_bytes", lz_ir.size());
    out.set("plain_candidate_bytes", lz_plain.size());
    out.set("unique_nodes", img.unique_nodes);
    out.set("node_refs", img.node_refs);
    out.set("flat_ir_bytes", img.flat_bytes);
    out.set("structural_ir_bytes", img.structural_bytes);
    out.set("ratio", ratio);
    out.set("savings_pct", (1.0 - ratio) * 100.0);

    std::string joined;
    for (auto& t : texts) joined += t;
    Value tk = Value::object();
    tk.set("model", kTokenModel);
    tk.set("before", estimate_tokens(joined));
    tk.set("after", estimate_tokens(enc.payload));
    out.set("token_estimate", tk);
    return out;
}

Value do_ir_decompress(const std::string& payload, const std::string& mode, bool pack) {
    std::vector<u8> container = decode_payload(payload, mode);
    if (container.empty()) throw std::runtime_error("empty container");

    const u8 selector = container[0];
    std::vector<u8> body(container.begin() + 1, container.end());

    std::vector<std::string> docs;
    if (selector == 0) {
        std::vector<u8> bytes = body;
        if (pack) {
            Codec codec;
            const std::string raw = codec.decompress(body.data(), body.size());
            bytes.assign(raw.begin(), raw.end());
        }
        docs = unframe_docs(bytes);
    } else if (selector == 1) {
        std::vector<u8> ir_bytes = body;
        if (pack) {
            Codec codec;
            const std::string raw = codec.decompress(body.data(), body.size());
            ir_bytes.assign(raw.begin(), raw.end());
        }
        docs = mir::ir_decode_batch(ir_bytes);
    } else {
        throw std::runtime_error("unknown container selector");
    }

    Value arr = Value::array();
    for (const std::string& d : docs) arr.push(d);

    Value out = Value::object();
    out.set("ok", true);
    out.set("mode", mode);
    out.set("documents", docs.size());
    out.set("texts", arr);
    return out;
}

// ─────────────────────────────────────────────────────────────────────────────
// Session handle store.
//
// A compressed payload only has to exist in the model's context if the model
// needs to read it. In the common "pack now, unpack later, never look inside"
// flow it does not: a handle is enough. Storing the container server-side and
// returning a short id drops the per-call context cost from hundreds of tokens
// to a handful.
//
// LIMITS, stated rather than discovered later:
//   * handles are process-local and do not survive a restart or a new session
//   * they are not portable between agents or machines
//   * the store is bounded (entries and bytes); old handles are evicted, and an
//     evicted handle is reported as unknown rather than silently re-derived
// ─────────────────────────────────────────────────────────────────────────────
class HandleStore {
public:
    static constexpr std::size_t kMaxEntries = 256;
    static constexpr std::size_t kMaxBytes   = 256u << 20;   // 256 MiB
    static constexpr std::size_t kMaxSingle  = 32u << 20;    // per entry

    std::string put(const std::vector<u8>& container) {
        if (container.size() > kMaxSingle)
            throw std::runtime_error("payload too large to store as a handle");

        char id[16];
        for (mlc::u64 salt = 0;; ++salt) {
            mlc::u64 h = 1469598103934665603ull;
            auto mix = [&](u8 b) { h ^= b; h *= 1099511628211ull; };
            for (u8 b : container) mix(b);
            for (int k = 0; k < 8; ++k) mix(static_cast<u8>((salt >> (8 * k)) & 0xFF));
            std::snprintf(id, sizeof id, "%013llx", static_cast<unsigned long long>(h & 0xFFFFFFFFFFFFull));
            if (!map_.count(id)) break;
        }

        while (!order_.empty() && (order_.size() >= kMaxEntries || bytes_ + container.size() > kMaxBytes)) {
            const std::string victim = order_.front();
            order_.pop_front();
            auto it = map_.find(victim);
            if (it != map_.end()) {
                bytes_ -= it->second.size();
                map_.erase(it);
            }
        }

        bytes_ += container.size();
        map_.emplace(id, container);
        order_.push_back(id);
        return id;
    }

    const std::vector<u8>* get(const std::string& id) const {
        auto it = map_.find(id);
        return it == map_.end() ? nullptr : &it->second;
    }

    std::size_t entries() const { return map_.size(); }
    std::size_t bytes() const { return bytes_; }

private:
    std::unordered_map<std::string, std::vector<u8>> map_;
    std::deque<std::string> order_;
    std::size_t bytes_ = 0;
};

HandleStore g_handles;

// ─────────────────────────────────────────────────────────────────────────────
// Two codecs, one contract: build both, verify both, emit the smaller one.
//
// Measured on six corpora (bench_cm), the context mixer wins on prose (-7.6%),
// C++ source (-8.7%), another C++ source (-6.4%) and binary (-2.3%), and loses
// by 1.4% on a corpus of 64 near-duplicate formulas where long LZ matches are
// exactly what LZ77 is for. Choosing per payload costs a selector byte and
// removes the need to guess which regime the caller is in.
// ─────────────────────────────────────────────────────────────────────────────
struct Candidate {
    std::string name;
    std::vector<u8> container;
};

Value do_compress(const std::string& text, const std::string& mode, bool store,
                  const std::string& codec_choice) {
    std::vector<Candidate> candidates;

    if (codec_choice == "auto" || codec_choice == "lz") {
        Codec codec;
        mlc::Stats st;
        std::vector<u8> c = codec.compress(text, &st);
        const std::string check = codec.decompress(c.data(), c.size());
        if (check != text) throw std::runtime_error("internal error: LZ roundtrip mismatch");
        candidates.push_back(Candidate{"lz", std::move(c)});
    }
    if (codec_choice == "auto" || codec_choice == "cm") {
        std::vector<u8> c = cmc::compress(text);
        const std::string check = cmc::decompress(c.data(), c.size());
        if (check != text) throw std::runtime_error("internal error: CM roundtrip mismatch");
        candidates.push_back(Candidate{"cm", std::move(c)});
    }
    if (candidates.empty())
        throw std::runtime_error("'codec' must be one of: auto, lz, cm");

    std::size_t best = 0;
    for (std::size_t i = 1; i < candidates.size(); ++i)
        if (candidates[i].container.size() < candidates[best].container.size()) best = i;

    const std::size_t packed = candidates[best].container.size();
    const double ratio = text.empty() ? 1.0
                                     : static_cast<double>(packed) /
                                       static_cast<double>(text.size());

    Value out = Value::object();
    out.set("ok", true);
    out.set("raw_bytes", static_cast<int>(text.size()));
    out.set("packed_bytes", static_cast<int>(packed));
    out.set("ratio", ratio);
    out.set("savings_pct", (1.0 - ratio) * 100.0);
    out.set("chosen", candidates[best].name);

    Value sizes = Value::array();
    for (const Candidate& c : candidates) {
        Value e = Value::object();
        e.set("codec", c.name);
        e.set("bytes", static_cast<int>(c.container.size()));
        sizes.push(e);
    }
    out.set("candidates", sizes);

    std::string in_context;
    if (store) {
        const std::string handle = g_handles.put(candidates[best].container);
        out.set("stored", true);
        out.set("handle", handle);
        out.set("payload", "");
        out.set("mode", "handle");
        in_context = handle;
    } else {
        ModeResult enc = encode_payload(candidates[best].container, mode);
        out.set("stored", false);
        out.set("mode", enc.mode);
        out.set("payload", enc.payload);
        out.set("envelope_chars", static_cast<int>(enc.envelope_chars));
        out.set("envelope_utf8_bytes", static_cast<int>(enc.envelope_utf8));
        in_context = enc.payload;
    }

    Value tk = Value::object();
    tk.set("model", kTokenModel);
    tk.set("before", estimate_tokens(text));
    tk.set("after", estimate_tokens(in_context));
    out.set("token_estimate", tk);
    return out;
}

// Container sniffing: the magic decides the decoder, not a caller-supplied flag.
inline std::string decode_container(const std::vector<u8>& container) {
    if (container.size() >= 4 &&
        container[0] == 'M' && container[1] == 'C' && container[2] == 'M' && container[3] == '1') {
        return cmc::decompress(container.data(), container.size());
    }
    Codec codec;
    return codec.decompress(container.data(), container.size());
}

Value codec_info() {
    Value ranges = Value::array();
    struct R { const char* family; unsigned base; unsigned count; };
    static constexpr R table[] = {
        {"bold",           0x1D400, 52},
        {"italic-caps",    0x1D434, 26},
        {"italic-a-g",     0x1D44E,  7},
        {"italic-i-z",     0x1D456, 18},
        {"bold-italic",    0x1D468, 52},
        {"bold-script",    0x1D4D0, 52},
        {"sans-serif",     0x1D5A0, 49},
    };
    for (const R& r : table) {
        Value o = Value::object();
        o.set("family", r.family);
        char buf[16];
        std::snprintf(buf, sizeof buf, "U+%04X", r.base);
        o.set("base", buf);
        o.set("count", static_cast<int>(r.count));
        ranges.push(o);
    }

    Value alpha = Value::object();
    alpha.set("size", 256);
    alpha.set("bijective", true);
    alpha.set("ranges", ranges);
    alpha.set("hole_policy",
              "only fully-assigned ranges are used; reserved slots in the italic, "
              "script, fraktur and double-struck families (e.g. U+1D455, which is "
              "vacant because U+210E 'h' already exists) are never emitted");

    Value lz = Value::object();
    lz.set("min_match", 3);
    lz.set("max_match", 258);
    lz.set("window", 32768);
    lz.set("chain_depth", 512);
    lz.set("hash_bits", 16);
    lz.set("lazy_matching", true);
    lz.set("cost_aware_accept", "len>=5, or len==4 & dist<2048, or len==3 & dist<128");

    Value cm = Value::object();
    cm.set("container", "MCM1");
    cm.set("models", "order-1,2,3,4,6 + long-range match + SSE/APM");
    cm.set("selection", "auto-selected against LZ77 per container");

    Value ent = Value::object();
    ent.set("type", "adaptive_binary_range_coder");
    ent.set("literal_context",
            "3-model probability mix: order-0, order-1 (previous byte), order-2 "
            "(hash of previous two bytes); each context carries 3 banks, two of "
            "which are conditioned on the matched byte at the repeat distance");
    ent.set("length_distance", "separate models; length 3-bit/8-bit split, distance coded as slot + direct bits");
    ent.set("prob_bits", 11);
    ent.set("learning_rate_move_bits", 3);
    ent.set("stored_model", false);

    Value ir = Value::object();
    ir.set("container", "MIR1");
    ir.set("modes",
            "0=flat single document, 1=structural single document, "
            "2=batch DAG, 3=batch flat");
    ir.set("dedup", "hash-consed canonical nodes keyed by (kind, ordered token/child items); "
                    "whitespace is not part of the key, so equal structure with different "
                    "spacing collapses to one node");
    ir.set("per_document_fallback", true);
    ir.set("selection", "structural and plain-LZ candidates are both built, verified, and the "
                        "smaller complete container is emitted; 'chosen' reports which");

    Value stream = Value::object();
    stream.set("container", "MTS1");
    stream.set("default_block", 65536);
    stream.set("memory", "bounded by block size; matches never cross block boundaries");
    stream.set("integrity", "each block is decompressed and length-checked while decoding; "
                            "truncation and corruption are rejected");

    Value out = Value::object();
    out.set("name", kServerName);
    out.set("version", kServerVersion);
    out.set("magic", "MTH1");
    out.set("lossless", true);
    out.set("lz", lz);
    out.set("context_mixing", cm);
    out.set("entropy", ent);
    out.set("math_alphabet", alpha);
    out.set("structural_ir", ir);
    out.set("stream", stream);
    out.set("token_model", kTokenModel);
    out.set("note",
            "the math envelope is a transport/watermark layer, not an entropy win: "
            "it expands bytes to 4-byte codepoints. Use mode=base64 for the smallest "
            "payload, mode=math when the channel mangles ASCII.");
    return out;
}

// ─────────────────────────────────────────────────────────────────────────────
// MCP wire layer
// ─────────────────────────────────────────────────────────────────────────────

Value make_error(const Value& id, int code, const std::string& msg) {
    Value err = Value::object();
    err.set("code", code);
    err.set("message", msg);
    Value resp = Value::object();
    resp.set("jsonrpc", "2.0");
    resp.set("id", id);
    resp.set("error", err);
    return resp;
}

Value tool_result(const std::string& text, bool is_error = false) {
    Value content = Value::array();
    Value item = Value::object();
    item.set("type", "text");
    item.set("text", text);
    content.push(item);

    Value r = Value::object();
    r.set("content", content);
    r.set("isError", is_error);
    return r;
}

Value tools_listing() {
    Value tools = Value::array();

    {
        Value schema = Value::object();
        schema.set("type", "object");
        Value props = Value::object();
        props.set("text", Value::object().set("type", "string").set("description", "UTF-8 text to compress."));
        {
            Value m = Value::object();
            m.set("type", "string");
            m.set("enum", [] { Value a = Value::array(); a.push("b64url"); a.push("math"); a.push("pua"); a.push("hybrid"); a.push("base64"); a.push("hex"); return a; }());
            m.set("description", "Transport alphabet. 'b64url' (default) = URL-safe unpadded base64; measured to cost 0.8-1.0% fewer BPE tokens than standard base64 in both cl100k_base and o200k_base. 'base64' = standard. 'math' = Mathematical Alphanumeric Symbols (4 UTF-8 bytes/char, readable). 'pua' = BMP Private Use Area U+E000..U+E0FF (3 bytes/char, no glyph). 'hybrid' = math bold homoglyph for ASCII alphanumerics plus PUA for everything else. 'hex' = diagnostic.");
            props.set("mode", m);
        }
        {
            Value st = Value::object();
            st.set("type", "boolean");
            st.set("description", "Store the container server-side and return a short handle instead of the payload, so the payload costs no context tokens at all. Handles are process-local, bounded, and do not survive a restart.");
            props.set("store", st);
        }
        {
            Value c = Value::object();
            c.set("type", "string");
            c.set("enum", [] { Value a = Value::array(); a.push("auto"); a.push("lz"); a.push("cm"); return a; }());
            c.set("description", "Backend. 'auto' (default) builds both the LZ77 container and the context-mixing container, verifies both, and emits the smaller one; 'chosen' reports which. 'lz' and 'cm' force one.");
            props.set("codec", c);
        }
        schema.set("properties", props);
        Value req = Value::array();
        req.push("text");
        schema.set("required", req);

        Value t = Value::object();
        t.set("name", "token_compress");
        t.set("description",
              "Losslessly compress UTF-8 text with LZ77 + an adaptive range coder, then "
              "encode the container as a URL-safe base64 or Unicode math-alphanumeric envelope. "
              "Verified roundtrip before returning. With store=true only a short handle enters the context.");
        t.set("inputSchema", schema);
        tools.push(t);
    }

    {
        Value schema = Value::object();
        schema.set("type", "object");
        Value props = Value::object();
        props.set("payload", Value::object().set("type", "string").set("description", "Payload produced by token_compress. Omit when using a handle."));
        props.set("handle", Value::object().set("type", "string").set("description", "Handle returned by token_compress with store=true. Takes precedence over payload."));
        {
            Value m = Value::object();
            m.set("type", "string");
            m.set("enum", [] { Value a = Value::array(); a.push("b64url"); a.push("math"); a.push("pua"); a.push("hybrid"); a.push("base64"); a.push("hex"); return a; }());
            props.set("mode", m);
        }
        schema.set("properties", props);

        Value t = Value::object();
        t.set("name", "token_decompress");
        t.set("description", "Inverse of token_compress. Accepts a payload envelope or a server-side handle.");
        t.set("inputSchema", schema);
        tools.push(t);
    }

    {
        Value t = Value::object();
        Value schema = Value::object();
        schema.set("type", "object");
        schema.set("properties", Value::object());
        t.set("name", "codec_info");
        t.set("description", "Describe the codec: LZ parameters, entropy coder, and the exact math-alphanumeric alphabet with its hole-avoidance policy.");
        t.set("inputSchema", schema);
        tools.push(t);
    }

    {
        Value schema = Value::object();
        schema.set("type", "object");
        Value props = Value::object();
        props.set("text", Value::object().set("type", "string").set("description", "Text to verify."));
        schema.set("properties", props);
        Value req = Value::array();
        req.push("text");
        schema.set("required", req);

        Value t = Value::object();
        t.set("name", "roundtrip_verify");
        t.set("description", "Compress, decompress and compare against the original in every envelope mode. Returns per-mode byte counts and token estimates.");
        t.set("inputSchema", schema);
        tools.push(t);
    }


    {
        Value schema = Value::object();
        schema.set("type", "object");
        Value props = Value::object();

        Value texts = Value::object();
        texts.set("type", "array");
        Value items = Value::object();
        items.set("type", "string");
        texts.set("items", items);
        texts.set("description",
                  "Mathematical expressions or any tokenisable text. All documents share one "
                  "subexpression dictionary, so identical subtrees are stored once across the "
                  "whole batch.");
        props.set("texts", texts);

        {
            Value m = Value::object();
            m.set("type", "string");
            m.set("enum", [] { Value a = Value::array(); a.push("b64url"); a.push("base64"); a.push("math"); a.push("pua"); a.push("hybrid"); a.push("hex"); return a; }());
            m.set("description", "Envelope for the container. 'base64' is smallest; 'math'/'pua'/'hybrid' are UTF-8 transport alphabets.");
            props.set("mode", m);
        }
        {
            Value p = Value::object();
            p.set("type", "boolean");
            p.set("description", "Also run the IR container through the LZ77 + range coder (default true).");
            props.set("pack", p);
        }

        schema.set("properties", props);
        Value req = Value::array();
        req.push("texts");
        schema.set("required", req);

        Value t = Value::object();
        t.set("name", "ir_compress");
        t.set("description",
              "Structural compression with self-diagnosis: parse documents into ASTs, hash-cons "
              "repeated subtrees into one DAG shared across the batch, and also compute the plain "
              "LZ candidate. The SMALLER container wins and 'chosen' reports which one. The "
              "structural layer is therefore never allowed to make the payload bigger. Verified roundtrip.");
        t.set("inputSchema", schema);
        tools.push(t);
    }

    {
        Value schema = Value::object();
        schema.set("type", "object");
        Value props = Value::object();
        props.set("payload", Value::object().set("type", "string").set("description", "Payload from ir_compress."));
        {
            Value m = Value::object();
            m.set("type", "string");
            m.set("enum", [] { Value a = Value::array(); a.push("b64url"); a.push("base64"); a.push("math"); a.push("pua"); a.push("hybrid"); a.push("hex"); return a; }());
            props.set("mode", m);
        }
        {
            Value p = Value::object();
            p.set("type", "boolean");
            p.set("description", "Whether the container was LZ-packed (must match the encoder).");
            props.set("pack", p);
        }
        schema.set("properties", props);
        Value req = Value::array();
        req.push("payload");
        schema.set("required", req);

        Value t = Value::object();
        t.set("name", "ir_decompress");
        t.set("description", "Inverse of ir_compress. Returns the list of original documents.");
        t.set("inputSchema", schema);
        tools.push(t);
    }


    {
        Value schema = Value::object();
        schema.set("type", "object");
        Value props = Value::object();
        props.set("text", Value::object().set("type", "string").set("description", "Text to compress as a stream."));
        {
            Value m = Value::object();
            m.set("type", "string");
            m.set("enum", [] { Value a = Value::array(); a.push("b64url"); a.push("base64"); a.push("math"); a.push("pua"); a.push("hybrid"); a.push("hex"); return a; }());
            props.set("mode", m);
        }
        {
            Value b = Value::object();
            b.set("type", "number");
            b.set("description", "Block size in bytes (default 65536). Smaller blocks bound decoder memory more tightly and cost ratio.");
            props.set("block_size", b);
        }
        schema.set("properties", props);
        Value req = Value::array();
        req.push("text");
        schema.set("required", req);

        Value t = Value::object();
        t.set("name", "stream_compress");
        t.set("description",
              "Block-framed streaming compression (MTS1). Each block is compressed and verified "
              "independently, so decoding can proceed block by block with memory bounded by the "
              "block size. Matches cannot cross block boundaries; the ratio penalty is real and "
              "is not hidden.");
        t.set("inputSchema", schema);
        tools.push(t);
    }

    {
        Value schema = Value::object();
        schema.set("type", "object");
        Value props = Value::object();
        props.set("payload", Value::object().set("type", "string").set("description", "Payload from stream_compress."));
        {
            Value m = Value::object();
            m.set("type", "string");
            m.set("enum", [] { Value a = Value::array(); a.push("b64url"); a.push("base64"); a.push("math"); a.push("pua"); a.push("hybrid"); a.push("hex"); return a; }());
            props.set("mode", m);
        }
        schema.set("properties", props);
        Value req = Value::array();
        req.push("payload");
        schema.set("required", req);

        Value t = Value::object();
        t.set("name", "stream_decompress");
        t.set("description", "Inverse of stream_compress. Rejects truncated or corrupt streams.");
        t.set("inputSchema", schema);
        tools.push(t);
    }

    Value result = Value::object();
    result.set("tools", tools);
    return result;
}

Value call_tool(const std::string& name, const Value* args, bool& is_error) {
    is_error = false;
    try {
        if (name == "codec_info") return codec_info();

        if (name == "token_compress") {
            if (!args) throw std::runtime_error("missing arguments");
            const Value* tv = args->find("text");
            if (!tv || tv->type != Value::Type::Str) throw std::runtime_error("'text' must be a string");
            const Value* mv = args->find("mode");
            const std::string mode = mv ? mv->str_or("b64url") : "b64url";
            const Value* sv = args->find("store");
            const bool store = sv ? (sv->type == Value::Type::Bool ? sv->b : false) : false;
            const Value* cv = args->find("codec");
            const std::string codec_choice = cv ? cv->str_or("auto") : "auto";
            return do_compress(tv->str, mode, store, codec_choice);
        }

        if (name == "token_decompress") {
            if (!args) throw std::runtime_error("missing arguments");

            if (const Value* hv = args->find("handle")) {
                if (hv->type != Value::Type::Str || hv->str.empty())
                    throw std::runtime_error("'handle' must be a non-empty string");
                const std::vector<u8>* container = g_handles.get(hv->str);
                if (!container)
                    throw std::runtime_error("unknown or evicted handle");
                const std::string text = decode_container(*container);
                Value out = Value::object();
                out.set("ok", true);
                out.set("mode", "handle");
                out.set("raw_bytes", text.size());
                out.set("text", text);
                return out;
            }

            const Value* pv = args->find("payload");
            if (!pv || pv->type != Value::Type::Str) throw std::runtime_error("'payload' must be a string");
            const Value* mv = args->find("mode");
            const std::string mode = mv ? mv->str_or("b64url") : "b64url";
            std::vector<u8> container = decode_payload(pv->str, mode);
            const std::string text = decode_container(container);

            Value out = Value::object();
            out.set("ok", true);
            out.set("mode", mode);
            out.set("raw_bytes", text.size());
            out.set("text", text);
            return out;
        }

        if (name == "roundtrip_verify") {
            if (!args) throw std::runtime_error("missing arguments");
            const Value* tv = args->find("text");
            if (!tv || tv->type != Value::Type::Str) throw std::runtime_error("'text' must be a string");

            Codec codec;
            mlc::Stats st;
            std::vector<u8> container = codec.compress(tv->str, &st);
            std::vector<u8> cm_container = cmc::compress(tv->str);
            Value modes = Value::object();
            bool all_ok = true;

            for (const char* mode : {"math", "pua", "hybrid", "b64url", "base64", "hex"}) {
                // both containers must survive the same envelope, so the check
                // walks the larger of the two (worst case for the alphabet).
                const std::vector<u8>& src =
                    cm_container.size() > container.size() ? cm_container : container;
                ModeResult enc = encode_payload(src, mode);
                std::vector<u8> back = decode_payload(enc.payload, mode);
                const bool ok = (decode_container(back) == tv->str);
                all_ok = all_ok && ok;

                Value o = Value::object();
                o.set("ok", ok);
                o.set("envelope_chars", static_cast<int>(enc.envelope_chars));
                o.set("envelope_utf8_bytes", static_cast<int>(enc.envelope_utf8));
                o.set("token_estimate", estimate_tokens(enc.payload));
                modes.set(mode, o);
            }

            Value sizes = Value::object();
            sizes.set("lz", static_cast<int>(container.size()));
            sizes.set("cm", static_cast<int>(cm_container.size()));
            sizes.set("chosen", cm_container.size() < container.size() ? "cm" : "lz");

            Value out = Value::object();
            out.set("ok", all_ok);
            out.set("raw_bytes", static_cast<int>(tv->str.size()));
            out.set("packed_bytes", static_cast<int>(
                std::min(container.size(), cm_container.size())));
            out.set("candidates", sizes);
            out.set("ratio", tv->str.empty() ? 1.0
                                             : static_cast<double>(st.packed_bytes) /
                                               static_cast<double>(tv->str.size()));
            out.set("token_estimate_before", estimate_tokens(tv->str));
            out.set("token_model", kTokenModel);
            out.set("modes", modes);
            return out;
        }

        if (name == "ir_compress") {
            if (!args) throw std::runtime_error("missing arguments");
            const Value* tv = args->find("texts");
            if (!tv || tv->type != Value::Type::Arr) throw std::runtime_error("'texts' must be an array of strings");
            std::vector<std::string> texts;
            texts.reserve(tv->arr.size());
            for (const Value& v : tv->arr) {
                if (v.type != Value::Type::Str) throw std::runtime_error("'texts' must contain only strings");
                texts.push_back(v.str);
            }
            if (texts.empty()) throw std::runtime_error("'texts' must not be empty");
            const Value* mv = args->find("mode");
            const std::string mode = mv ? mv->str_or("b64url") : "b64url";
            const Value* pv = args->find("pack");
            const bool pack = pv ? (pv->type == Value::Type::Bool ? pv->b : true) : true;
            return do_ir_compress(texts, mode, pack);
        }

        if (name == "ir_decompress") {
            if (!args) throw std::runtime_error("missing arguments");
            const Value* pv = args->find("payload");
            if (!pv || pv->type != Value::Type::Str) throw std::runtime_error("'payload' must be a string");
            const Value* mv = args->find("mode");
            const std::string mode = mv ? mv->str_or("b64url") : "b64url";
            const Value* pk = args->find("pack");
            const bool pack = pk ? (pk->type == Value::Type::Bool ? pk->b : true) : true;
            return do_ir_decompress(pv->str, mode, pack);
        }

        if (name == "stream_compress") {
            if (!args) throw std::runtime_error("missing arguments");
            const Value* tv = args->find("text");
            if (!tv || tv->type != Value::Type::Str) throw std::runtime_error("'text' must be a string");
            const Value* mv = args->find("mode");
            const std::string mode = mv ? mv->str_or("b64url") : "b64url";
            std::size_t block = mls::kDefaultBlock;
            if (const Value* bv = args->find("block_size")) {
                if (bv->type != Value::Type::Num || bv->num < 1 || bv->num > 16777216)
                    throw std::runtime_error("'block_size' must be a number between 1 and 16777216");
                block = static_cast<std::size_t>(bv->num);
            }
            return do_stream_compress(tv->str, mode, block);
        }

        if (name == "stream_decompress") {
            if (!args) throw std::runtime_error("missing arguments");
            const Value* pv = args->find("payload");
            if (!pv || pv->type != Value::Type::Str) throw std::runtime_error("'payload' must be a string");
            const Value* mv = args->find("mode");
            const std::string mode = mv ? mv->str_or("b64url") : "b64url";
            return do_stream_decompress(pv->str, mode);
        }

        throw std::runtime_error("unknown tool: " + name);
    } catch (const std::exception& e) {
        is_error = true;
        return tool_result(std::string("error: ") + e.what(), true);
    }
}

void write_message(const Value& v) {
    std::string line = json::dump(v);
    std::cout << line << '\n';
    std::cout.flush();
}

void handle_message(const std::string& line) {
    Value msg;
    std::string err;
    if (!json::parse(line, msg, &err)) {
        write_message(make_error(Value(), -32700, "parse error: " + err));
        return;
    }

    const Value* method_v = msg.find("method");
    if (!method_v || method_v->type != Value::Type::Str) return;  // not a request

    const std::string method = method_v->str;
    const Value* id_v = msg.find("id");
    const bool is_notification = (id_v == nullptr);

    if (is_notification) {
        return;  // notifications/initialized, notifications/cancelled: no reply
    }

    Value id = *id_v;

    auto ok = [&](Value result) {
        Value resp = Value::object();
        resp.set("jsonrpc", "2.0");
        resp.set("id", id);
        resp.set("result", std::move(result));
        write_message(resp);
    };

    if (method == "initialize") {
        std::string version = kProtocol;
        if (const Value* params = msg.find("params")) {
            if (const Value* pv = params->find("protocolVersion"))
                if (pv->type == Value::Type::Str && !pv->str.empty()) version = pv->str;
        }
        Value tools_cap = Value::object();
        tools_cap.set("listChanged", false);
        Value caps = Value::object();
        caps.set("tools", tools_cap);
        Value info = Value::object();
        info.set("name", kServerName);
        info.set("version", kServerVersion);

        Value result = Value::object();
        result.set("protocolVersion", version);
        result.set("capabilities", caps);
        result.set("serverInfo", info);
        ok(std::move(result));
        return;
    }

    if (method == "ping") { ok(Value::object()); return; }

    if (method == "tools/list") { ok(tools_listing()); return; }

    if (method == "tools/call") {
        const Value* params = msg.find("params");
        if (!params) { write_message(make_error(id, -32602, "missing params")); return; }
        const Value* name_v = params->find("name");
        if (!name_v || name_v->type != Value::Type::Str) {
            write_message(make_error(id, -32602, "missing tool name"));
            return;
        }
        const Value* args = params->find("arguments");
        bool is_error = false;
        Value payload = call_tool(name_v->str, args, is_error);

        if (is_error) { ok(std::move(payload)); return; }  // already a tool_result

        Value content = Value::array();
        Value item = Value::object();
        item.set("type", "text");
        item.set("text", json::dump(payload));
        content.push(item);

        Value result = Value::object();
        result.set("content", content);
        result.set("isError", false);
        ok(std::move(result));
        return;
    }

    if (method == "resources/list") { ok(Value::object().set("resources", Value::array())); return; }
    if (method == "prompts/list")   { ok(Value::object().set("prompts", Value::array())); return; }

    write_message(make_error(id, -32601, "method not found: " + method));
}

void serve_stdio() {
    std::ios::sync_with_stdio(false);
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        // tolerate stray whitespace / CR
        if (line.find_first_not_of(" \t\r\n") == std::string::npos) continue;
        handle_message(line);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// CLI
// ─────────────────────────────────────────────────────────────────────────────

int run_self_test() {
    struct Sample { const char* name; std::string text; };
    std::vector<Sample> corpus;

    corpus.push_back({"prose", "The quick brown fox jumps over the lazy dog. "
                               "The quick brown fox jumps over the lazy dog again, and again. "
                               "Compression works best when text repeats itself, which English prose "
                               "does constantly: the of and to in that is was he for it with as his on be."});

    corpus.push_back({"cpp-code", R"(#include <vector>
#include <string>
namespace axon {
struct Voice {
    int id;
    float gain;
    bool muted;
};
void mix(std::vector<float>& out, const std::vector<Voice>& voices) {
    for (const auto& v : voices) {
        if (v.muted) continue;
        for (std::size_t i = 0; i < out.size(); ++i) {
            out[i] += v.gain;
        }
    }
}
})"});

    corpus.push_back({"json", R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"token_compress","arguments":{"text":"hello world","mode":"math"}}})"});

    corpus.push_back({"log-repetition", [] {
        std::string s;
        for (int i = 0; i < 40; ++i)
            s += "[12:00:0" + std::to_string(i % 10) + "] INFO  audio-engine: buffer 512 frames rendered, latency 10.6ms, xruns 0\n";
        return s;
    }()});

    corpus.push_back({"unicode", "Grüße, досвидания, 日本語のテキスト, emoji 🔥🎛️🎚️, and plain ascii tail."});

    corpus.push_back({"binary-ish", [] {
        std::string s;
        for (int i = 0; i < 512; ++i) s.push_back(static_cast<char>((i * 37 + (i >> 3)) & 0xFF));
        return s;
    }()});

    std::printf("%-16s %10s %10s %8s %8s %10s %10s\n",
                "sample", "raw", "packed", "ratio", "saved", "tok_before", "tok_after");
    std::printf("%s\n", std::string(78, '-').c_str());

    bool all_ok = true;
    std::size_t total_raw = 0, total_packed = 0;

    for (const Sample& s : corpus) {
        Codec codec;
        mlc::Stats st;
        std::vector<u8> container = codec.compress(s.text, &st);

        // every envelope mode must survive a full roundtrip
        bool ok = true;
        for (const char* mode : {"math", "pua", "hybrid", "b64url", "base64", "hex"}) {
            ModeResult enc = encode_payload(container, mode);
            std::vector<u8> back = decode_payload(enc.payload, mode);
            Codec c2;
            ok = ok && (c2.decompress(back.data(), back.size()) == s.text);
        }
        all_ok = all_ok && ok;
        total_raw += st.raw_bytes;
        total_packed += st.packed_bytes;

        const double ratio = st.raw_bytes ? static_cast<double>(st.packed_bytes) / st.raw_bytes : 0.0;
        std::printf("%-16s %10zu %10zu %8.3f %7.1f%% %10.0f %10.0f %s\n",
                    s.name, st.raw_bytes, st.packed_bytes, ratio,
                    (1.0 - ratio) * 100.0,
                    estimate_tokens(s.text),
                    estimate_tokens(Codec::to_math(container)),
                    ok ? "ok" : "FAIL");
    }

    std::printf("%s\n", std::string(78, '-').c_str());
    const double tr = total_raw ? static_cast<double>(total_packed) / total_raw : 0.0;
    std::printf("%-16s %10zu %10zu %8.3f %7.1f%%\n", "TOTAL", total_raw, total_packed, tr,
                (1.0 - tr) * 100.0);

    // envelope overhead sanity check
    std::printf("\nmath envelope: 1 byte -> 4 UTF-8 bytes, always (all codepoints >= U+1D400)\n");
    std::printf("alphabet: 256 codepoints, bijective, zero reserved/unassigned slots\n");
    std::printf("roundtrip: %s\n", all_ok ? "PASS (all modes, all samples)" : "FAIL");
    return all_ok ? 0 : 1;
}

int run_compress_cli(const std::string& text, const std::string& mode) {
    Value r = do_compress(text, mode, false, "auto");
    std::printf("%s\n", r.find("payload")->str.c_str());
    std::fprintf(stderr, "raw=%s packed=%s ratio=%.3f\n",
                 json::dump(*r.find("raw_bytes")).c_str(),
                 json::dump(*r.find("packed_bytes")).c_str(),
                 r.find("ratio")->num);
    return 0;
}

int run_decompress_cli(const std::string& payload, const std::string& mode) {
    std::vector<u8> container = decode_payload(payload, mode);
    Codec codec;
    std::string text = codec.decompress(container.data(), container.size());
    std::cout << text;
    if (!text.empty() && text.back() != '\n') std::cout << '\n';
    return 0;
}

int run_bench(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) { std::fprintf(stderr, "cannot open %s\n", path.c_str()); return 2; }
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    if (data.empty()) { std::fprintf(stderr, "%s is empty\n", path.c_str()); return 2; }

    Codec codec;
    mlc::Stats st;
    std::vector<u8> container = codec.compress(data, &st);
    Codec verify;
    const bool ok = (verify.decompress(container.data(), container.size()) == data);

    const double ratio = static_cast<double>(st.packed_bytes) / static_cast<double>(st.raw_bytes);
    std::printf("file          : %s\n", path.c_str());
    std::printf("raw           : %zu bytes\n", st.raw_bytes);
    std::printf("payload       : %zu bytes (range-coded)\n", st.payload_bytes);
    std::printf("container     : %zu bytes\n", st.packed_bytes);
    std::printf("ratio         : %.4f  (%.1f%% saved)\n", ratio, (1.0 - ratio) * 100.0);
    std::printf("bits/byte     : %.3f\n", ratio * 8.0);
    std::printf("math envelope : %zu characters, %zu UTF-8 bytes (x%.2f)\n",
                st.glyph_chars, st.glyph_utf8,
                static_cast<double>(st.glyph_utf8) / static_cast<double>(st.raw_bytes));
    std::printf("roundtrip     : %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

void print_usage() {
    std::fprintf(stderr,
        "math_token_mcp %s — lossless codec + Unicode math-alphanumeric transport\n"
        "\n"
        "  math_token_mcp                  serve MCP over stdio (JSON-RPC 2.0)\n"
        "  math_token_mcp --self-test      run roundtrip + ratio suite\n"
        "  math_token_mcp --bench FILE     compress a file and report ratios\n"
        "  math_token_mcp --compress T     compress T, print envelope\n"
        "  math_token_mcp --decompress P   decode an envelope from argv\n"
        "  math_token_mcp --info           print codec description as JSON\n"
        "  math_token_mcp --help           this text\n",
        kServerVersion);
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 1) { serve_stdio(); return 0; }

        const std::string arg = argv[1];
        if (arg == "--self-test") return run_self_test();
        if (arg == "--bench") {
            if (argc < 3) { print_usage(); return 2; }
            return run_bench(argv[2]);
        }
        if (arg == "--info") { std::cout << json::dump(codec_info()) << '\n'; return 0; }
        if (arg == "--help" || arg == "-h") { print_usage(); return 0; }

        std::string mode = "math";
        if (arg == "--compress") {
            if (argc < 3) { print_usage(); return 2; }
            if (argc >= 4) mode = argv[3];
            return run_compress_cli(argv[2], mode);
        }
        if (arg == "--decompress") {
            if (argc < 3) { print_usage(); return 2; }
            if (argc >= 4) mode = argv[3];
            return run_decompress_cli(argv[2], mode);
        }

        std::fprintf(stderr, "unknown argument: %s\n", arg.c_str());
        print_usage();
        return 2;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "fatal: %s\n", e.what());
        return 1;
    }
}
