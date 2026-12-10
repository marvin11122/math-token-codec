// bench_far.cpp — where a global shared dictionary can beat a 32 KiB LZ window.
//
// The corpus is two halves. The second half repeats the first half's formulas
// with one coefficient changed and is placed far beyond LZ's 32 KiB window, so
// the window cannot reference the originals no matter how identical they are.
// A global DAG dictionary is not distance-limited, so it can.
#include "math_ir.hpp"
#include "math_codec.hpp"
#include <cstdio>
#include <string>
#include <vector>

static std::vector<std::string> build(int per_half) {
    static const char* base[] = {
        "alpha(x) = a*x^3 + b*x^2 + c*x + d",
        "beta(x)  = sin(a*x) + cos(b*x) - exp(c*x)",
        "gamma(x) = (a*x^2 + b*x + c)/(d*x^3 + e*x^2 + f*x + g)",
        "delta(x) = sqrt(a*x^2 + b*x + c) - log(d*x + e)",
        "eps(x)   = sum_(i=0)^n (a_i*x^i)/(1 + b_i*x^i)",
        "zeta(x)  = int_0^x (a*t^2 + b*t + c) dt",
    };
    std::vector<std::string> first;
    for (int i = 0; i < per_half; ++i) {
        std::string s = base[i % 6];
        const char k = static_cast<char>('a' + (i % 5));
        for (char& ch : s) if (ch == 'a') ch = k;
        first.push_back(s);
    }

    std::vector<std::string> out = first;

    // Filler with no formula structure, long enough to push `first` beyond the
    // LZ window before the repeat appears.
    for (int i = 0; i < per_half; ++i) {
        out.push_back("note_" + std::to_string(i) + " = (row " + std::to_string(i * 7919 % 100003) +
                      ", value " + std::to_string(i * 104729 % 999983) + ", tag t" +
                      std::to_string(i * 31 % 997) + ")");
    }

    for (const std::string& s : first) out.push_back(s);
    return out;
}

int main(int argc, char** argv) {
    const int per_half = (argc > 1) ? std::atoi(argv[1]) : 400;
    std::vector<std::string> docs = build(per_half);

    std::string joined;
    for (const auto& d : docs) { joined += d; joined += '\n'; }

    mlc::Codec c1; mlc::Stats st1;
    auto lz_raw = c1.compress(joined, &st1);

    auto img = mir::ir_encode_batch(docs);
    mlc::Codec c2;
    auto lz_ir = c2.compress(std::string(img.bytes.begin(), img.bytes.end()));

    mlc::Codec d1;
    bool ok1 = (d1.decompress(lz_raw.data(), lz_raw.size()) == joined);
    mlc::Codec d2;
    auto back2 = d2.decompress(lz_ir.data(), lz_ir.size());
    bool ok2 = (mir::ir_decode_batch(std::vector<mlc::u8>(back2.begin(), back2.end())) == docs);

    const double first_half = (double)joined.size() / 2.0;
    std::printf("docs=%zu raw=%zu (half-row %.0f bytes, 32 KiB window=%s)\n",
                docs.size(), joined.size(), first_half,
                joined.size() > 2 * 32768 ? "exceeded" : "NOT exceeded");
    std::printf("plain LZ   : %5zu bytes\n", lz_raw.size());
    std::printf("IR (raw)   : %5zu bytes  dag=%d nodes=%zu\n",
                img.bytes.size(), (int)img.structural, img.unique_nodes);
    std::printf("IR + LZ    : %5zu bytes\n", lz_ir.size());
    std::printf("IR+LZ vs LZ: %+.1f%%   rt=%s\n",
                100.0 * ((double)lz_ir.size() / (double)lz_raw.size() - 1.0),
                (ok1 && ok2) ? "OK" : "FAIL");
    return (ok1 && ok2) ? 0 : 1;
}
