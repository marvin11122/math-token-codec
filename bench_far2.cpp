// bench_far2.cpp — the distance case, constructed adversarially and honestly.
//
// Two identical halves separated by an incompressible block larger than the LZ
// window. The plain codec cannot reference the first half from the second, so it
// must pay for the repeat again. A global DAG dictionary is distance-independent
// and references it. This is the one regime where the shared dictionary must win;
// measuring it is the only way to know whether it actually does.
#include "math_ir.hpp"
#include "math_codec.hpp"
#include <cstdio>
#include <random>
#include <string>
#include <vector>

static std::vector<std::string> half(int n) {
    static const char* base[] = {
        "alpha(x) = a*x^3 + b*x^2 + c*x + d + sin(a*x)",
        "beta(x)  = (a*x^2 + b*x + c)/(d*x^3 + e*x^2 + f*x + g)",
        "gamma(x) = sqrt(a*x^2 + b*x + c) - log(d*x + e) + cos(f*x)",
        "delta(x) = sum_(i=0)^n (a_i*x^i)/(1 + b_i*x^i) + int_0^x exp(a*t) dt",
        "eps(x)   = (a*x + b)*(c*x + d)/((e*x + f)*(g*x + h)) + tan(a*x)",
        "zeta(x)  = x^a + a^x + a^x^2 + factorial(a) + gamma(a) + erf(a)",
    };
    std::vector<std::string> out;
    for (int i = 0; i < n; ++i) {
        std::string s = base[i % 6];
        const char k = static_cast<char>('a' + (i % 5));
        for (char& ch : s) if (ch == 'a') ch = k;
        out.push_back(s);
    }
    return out;
}

int main(int argc, char** argv) {
    const int per_half = (argc > 1) ? std::atoi(argv[1]) : 400;
    const int filler_docs = (argc > 2) ? std::atoi(argv[2]) : 400;

    const std::vector<std::string> A = half(per_half);
    std::vector<std::string> docs = A;

    std::mt19937_64 rng(0xC0FFEEULL);
    std::string filler;
    for (int i = 0; i < filler_docs; ++i) {
        std::string s;
        for (int j = 0; j < 24; ++j) {
            char buf[32];
            std::snprintf(buf, sizeof buf, "%016llx", (unsigned long long)rng());
            s += buf;
        }
        filler += s;
        docs.push_back(s);
    }
    const std::size_t filler_start = docs.size();   // marker, unused
    (void)filler_start;
    for (const std::string& s : A) docs.push_back(s);

    std::string joined;
    for (const auto& d : docs) { joined += d; joined += '\n'; }

    mlc::Codec c1;
    auto lz_raw = c1.compress(joined);

    auto img = mir::ir_encode_batch(docs);
    mlc::Codec c2;
    auto lz_ir = c2.compress(std::string(img.bytes.begin(), img.bytes.end()));

    mlc::Codec d1;
    const bool ok1 = (d1.decompress(lz_raw.data(), lz_raw.size()) == joined);
    mlc::Codec d2;
    auto back2 = d2.decompress(lz_ir.data(), lz_ir.size());
    const bool ok2 = (mir::ir_decode_batch(std::vector<mlc::u8>(back2.begin(), back2.end())) == docs);

    std::printf("docs=%zu raw=%zu  filler=%zu bytes (>32KiB window: %s)\n",
                docs.size(), joined.size(), filler.size(),
                filler.size() > 32768 ? "yes" : "no");
    std::printf("plain LZ : %6zu bytes  ratio=%.4f\n", lz_raw.size(), (double)lz_raw.size() / joined.size());
    std::printf("IR raw   : %6zu bytes  dag=%d nodes=%zu refs=%zu\n",
                img.bytes.size(), (int)img.structural, img.unique_nodes, img.node_refs);
    std::printf("IR + LZ  : %6zu bytes  ratio=%.4f\n", lz_ir.size(), (double)lz_ir.size() / joined.size());
    std::printf("verdict  : IR+LZ %s plain LZ by %.1f%%   rt=%s\n",
                lz_ir.size() < lz_raw.size() ? "BEATS" : "loses to",
                100.0 * (double)lz_raw.size() / (double)lz_ir.size() - 100.0,
                (ok1 && ok2) ? "OK" : "FAIL");
    return (ok1 && ok2) ? 0 : 1;
}
