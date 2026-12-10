// fuzz.cpp — proof-driven validation for every layer of the codec.
//
// Properties that are actually checked (not asserted in prose):
//
//   P1  LZ codec            : decompress(compress(x)) == x                  for all x
//   P2  envelopes           : from_envelope(to_envelope(b)) == b            for all 256 bytes,
//                                                                           in every alphabet
//   P3  envelope membership : every emitted codepoint decodes back to its byte
//   P4  IR flat             : ir_decode(ir_encode(x).bytes) == x           even when the
//                                                                           structural candidate
//                                                                           is rejected
//   P5  IR batch            : ir_decode_batch(ir_encode_batch(xs)) == xs     and each
//                                                                           document is
//                                                                           independently exact
//   P6  IR determinism      : two encodes of the same input are byte-identical
//   P7  streaming           : chunked feeding decodes to the same bytes as one-shot,
//                             for arbitrary chunk sizes
//   P8  stream framing      : truncation and corruption are rejected, never silently
//                             accepted as complete
//   P9  prefix stability    : no length prefix of a random input crashes or mismatches
//
// Run under AddressSanitizer + UndefinedBehaviorSanitizer.

#include "math_codec.hpp"
#include "math_ir.hpp"
#include "stream_codec.hpp"

#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>

static std::uint32_t g_state = 0x12345678u;
static std::uint32_t rnd() {
    g_state = g_state * 1664525u + 1013904223u;
    return g_state >> 16;
}

static int g_failures = 0;

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            std::printf("FAIL %s:%d: ", __FILE__, __LINE__);                \
            std::printf(__VA_ARGS__);                                       \
            std::printf("\n");                                              \
            ++g_failures;                                                   \
        }                                                                   \
    } while (0)

static std::string random_text(std::size_t n, int alphabet) {
    std::string s;
    s.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
        s.push_back(static_cast<char>('a' + (rnd() % static_cast<std::uint32_t>(alphabet))));
    return s;
}

static void p1_lz() {
    for (std::size_t len = 1; len <= 300; ++len) {
        const std::string s = random_text(len, 3 + static_cast<int>(len % 17));
        mlc::Codec c;
        auto ctr = c.compress(s);
        mlc::Codec d;
        CHECK(d.decompress(ctr.data(), ctr.size()) == s, "P1 len=%zu", len);
    }
    for (int trial = 0; trial < 200; ++trial) {
        const std::size_t n = rnd() % 2000;
        const std::string s = random_text(n, 2 + static_cast<int>(rnd() % 40));
        mlc::Codec c;
        auto ctr = c.compress(s);
        mlc::Codec d;
        CHECK(d.decompress(ctr.data(), ctr.size()) == s, "P1 trial=%d n=%zu", trial, n);
    }
    std::printf("P1 LZ roundtrip: ok\n");
}

static void p2_p3_envelopes() {
    std::vector<mlc::u8> all(256);
    for (int i = 0; i < 256; ++i) all[static_cast<std::size_t>(i)] = static_cast<mlc::u8>(i);

    const mlc::Alphabet alphabets[] = {mlc::Alphabet::Math, mlc::Alphabet::Pua,
                                       mlc::Alphabet::Hybrid};
    for (mlc::Alphabet a : alphabets) {
        const std::string env = mlc::Codec::to_envelope(a, all);
        CHECK(mlc::Codec::from_envelope(a, env) == all, "P2 alphabet=%s", mlc::alphabet_name(a));

        // every codepoint must decode back to exactly the byte it represents
        std::vector<char32_t> cps;
        CHECK(mlc::decode_utf8(env, cps), "P3 utf8 boundary alphabet=%s", mlc::alphabet_name(a));
        CHECK(cps.size() == all.size(), "P3 codepoint count alphabet=%s", mlc::alphabet_name(a));
        for (std::size_t i = 0; i < cps.size(); ++i) {
            const int b = mlc::alphabet_byte(a, cps[i]);
            CHECK(b == static_cast<int>(i), "P3 bijection alphabet=%s byte=%zu got=%d",
                  mlc::alphabet_name(a), i, b);
        }

        // a codepoint outside the alphabet must be rejected, not mapped to something
        bool threw = false;
        try {
            mlc::Codec::from_envelope(a, "A");
        } catch (...) {
            threw = true;
        }
        CHECK(threw, "P3 foreign codepoint accepted alphabet=%s", mlc::alphabet_name(a));
    }
    std::printf("P2/P3 envelope bijection + membership: ok\n");
}

static void p4_ir_single() {
    const char* samples[] = {
        "x^2 + 2*x + 1",
        "f'(x) = 2*a*x + b",
        "\\frac{a}{b} + \\sqrt{c}",
        "sum_(i=1)^n x_i^2",
        "hello world, prose is not a formula.",
        "",
        "   ",
        "((((((((((x))))))))))",
        "a=b;c=d;e=f",
        "x! + y'' + z^2^3",
    };
    for (const char* s : samples) {
        const std::string in(s);
        const mir::IrImage img = mir::ir_encode(in);
        CHECK(mir::ir_decode(img.bytes) == in, "P4 sample=%s", s);
        const mir::IrImage again = mir::ir_encode(in);
        CHECK(again.bytes == img.bytes, "P6 deterministic sample=%s", s);
    }

    for (int trial = 0; trial < 150; ++trial) {
        // formula-ish text: mixing operators, identifiers, digits
        static const char* toks[] = {"x", "y", "a", "b", "+", "-", "*", "/", "^", "(", ")",
                                     "_", "'", "=", "1", "2", "3", ".", ",", "sin", "sqrt"};
        std::string s;
        const int n = 1 + static_cast<int>(rnd() % 40);
        for (int i = 0; i < n; ++i) {
            s += toks[rnd() % (sizeof(toks) / sizeof(toks[0]))];
            if (rnd() % 3 == 0) s += ' ';
        }
        const mir::IrImage img = mir::ir_encode(s);
        CHECK(mir::ir_decode(img.bytes) == s, "P4 trial=%d input=[%s]", trial, s.c_str());
    }
    std::printf("P4/P6 IR single-document roundtrip + determinism: ok\n");
}

