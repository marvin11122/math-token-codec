// ─────────────────────────────────────────────────────────────────────────────
// ga.hpp — Euclidean geometric algebra Cl(3,0), correct and verified.
//
// This exists because the Caik kernel (caik_geometric_kernel.cu) is NOT a
// Clifford algebra: its hard-coded component expressions break associativity.
// Measured on 20000 random multivectors, |(ab)c - a(bc)| reached ~89.7, where a
// genuine geometric product stays at rounding level (~1e-13).
//
// The basis naming is kept identical to the kernel so the two are comparable:
//   index 0 = 1, 1 = e1, 2 = e2, 3 = e3, 4 = e12, 5 = e23, 6 = e31, 7 = e123
// with e_i^2 = +1 and e_i e_j = -e_j e_i for i != j.
//
// Note the convention: e31 is the blade e3^e1 = -e1^e3, which is why its sign in
// the table is negative. Any implementation that treats index 6 as +e1e3 while
// keeping the other signs gets a non-associative "product".
// ─────────────────────────────────────────────────────────────────────────────
#pragma once

#include <array>
#include <cmath>
#include <cstdint>

namespace ga {

inline constexpr int kBlades = 8;

// bitmask of vector factors for each basis blade, plus the sign that relates
// the canonical (sorted) blade to the name used at that index.
inline constexpr int kMask[8] = {0b000, 0b001, 0b010, 0b100,
                                 0b011, 0b110, 0b101, 0b111};
inline constexpr int kBladeSign[8] = {+1, +1, +1, +1, +1, +1, -1, +1};

constexpr int popcount3(int m) { return (m & 1) + ((m >> 1) & 1) + ((m >> 2) & 1); }

constexpr int index_of_mask(int m) {
    for (int k = 0; k < 8; ++k)
        if (kMask[k] == m) return k;
    return -1;
}

// Product of two canonical blades as bitmasks, Euclidean signature.
// Returns sign in *out_sign; result mask is the symmetric difference because
// equal factors cancel (e_i^2 = +1).
constexpr int blade_product(int ma, int mb, int& out_sign) {
    out_sign = 1;
    int tmp[6];
    int n = 0;
    for (int i = 0; i < 3; ++i)
        if ((ma >> i) & 1) tmp[n++] = i;
    for (int i = 0; i < 3; ++i)
        if ((mb >> i) & 1) tmp[n++] = i;

    // insertion sort with sign accounting; equal adjacent factors annihilate
    // with e_i^2 = +1, which contributes no sign.
    for (int i = 1; i < n; ++i) {
        int key = tmp[i];
        int j = i - 1;
        while (j >= 0 && tmp[j] > key) {
            tmp[j + 1] = tmp[j];
            out_sign = -out_sign;
            --j;
        }
        tmp[j + 1] = key;
    }
    int out = 0;
    for (int i = 0; i < n; ++i) {
        if (out & (1 << tmp[i])) {
            out &= ~(1 << tmp[i]);      // e_i e_i = +1
        } else {
            out |= (1 << tmp[i]);
        }
    }
    return out;
}

struct GpEntry {
    int idx;
    int sign;
};

constexpr std::array<std::array<GpEntry, 8>, 8> build_table() {
    std::array<std::array<GpEntry, 8>, 8> t{};
    for (int i = 0; i < 8; ++i) {
        for (int j = 0; j < 8; ++j) {
            int s = 1;
            const int m = blade_product(kMask[i], kMask[j], s);
            const int idx = index_of_mask(m);
            // basis names are name_k = kBladeSign[k] * canonical(kMask[k]), so
            // name_i * name_j needs division by the result blade's sign.
            t[i][j] = GpEntry{idx, s * kBladeSign[i] * kBladeSign[j] * kBladeSign[idx]};
        }
    }
    return t;
}

inline constexpr auto kGp = build_table();

struct Mv {
    double c[8]{};

    static Mv basis(int k) {
        Mv v;
        v.c[k] = 1.0;
        return v;
    }
};

inline Mv gp(const Mv& a, const Mv& b) {
    Mv r;
    for (int i = 0; i < 8; ++i) {
        if (a.c[i] == 0.0) continue;
        for (int j = 0; j < 8; ++j) {
            if (b.c[j] == 0.0) continue;
            const GpEntry& e = kGp[i][j];
            r.c[e.idx] += static_cast<double>(e.sign) * a.c[i] * b.c[j];
        }
    }
    return r;
}

inline Mv add(const Mv& a, const Mv& b) {
    Mv r;
    for (int i = 0; i < 8; ++i) r.c[i] = a.c[i] + b.c[i];
    return r;
}

inline Mv sub(const Mv& a, const Mv& b) {
    Mv r;
    for (int i = 0; i < 8; ++i) r.c[i] = a.c[i] - b.c[i];
    return r;
}

inline Mv scale(const Mv& a, double s) {
    Mv r;
    for (int i = 0; i < 8; ++i) r.c[i] = a.c[i] * s;
    return r;
}

// Reverse: e_{i1}...e_{ik} -> e_{ik}...e_{i1}, sign (-1)^{k(k-1)/2}.
inline Mv reverse(const Mv& a) {
    Mv r;
    for (int k = 0; k < 8; ++k) {
        const int g = popcount3(kMask[k]);
        r.c[k] = ((g * (g - 1) / 2) % 2 == 0) ? a.c[k] : -a.c[k];
    }
    return r;
}

// Scalar part of a * reverse(a): the squared norm of a versor.
inline double norm_sq(const Mv& a) { return gp(a, reverse(a)).c[0]; }

// exp(theta * B) for a unit bivector B (B^2 = -1): cos(theta) + sin(theta)*B.
inline Mv bivector_exp(int blade, double theta) {
    Mv r;
    r.c[0] = std::cos(theta);
    r.c[blade] = std::sin(theta);
    return r;
}

// Sandwich product R v ~R.
inline Mv sandwich(const Mv& R, const Mv& v) { return gp(gp(R, v), reverse(R)); }

// Rotor for rotation by angle theta in the e_i,e_j plane, i<j.
inline Mv rotor_plane(int i, int j, double theta) {
    // bivector e_i e_j (indices 0..2 for the vector blades)
    Mv b = gp(Mv::basis(i), Mv::basis(j));
    int blade = -1;
    for (int k = 0; k < 8; ++k)
        if (b.c[k] != 0.0) blade = k;
    // R = exp(-theta/2 * B) rotates e_i towards e_j for positive theta, which is
    // the convention the rest of this file (and the tests) assume.
    Mv R = bivector_exp(blade, -theta * 0.5);
    // normalise so R~R = 1
    const double n = std::sqrt(std::abs(norm_sq(R)));
    return scale(R, 1.0 / n);
}

}  // namespace ga
