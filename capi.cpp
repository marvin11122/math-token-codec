// capi.cpp — C ABI over the C++20 codec, for the Rust adapter and any other FFI.
//
// Design rules:
//   * no C++ exceptions cross the boundary; every entry point catches and maps to
//     an integer status code
//   * every allocation handed out is owned by the caller and released with
//     mlc_free (the same allocator that produced it)
//   * output pointers are only written on success; on failure they are set to
//     NULL / 0 so a caller can never free or read garbage
//
// Build as a static library:
//   g++ -std=c++20 -O2 -fPIC -c capi.cpp -o capi.o
//   ar rcs libmlc.a capi.o

#include "math_codec.hpp"
#include "stream_codec.hpp"

#include <cstdlib>
#include <cstring>
#include <new>

extern "C" {

[[nodiscard]] static int copy_out(const std::string& s, unsigned char** out, std::size_t* out_len) {
    unsigned char* p = static_cast<unsigned char*>(std::malloc(s.size() ? s.size() : 1));
    if (!p) return -2;                       // allocation failure
    if (!s.empty()) std::memcpy(p, s.data(), s.size());
    *out = p;
    *out_len = s.size();
    return 0;
}

// 0 = ok, -1 = invalid input/bad container, -2 = allocation failure
int mlc_compress(const unsigned char* in, std::size_t in_len,
                 unsigned char** out, std::size_t* out_len) {
    if (out) *out = nullptr;
    if (out_len) *out_len = 0;
    if ((!in && in_len) || !out || !out_len) return -1;
    try {
        mlc::Codec codec;
        const std::string input(reinterpret_cast<const char*>(in), in_len);
        const std::vector<mlc::u8> packed = codec.compress(input);

        // the boundary must not hand out anything that does not roundtrip
        const std::string check = codec.decompress(packed.data(), packed.size());
        if (check != input) return -1;

        const std::string as_str(reinterpret_cast<const char*>(packed.data()), packed.size());
        return copy_out(as_str, out, out_len);
    } catch (...) {
        return -1;
    }
}

int mlc_decompress(const unsigned char* in, std::size_t in_len,
                   unsigned char** out, std::size_t* out_len) {
    if (out) *out = nullptr;
    if (out_len) *out_len = 0;
    if ((!in && in_len) || !out || !out_len) return -1;
    try {
        mlc::Codec codec;
        const std::string result = codec.decompress(in, in_len);
        return copy_out(result, out, out_len);
    } catch (...) {
        return -1;
    }
}

int mlc_stream_compress(const unsigned char* in, std::size_t in_len, std::size_t block_size,
                        unsigned char** out, std::size_t* out_len) {
    if (out) *out = nullptr;
    if (out_len) *out_len = 0;
    if ((!in && in_len) || !out || !out_len) return -1;
    try {
        const std::string input(reinterpret_cast<const char*>(in), in_len);
        const std::vector<mlc::u8> packed = mls::compress(input, block_size);
        const std::string as_str(reinterpret_cast<const char*>(packed.data()), packed.size());
        return copy_out(as_str, out, out_len);
    } catch (...) {
        return -1;
    }
}

int mlc_stream_decompress(const unsigned char* in, std::size_t in_len,
                          unsigned char** out, std::size_t* out_len) {
    if (out) *out = nullptr;
    if (out_len) *out_len = 0;
    if ((!in && in_len) || !out || !out_len) return -1;
    try {
        const std::string result = mls::decompress(in, in_len);
        return copy_out(result, out, out_len);
    } catch (...) {
        return -1;
    }
}

void mlc_free(unsigned char* p) { std::free(p); }

const char* mlc_version(void) { return "math-token-codec 1.0.0"; }

} // extern "C"