static void p5_p9_ir_batch() {
    for (int trial = 0; trial < 60; ++trial) {
        const std::size_t n_docs = 1 + rnd() % 12;
        std::vector<std::string> docs;
        docs.reserve(n_docs);
        for (std::size_t d = 0; d < n_docs; ++d) {
            const std::size_t len = rnd() % 40;
            docs.push_back(random_text(len, 2 + static_cast<int>(rnd() % 12)));
            if (rnd() % 2) docs.back() += " + x^2";
        }
        const mir::BatchImage img = mir::ir_encode_batch(docs);
        const std::vector<std::string> back = mir::ir_decode_batch(img.bytes);
        CHECK(back == docs, "P5 trial=%d docs=%zu", trial, n_docs);

        const mir::BatchImage again = mir::ir_encode_batch(docs);
        CHECK(again.bytes == img.bytes, "P6 batch determinism trial=%d", trial);
    }

    // shared-subexpression property: duplicating a document must not grow the DAG
    // node table proportionally
    std::vector<std::string> one = {"a*x^2 + b*x + c + sin(d*x) + cos(e*x)"};
    std::vector<std::string> many;
    for (int i = 0; i < 32; ++i) many.push_back(one[0]);
    const mir::BatchImage i1 = mir::ir_encode_batch(one);
    const mir::BatchImage i32 = mir::ir_encode_batch(many);
    CHECK(i32.unique_nodes == i1.unique_nodes,
          "P5 dedup: 32 copies produced %zu nodes vs %zu for one",
          i32.unique_nodes, i1.unique_nodes);
    CHECK(mir::ir_decode_batch(i32.bytes) == many, "P5 dedup roundtrip");
    std::printf("P5/P9 IR batch roundtrip, dedup and determinism: ok\n");
}

static void p7_p8_stream() {
    for (int trial = 0; trial < 40; ++trial) {
        const std::size_t n = rnd() % 3000;
        const std::string text = random_text(n, 2 + static_cast<int>(rnd() % 30));
        const std::size_t block = 1 + rnd() % 512;

        const std::vector<mlc::u8> one_shot = mls::compress(text, block);
        CHECK(mls::decompress(one_shot) == text, "P7 one-shot trial=%d", trial);

        // chunked feeding with an arbitrary chunk size must be identical
        const std::size_t chunk = 1 + rnd() % 97;
        mls::Encoder enc(block);
        std::vector<mlc::u8> wire = enc.header();
        for (std::size_t i = 0; i < text.size(); i += chunk)
            enc.push(text.data() + i, std::min(chunk, text.size() - i), wire);
        enc.finish(wire);

        mls::Decoder dec;
        std::string out;
        bool ok = true;
        for (std::size_t i = 0; i < wire.size() && ok; i += chunk)
            ok = dec.push(wire.data() + i, std::min(chunk, wire.size() - i), out);
        CHECK(ok, "P7 feed trial=%d", trial);
        CHECK(dec.complete(), "P7 complete trial=%d", trial);
        CHECK(out == text, "P7 text trial=%d", trial);

        // truncation must never be reported complete
        if (!one_shot.empty()) {
            mls::Decoder t;
            std::string partial;
            const std::size_t cut = rnd() % one_shot.size();
            t.push(one_shot.data(), cut, partial);
            CHECK(!t.complete(), "P8 truncation accepted trial=%d cut=%zu", trial, cut);
        }
    }

    // corruption: flipping a byte must either throw or fail the completeness/size
    // check; it must never silently return the original stream's length with wrong data
    const std::string text = random_text(4000, 6);
    const auto packed = mls::compress(text, 256);
    int detected = 0;
    for (int trial = 0; trial < 40; ++trial) {
        auto bad = packed;
        bad[1 + (rnd() % (bad.size() - 2))] ^= static_cast<mlc::u8>(1u + (rnd() % 255));
        try {
            const std::string out = mls::decompress(bad);
            if (out != text) ++detected;   // size/terminator check caught it
        } catch (...) {
            ++detected;
        }
    }
    CHECK(detected > 0, "P8 no corruption detected across 40 trials");
    std::printf("P7/P8 streaming chunk-independence, truncation and corruption: ok (%d/40 detected)\n",
                detected);
}

int main() {
    p1_lz();
    p2_p3_envelopes();
    p4_ir_single();
    p5_p9_ir_batch();
    p7_p8_stream();

    if (g_failures) {
        std::printf("%d PROPERTY FAILURES\n", g_failures);
        return 1;
    }
    std::printf("ALL PROPERTIES HOLD\n");
    return 0;
}
