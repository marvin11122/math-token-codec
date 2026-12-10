// ─────────────────────────────────────────────────────────────────────────────
// cm.hpp — bitwise context-mixing coder (MCM1).
//
// Why this exists: LZ77 + a single adaptive model is a strong baseline on
// repetitive text, but it cannot exploit contexts that repeat without an exact
// match. A context mixer predicts every bit from several contexts at once and
// learns, per input, how much to trust each one.
//
// Model set: order-1,2,3,4,6 byte contexts, a long-range match model, and a
// per-match-state logistic mixer, finished with an SSE/APM stage.
//
// The constants below are not guesses; they come from a sweep over adaptation
// rate and mixer learning rate on four corpora (see bench_cm). The context cap
// of 2^15 keeps the transient allocation near 42 MB instead of 67 MB for a
// 40 KB input, at a measured cost of 0.06% in output size.
//
// Note on geometric algebra: a rotor-parameterised mixer was evaluated and is
// provably equivalent to free linear mixing here (rotations act transitively on
// the sphere, so w = r*R u ~R covers all of R^3). Cl(3,0) therefore adds no
// expressive power to this stage; ga.hpp keeps the algebra for exact work.
// ─────────────────────────────────────────────────────────────────────────────
#pragma once

#include "math_codec.hpp"

#include <array>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace cmc {

using mlc::u8;
using mlc::u16;
using mlc::u32;
using mlc::u64;

inline constexpr int kProbBits = 12;
inline constexpr int kProbOne = 1 << kProbBits;
inline constexpr int kStretchLimit = 2047;
inline constexpr int kInputs = 7;   // o1 o2 o3 o4 o6 match bias

struct Tables {
    std::array<std::int16_t, kProbOne> stretch{};
    std::array<std::uint16_t, 4096> squash{};
    std::array<std::int16_t, 256> stretch8{};

    Tables() {
        for (int i = 1; i < kProbOne; ++i) {
            const double p = static_cast<double>(i) / kProbOne;
            double v = std::log(p / (1.0 - p)) * 256.0;
            if (v > kStretchLimit) v = kStretchLimit;
            if (v < -kStretchLimit) v = -kStretchLimit;
            stretch[i] = static_cast<std::int16_t>(std::lround(v));
        }
        stretch[0] = -kStretchLimit;
        for (int i = 0; i < 4096; ++i) {
            const double x = (i - 2048) / 256.0;
            double p = 1.0 / (1.0 + std::exp(-x));
            int v = static_cast<int>(std::lround(p * kProbOne));
            if (v < 1) v = 1;
            if (v > kProbOne - 1) v = kProbOne - 1;
            squash[i] = static_cast<std::uint16_t>(v);
        }
        for (int i = 0; i < 256; ++i) {
            const double p = (i + 0.5) / 256.0;
            double v = std::log(p / (1.0 - p)) * 256.0;
            if (v > kStretchLimit) v = kStretchLimit;
            if (v < -kStretchLimit) v = -kStretchLimit;
            stretch8[i] = static_cast<std::int16_t>(std::lround(v));
        }
    }

    int sq(int s) const {
        int i = s + 2048;
        if (i < 0) i = 0;
        if (i > 4095) i = 4095;
        return squash[i];
    }
};

inline const Tables& tables() {
    static const Tables t;
    return t;
}

// 8-bit probability tables: 256 nodes per context, one byte each. Half the
// memory of 16-bit slots and a quarter of the cache lines touched.
struct P8 {
    std::vector<u8> t;
    std::size_t mask = 0;

    void init(std::size_t contexts) {
        std::size_t n = 1, bits = 0;
        while (n < contexts) { n <<= 1; ++bits; }
        t.assign(n * 256, 128);
        mask = n - 1;
    }
    u8& at(u32 ctx, u32 node) { return t[((ctx & mask) << 8) | node]; }
};

inline void adapt8(u8& p, unsigned bit, int rate) {
    if (bit == 0) p = static_cast<u8>(p + ((255 - p) >> rate));
    else          p = static_cast<u8>(p - (p >> rate));
}

struct Apm {
    std::vector<u16> t;
    int nctx = 1;

    void init(int contexts) {
        nctx = contexts;
        t.resize(static_cast<std::size_t>(contexts) * 33);
        for (int c = 0; c < contexts; ++c)
            for (int i = 0; i < 33; ++i)
                t[static_cast<std::size_t>(c) * 33 + i] =
                    static_cast<u16>(tables().sq((i - 16) * 128));
    }

    int refine(int ctx, int p) const {
        const int s = tables().stretch[p < 1 ? 1 : p];
        int idx = (s + 2048) >> 7;
        if (idx > 31) idx = 31;
        const int w = (s + 2048) & 127;
        const std::size_t base = static_cast<std::size_t>(ctx % nctx) * 33 + idx;
        const int a = t[base], b = t[base + 1];
        const int out = (a * (128 - w) + b * w) >> 7;
        return out < 1 ? 1 : (out >= kProbOne ? kProbOne - 1 : out);
    }

