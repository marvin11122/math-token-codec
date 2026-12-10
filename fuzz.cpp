#include "math_codec.hpp"
#include <cstdio>
#include <string>

int main() {
    // Bisect: find the shortest prefix/suffix that fails to roundtrip.
    const std::string base =
        "The quick brown fox jumps over the lazy dog. "
        "The quick brown fox jumps over the lazy dog again. "
        "Compression works best when text repeats itself.";

    for (std::size_t len = 1; len <= base.size(); ++len) {
        const std::string s = base.substr(0, len);
        try {
            mlc::Codec c;
            auto ctr = c.compress(s);
            mlc::Codec d;
            std::string back = d.decompress(ctr.data(), ctr.size());
            if (back != s) {
                std::printf("MISMATCH at len=%zu\n  in : [%s]\n  out: [%s]\n",
                            len, s.c_str(), back.c_str());
                return 1;
            }
        } catch (const std::exception& e) {
            std::printf("THROW at len=%zu: %s\n  input: [%s]\n", len, e.what(), s.c_str());
            return 1;
        }
    }
    std::printf("prefix sweep clean up to %zu bytes\n", base.size());

    // char sweep: every single byte value, and doubled pairs
    for (int v = 0; v < 256; ++v) {
        std::string s;
        for (int r = 0; r < 40; ++r) s.push_back(static_cast<char>(v));
        mlc::Codec c;
        auto ctr = c.compress(s);
        mlc::Codec d;
        if (d.decompress(ctr.data(), ctr.size()) != s) {
            std::printf("MISMATCH for repeated byte 0x%02x\n", v);
            return 1;
        }
    }
    std::printf("repeated-byte sweep clean\n");

    // random sweep with a fixed LCG so failures are reproducible
    std::uint32_t st = 12345;
    auto rnd = [&]() { st = st * 1664525u + 1013904223u; return st >> 16; };
    for (int trial = 0; trial < 300; ++trial) {
        const std::size_t n = 1 + (rnd() % 900);
        std::string s;
        s.reserve(n);
        const int alphabet = 2 + static_cast<int>(rnd() % 40);  // low alphabets force matches
        for (std::size_t i = 0; i < n; ++i) s.push_back(static_cast<char>('a' + (rnd() % alphabet)));
        mlc::Codec c;
        auto ctr = c.compress(s);
        mlc::Codec d;
        const std::string back = d.decompress(ctr.data(), ctr.size());
        if (back != s) {
            std::printf("MISMATCH trial=%d n=%zu alphabet=%d\n", trial, n, alphabet);
            std::printf("  in : %.120s\n  out: %.120s\n", s.c_str(), back.c_str());
            return 1;
        }
    }
    std::printf("random sweep clean (300 trials)\n");
    return 0;
}
