// test_stream.cpp — streaming invariants, including one-byte-at-a-time feeding.
#include "stream_codec.hpp"
#include <cstdio>
#include <random>
#include <string>

static bool one_shot(const std::string& s, std::size_t block) {
    const auto packed = mls::compress(s, block);
    return mls::decompress(packed) == s;
}

static bool incremental(const std::string& s, std::size_t block, std::size_t chunk) {
    mls::Encoder enc(block);
    std::vector<mlc::u8> wire = enc.header();
    for (std::size_t i = 0; i < s.size(); i += chunk)
        enc.push(s.data() + i, std::min(chunk, s.size() - i), wire);
    enc.finish(wire);

    mls::Decoder dec;
    std::string out;
    for (std::size_t i = 0; i < wire.size(); i += chunk)
        if (!dec.push(wire.data() + i, std::min(chunk, wire.size() - i), out)) return false;
    return dec.complete() && out == s;
}

int main() {
    std::mt19937_64 rng(12345);
    int failures = 0;

    std::string text;
    for (int i = 0; i < 400; ++i)
        text += "line " + std::to_string(i) + ": alpha = beta + gamma * " + std::to_string(i * 7 % 13) + "\n";

    std::string random;
    for (int i = 0; i < 5000; ++i) random.push_back(static_cast<char>(rng() & 0xFF));

    const std::string cases[] = {"", "a", "ab", text, random,
                                 std::string(20000, 'x')};

    for (const std::string& c : cases) {
        for (std::size_t block : {7u, 64u, 1024u, 65536u}) {
            if (!one_shot(c, block)) { std::printf("FAIL one_shot size=%zu block=%zu\n", c.size(), block); ++failures; }
            if (!incremental(c, block, 1)) { std::printf("FAIL incremental1 size=%zu block=%zu\n", c.size(), block); ++failures; }
            if (!incremental(c, block, 13)) { std::printf("FAIL incremental13 size=%zu block=%zu\n", c.size(), block); ++failures; }
        }
    }

    // truncation must be detected, not silently accepted
    const auto packed = mls::compress(text, 256);
    for (std::size_t cut : {std::size_t(0), packed.size() / 2, packed.size() - 1}) {
        mls::Decoder dec;
        std::string out;
        dec.push(packed.data(), cut, out);
        if (dec.complete()) { std::printf("FAIL truncation accepted at %zu\n", cut); ++failures; }
    }

    // corruption must be rejected (not necessarily at the same byte, but not silently)
    bool rejected = false;
    for (int trial = 0; trial < 50 && !rejected; ++trial) {
        auto bad = packed;
        bad[bad.size() / 2] ^= 0x5A;
        try {
            mls::decompress(bad);
        } catch (...) {
            rejected = true;
        }
        // a corrupt block that still decodes to a wrong size throws inside; if it
        // decodes cleanly the size check catches it. Either way it must throw.
    }
    if (!rejected) { std::printf("FAIL corruption not detected\n"); ++failures; }

    // ratio penalty vs whole-buffer compression, measured
    mlc::Codec whole;
    const auto whole_packed = whole.compress(text);
    for (std::size_t block : {1024u, 4096u, 65536u}) {
        mls::StreamStats st;
        const auto p = mls::compress(text, block, &st);
        std::printf("text=%zu block=%6zu streamed=%zu whole=%zu penalty=%+.2f%% blocks=%zu\n",
                    text.size(), block, p.size(), whole_packed.size(),
                    100.0 * ((double)p.size() / (double)whole_packed.size() - 1.0), st.blocks);
    }

    std::printf("%s (%d failures)\n", failures ? "STREAM TESTS FAILED" : "STREAM TESTS PASSED", failures);
    return failures ? 1 : 0;
}