    void update(int ctx, int p, unsigned bit) {
        const int s = tables().stretch[p < 1 ? 1 : p];
        int idx = (s + 2048) >> 7;
        if (idx > 31) idx = 31;
        const std::size_t base = static_cast<std::size_t>(ctx % nctx) * 33 + idx;
        for (int k = 0; k < 2; ++k) {
            u16& v = t[base + k];
            if (bit == 0) v = static_cast<u16>(v + ((kProbOne - v) >> 6));
            else          v = static_cast<u16>(v - (v >> 6));
        }
    }
};

constexpr int kNodeCount = 256;

struct Model {
    P8 o1, o2, o3, o4, o6;
    Apm apm;
    std::vector<u32> tab;
    std::vector<u8> hist;
    float w[2][kInputs]{};

    u32 h2 = 0, h3 = 0, h4 = 0;
    u64 h6 = 0;
    u32 match_ptr = 0;
    u32 match_len = 0;

    void init(std::size_t n) {
        std::size_t b = 10;
        while ((std::size_t(1) << b) < n && b < 15) ++b;
        const std::size_t c = std::size_t(1) << b;
        o1.init(256);
        o2.init(65536);
        o3.init(c);
        o4.init(c);
        o6.init(c);
        apm.init(256);
        tab.assign(std::size_t(1) << 18, 0);
        hist.clear();
        hist.reserve(n + 8);
        for (auto& row : w)
            for (int i = 0; i < kInputs; ++i) row[i] = 0.0f;
        for (auto& row : w) {
            row[0] = 0.35f; row[1] = 0.30f; row[2] = 0.25f; row[3] = 0.20f; row[4] = 0.15f;
            row[5] = 0.40f; row[6] = 0.0f;
        }
    }

    static u32 hash_n(u32 h) {
        h ^= h >> 15;
        h *= 0x2C1B3C6Du;
        h ^= h >> 12;
        return h;
    }
};

// Context hashes must cover exactly the last n bytes. A rolling multiply that
// never drops old bytes hashes the whole prefix instead, so no context ever
// repeats and the match model can never engage. Keep the last bytes in shift
// registers and hash only those.
inline void advance_hashes(Model& m, u8 c) {
    m.h2 = ((m.h2 << 8) | c) & 0xFFFFu;
    m.h3 = ((m.h3 << 8) | c) & 0xFFFFFFu;
    m.h4 = (m.h4 << 8) | c;                       // exact last 4 bytes
    m.h6 = ((m.h6 << 8) | c) & 0xFFFFFFFFFFFFull; // exact last 6 bytes
}

inline void begin_match(Model& m, std::size_t i) {
    if (m.match_len == 0 && i >= 4) {
        const u32 cand = m.tab[Model::hash_n(m.h4) & ((1u << 18) - 1)];
        if (cand > 0 && cand < i) {
            m.match_ptr = cand;
            m.match_len = 4;
        }
    }
}

inline void finish_byte(Model& m, u8 byte, std::size_t i) {
    if (m.match_len > 0) {
        if (m.match_ptr < m.hist.size() && m.hist[m.match_ptr] == byte) {
            ++m.match_ptr;
            if (m.match_len < 60000) ++m.match_len;
        } else {
            m.match_len = 0;
        }
    }
    m.hist.push_back(byte);
    if (i >= 4) m.tab[Model::hash_n(m.h4) & ((1u << 18) - 1)] = static_cast<u32>(i);
}

struct State {
    u32 node = 1;
    int bitpos = 0;
    unsigned bit = 0;
    mlc::rc::Encoder* enc = nullptr;
    mlc::rc::Decoder* dec = nullptr;
};

