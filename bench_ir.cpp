#include "math_ir.hpp"
#include "math_codec.hpp"
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

using Clock = std::chrono::steady_clock;
static double ms(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

static std::vector<std::string> corpus(int n) {
    static const char* base[] = {
        "f(x) = a*x^2 + b*x + c",
        "f'(x) = 2*a*x + b",
        "delta = b^2 - 4*a*c",
        "x_1 = (-b + sqrt(b^2 - 4*a*c))/(2*a)",
        "x_2 = (-b - sqrt(b^2 - 4*a*c))/(2*a)",
        "h(x) = (a*x^2 + b*x + c)/(2*a*x + b)",
        "int_0^1 f(x) dx = (a/3) + (b/2) + c",
        "sum_(i=1)^n x_i^2 = (n*(n+1)*(2*n+1))/6",
    };
    std::vector<std::string> out;
    for (int i = 0; i < n; ++i) {
        std::string s = base[i % 8];
        const char coef = "abc"[i % 3];
        for (char& ch : s) if (ch == 'a') ch = coef;
        out.push_back(s);
    }
    return out;
}

int main(int argc, char** argv) {
    const int n = (argc > 1) ? std::atoi(argv[1]) : 64;
    const auto docs = corpus(n);

    std::string joined;
    for (const auto& d : docs) { joined += d; joined += '\n'; }

    // A: plain LZ on the raw concatenation
    mlc::Codec c1; mlc::Stats st1;
    auto t0 = Clock::now();
    auto lz_raw = c1.compress(joined, &st1);
    auto t1 = Clock::now();
    mlc::Codec d1;
    auto back1 = d1.decompress(lz_raw.data(), lz_raw.size());
    auto t2 = Clock::now();

    // B: structural IR, then LZ on the container
    auto t3 = Clock::now();
    auto img = mir::ir_encode_batch(docs);
    auto t4 = Clock::now();
    mlc::Codec c2; mlc::Stats st2;
    auto lz_ir = c2.compress(std::string(img.bytes.begin(), img.bytes.end()), &st2);
    auto t5 = Clock::now();
    mlc::Codec d2;
    auto back2 = d2.decompress(lz_ir.data(), lz_ir.size());
    auto t6 = Clock::now();
    auto rec = mir::ir_decode_batch(std::vector<mlc::u8>(back2.begin(), back2.end()));
    auto t7 = Clock::now();

    const bool ok = (back1 == joined) && (rec == docs);

    std::printf("docs=%d raw=%zu\n", n, joined.size());
    std::printf("A plain LZ      : %zu bytes  ratio=%.4f  enc=%.3fms dec=%.3fms\n",
                lz_raw.size(), (double)lz_raw.size() / joined.size(), ms(t0, t1), ms(t1, t2));
    std::printf("B IR            : %zu bytes  dag=%d nodes=%zu refs=%zu  enc=%.3fms\n",
                img.bytes.size(), (int)img.structural, img.unique_nodes, img.node_refs, ms(t3, t4));
    std::printf("B IR + LZ       : %zu bytes  ratio=%.4f  enc=%.3fms dec+emit=%.3fms\n",
                lz_ir.size(), (double)lz_ir.size() / joined.size(), ms(t4, t5), ms(t5, t7));
    std::printf("verdict: IR+LZ %s plain LZ by %.1f%%   roundtrip=%s\n",
                lz_ir.size() < lz_raw.size() ? "BEATS" : "LOSES TO",
                100.0 * (double)lz_raw.size() / lz_ir.size() - 100.0,
                ok ? "OK" : "FAIL");
    return ok ? 0 : 1;
}
