// test_encoding.cpp — Layer 0/1/2/3 adversarial encoding tests.
// Every case mirrors a strict RFC 3629 / RFC 8259 decoder (e.g. Python's
// UTF-8 'strict' errors): overlongs, surrogates, >U+10FFFF, truncated and
// stray-continuation sequences must be REJECTED, never silently aliased.
#include "json_lite.hpp"
#include "math_codec.hpp"

#include <cstdio>
#include <string>
#include <vector>

static int fails = 0;
static void check(const char* name, bool cond) {
    std::printf("  %s  %s\n", cond ? "PASS" : "FAIL", name);
    if (!cond) ++fails;
}

static bool dec_ok(const std::string& bytes) {
    std::vector<char32_t> out;
    return mlc::decode_utf8(bytes, out);
}

static std::string hex(const std::string& s) {
    static const char* h = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) { o += h[c >> 4]; o += h[c & 15]; o += ' '; }
    return o;
}

int main() {
    std::printf("[Layer0/1] strict UTF-8 acceptance table\n");
    struct Case { const char* name; std::string bytes; bool ok; };
    const std::vector<Case> cases = {
        {"ascii",                       "abc",                                  true},
        {"nul byte is data, not terminator", std::string("a\0b", 3),            true},
        {"2-byte U+00E9",               "\xC3\xA9",                             true},
        {"3-byte U+20AC",               "\xE2\x82\xAC",                         true},
        {"4-byte U+1F600",              "\xF0\x9F\x98\x80",                     true},
        {"max U+10FFFF",                "\xF4\x8F\xBF\xBF",                     true},
        {"overlong NUL C0 80",          "\xC0\x80",                             false},
        {"overlong 'a' C1 A1",          "\xC1\xA1",                             false},
        {"overlong 3-byte U+07FF",      "\xE0\x9F\xBF",                         false},
        {"overlong 4-byte U+FFFF",      "\xF0\x8F\xBF\xBF",                     false},
        {"surrogate U+D800 (CESU)",     "\xED\xA0\x80",                         false},
        {"surrogate U+DFFF (CESU)",     "\xED\xBF\xBF",                         false},
        {"beyond U+10FFFF F4 90..",     "\xF4\x90\x80\x80",                     false},
        {"lead F5 invalid",             "\xF5\x88\x98\xA0",                     false},
        {"lead FF invalid",             "\xFF",                                 false},
        {"stray continuation 80",       "\x80",                                 false},
        {"truncated 3-byte at end",     "ab\xE2\x82",                           false},
        {"bad continuation 61 62",      "a\xC3\x62",                            false},
        {"empty",                       "",                                     true},
    };
    for (const auto& c : cases) {
        const bool got = dec_ok(c.bytes);
        const bool ok = (got == c.ok);
        std::printf("  %s  %-38s bytes=%-18s accept=%d want=%d\n",
                    ok ? "PASS" : "FAIL", c.name, hex(c.bytes).c_str(), int(got), int(c.ok));
        if (!ok) ++fails;
    }

    std::printf("[Layer1/5] envelope must reject overlong alias of a PUA glyph\n");
    {
        // canonical U+E000 = EE 80 80 ; overlong 4-byte alias = F0 8E 80 80
        const std::string canonical = "\xEE\x80\x80";
        const std::string overlong  = "\xF0\x8E\x80\x80";
        bool canon_ok = false, over_ok = false;
        try { auto v = mlc::Codec::from_envelope(mlc::Alphabet::Pua, canonical); canon_ok = (v.size() == 1); } catch (...) {}
        try { (void)mlc::Codec::from_envelope(mlc::Alphabet::Pua, overlong); over_ok = true; } catch (...) {}
        check("canonical PUA glyph accepted", canon_ok);
        check("overlong PUA glyph rejected (no aliasing)", !over_ok);
        bool hole_ok = false;
        try { (void)mlc::Codec::from_envelope(mlc::Alphabet::Pua, std::string("\xEE\x80\x80") + "A"); hole_ok = true; } catch (...) {}
        check("non-alphabet codepoint rejected", !hole_ok);
    }

    std::printf("[Layer2] JSON parser differentials\n");
    auto jparse = [](const std::string& s) {
        json::Value v; std::string e;
        return json::parse(s, v, &e);
    };
    check("valid object",                 jparse(R"({"a":1})"));
    check("valid surrogate pair emoji",   jparse(R"("\ud83d\ude00")"));
    check("lone high surrogate rejected", !jparse(R"("\ud83d alone")"));
    check("lone low surrogate rejected",  !jparse(R"("\ude00")"));
    check("high+non-low rejected",        !jparse(R"("\ud83d\u0041")"));
    check("raw control char in string rejected", !jparse("\"\x01\""));
    check("raw newline in string rejected",      !jparse("\"\n\""));
    check("invalid raw UTF-8 rejected",   !jparse("\"\xC0\x80\""));
    check("truncated raw UTF-8 rejected", !jparse("\"\xE2\x82\""));
    check("valid raw UTF-8 accepted",     jparse("\"\xC3\xA9\xE2\x82\xAC\""));
    check("escaped NUL accepted as data", jparse(R"("a\u0000b")"));
    {
        json::Value v; std::string e;
        const bool ok = json::parse(R"("a\u0000b")", v, &e);
        check("escaped NUL kept with length 3 (no truncation at NUL)", ok && v.str.size() == 3);
    }

    std::printf("[Layer3] NULL bytes and huge-length container handling\n");
    {
        mlc::Codec c;
        std::string blob("a\0b\0\0c\xFF\xFE", 8);
        auto packed = c.compress(blob);
        const std::string back = c.decompress(packed.data(), packed.size());
        check("binary blob with NULs roundtrips (explicit length)", back == blob);
        // crafted header: valid magic/flags, varint claiming 2^40 bytes -> must throw, not allocate/crash
        std::vector<unsigned char> evil = {'M','T','H','1',0};
        unsigned long long v = (1ull << 40); bool cont = true; (void)cont;
        while (v >= 0x80) { evil.push_back(static_cast<unsigned char>(v) | 0x80); v >>= 7; }
        evil.push_back(static_cast<unsigned char>(v));
        evil.insert(evil.end(), 16, 0);
        bool threw = false;
        try { (void)c.decompress(evil.data(), evil.size()); } catch (...) { threw = true; }
        check("absurd declared length rejected by exception", threw);
    }

    std::printf(fails == 0 ? "ENCODING TESTS PASSED\n" : "ENCODING TESTS: %d FAILURES\n", fails);
    return fails ? 1 : 0;
}