template <class RC>
inline void process_bit(Model& m, RC& st, unsigned& bit_io, bool encode) {
    const Tables& tb = tables();
    const u32 node = st.node;
    const int sel = m.match_len > 0 ? 1 : 0;

    int s[kInputs];
    s[0] = tb.stretch8[m.o1.at(m.h2 & 0xFF, node)];
    s[1] = tb.stretch8[m.o2.at(m.h2, node)];
    s[2] = tb.stretch8[m.o3.at(Model::hash_n(m.h3), node)];
    s[3] = tb.stretch8[m.o4.at(Model::hash_n(m.h4), node)];
    s[4] = tb.stretch8[m.o6.at(Model::hash_n(static_cast<u32>(m.h6) ^ static_cast<u32>(m.h6 >> 32)), node)];

    int s_match = 0;
    if (m.match_len > 0 && m.match_ptr < m.hist.size()) {
        const u8 pred = m.hist[m.match_ptr];
        const int pb = (pred >> (7 - st.bitpos)) & 1;
        int strength = static_cast<int>(m.match_len) * 32;
        if (strength > 1400) strength = 1400;
        if (strength < 256) strength = 256;
        s_match = pb == 0 ? strength : -strength;
    }
    s[5] = s_match;
    s[6] = 192;

    int dot = 0;
    for (int i = 0; i < kInputs; ++i)
        dot += static_cast<int>(m.w[sel][i] * static_cast<float>(s[i]));
    int p_mix = tb.sq(dot);
    if (p_mix < 1) p_mix = 1;
    if (p_mix >= kProbOne) p_mix = kProbOne - 1;

    const int actx = (st.bitpos << 5) | (sel << 4) | static_cast<int>(m.h2 & 0x0F);
    const int p_final = m.apm.refine(actx, p_mix);

    const u32 q = static_cast<u32>((static_cast<unsigned long long>(p_final) *
                                   mlc::rc::kProbTotal) >> kProbBits);
    const u32 qs = q < 1 ? 1 : (q >= mlc::rc::kProbTotal ? mlc::rc::kProbTotal - 1 : q);

    if (encode) {
        st.enc->encode_bit_prob(qs, bit_io);
    } else {
        bit_io = st.dec->decode_bit_prob(qs);
    }

    const double e01 = (bit_io == 0 ? 1.0 : 0.0) - static_cast<double>(p_mix) / kProbOne;
    for (int i = 0; i < kInputs; ++i) {
        const double x = static_cast<double>(s[i]) / 256.0;
        m.w[sel][i] += static_cast<float>(6.4e-3 * e01 * x);
        if (m.w[sel][i] > 8.0f) m.w[sel][i] = 8.0f;
        if (m.w[sel][i] < -8.0f) m.w[sel][i] = -8.0f;
    }
    m.apm.update(actx, p_mix, bit_io);

    adapt8(m.o1.at(m.h2 & 0xFF, node), bit_io, 1);
    adapt8(m.o2.at(m.h2, node), bit_io, 1);
    adapt8(m.o3.at(Model::hash_n(m.h3), node), bit_io, 1);
    adapt8(m.o4.at(Model::hash_n(m.h4), node), bit_io, 1);
    adapt8(m.o6.at(Model::hash_n(static_cast<u32>(m.h6) ^ static_cast<u32>(m.h6 >> 32)), node), bit_io, 1);
}

// ── container ───────────────────────────────────────────────────────────────
inline void put_varint(std::vector<u8>& out, u64 v) {
    while (v >= 0x80) { out.push_back(static_cast<u8>(v) | 0x80); v >>= 7; }
    out.push_back(static_cast<u8>(v));
}

inline u64 get_varint(const u8*& p, const u8* end) {
    u64 v = 0;
    int shift = 0;
    while (p < end) {
        const u8 b = *p++;
        v |= static_cast<u64>(b & 0x7F) << shift;
        if ((b & 0x80) == 0) break;
        shift += 7;
    }
    return v;
}

inline std::vector<u8> compress(const std::string& text) {
    Model m;
    m.init(text.size());
    std::vector<u8> out;
    out.push_back('M'); out.push_back('C'); out.push_back('M'); out.push_back('1');
    put_varint(out, text.size());
    mlc::rc::Encoder enc(out);

    const u8* data = reinterpret_cast<const u8*>(text.data());
    for (std::size_t i = 0; i < text.size(); ++i) {
        begin_match(m, i);
        const u8 c = data[i];
        State st;
        st.enc = &enc;
        for (int b = 7; b >= 0; --b) {
            st.bitpos = 7 - b;
            unsigned bit = (c >> b) & 1u;
            process_bit(m, st, bit, true);
            st.node = (st.node << 1) | ((c >> b) & 1u);
        }
        finish_byte(m, c, i);
        advance_hashes(m, c);
    }
    enc.finish();
    return out;
}

inline std::string decompress(const u8* data, std::size_t size) {
    const u8* p = data;
    const u8* end = data + size;
    if (size < 4 || std::memcmp(p, "MCM1", 4) != 0)
        throw std::runtime_error("not an MCM1 container");
    p += 4;
    const u64 n = get_varint(p, end);
    if (n > (u64(1) << 32)) throw std::runtime_error("MCM1: implausible size");

    Model m;
    m.init(static_cast<std::size_t>(n));
    mlc::rc::Decoder dec(p, static_cast<std::size_t>(end - p));
    std::string out;
    out.reserve(static_cast<std::size_t>(n));

    for (u64 i = 0; i < n; ++i) {
        begin_match(m, static_cast<std::size_t>(i));
        State st;
        st.dec = &dec;
        unsigned c = 0;
        for (int b = 7; b >= 0; --b) {
            st.bitpos = 7 - b;
            unsigned bit = 0;
            process_bit(m, st, bit, false);
            c = (c << 1) | bit;
            st.node = (st.node << 1) | bit;
        }
        const u8 byte = static_cast<u8>(c);
        finish_byte(m, byte, static_cast<std::size_t>(i));
        advance_hashes(m, byte);
        out.push_back(static_cast<char>(byte));
    }
    return out;
}

}  // namespace cmc
