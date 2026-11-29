#pragma once

// Remainder of a 64-bit value by a 32-bit modulus whose reciprocal was
// computed once in advance.
//
// Trial division walks a fixed prime list, so the divisor of every remainder
// is known before the loop starts, and the division can be replaced by
// multiplies with a reciprocal that is computed once: one wide multiply, one
// multiply, one subtraction, and one conditional subtraction. The result is
// the exact remainder, not an approximation, for every value below 2^64.

#include <cstdint>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
#include <intrin.h>
#endif

namespace gnfs::util {

/// High 64 bits of the exact 128-bit product of `lhs` and `rhs`, built from
/// four 32-bit partial products. Kept separately callable so that every
/// platform can test the fallback that mulhi_u64() uses where neither a
/// 128-bit type nor an MSVC intrinsic is available.
[[nodiscard]] constexpr uint64_t mulhi_u64_portable(uint64_t lhs, uint64_t rhs) noexcept {
    const uint64_t lhs_lo = static_cast<uint32_t>(lhs);
    const uint64_t lhs_hi = lhs >> 32;
    const uint64_t rhs_lo = static_cast<uint32_t>(rhs);
    const uint64_t rhs_hi = rhs >> 32;

    const uint64_t lo_lo = lhs_lo * rhs_lo;
    const uint64_t lo_hi = lhs_lo * rhs_hi;
    const uint64_t hi_lo = lhs_hi * rhs_lo;
    const uint64_t hi_hi = lhs_hi * rhs_hi;
    // The carry out of the low 64 bits is the high part of this sum.
    const uint64_t middle =
        (lo_lo >> 32) + static_cast<uint32_t>(lo_hi) + static_cast<uint32_t>(hi_lo);

    return hi_hi + (lo_hi >> 32) + (hi_lo >> 32) + (middle >> 32);
}

/// High 64 bits of the exact 128-bit product of two 64-bit unsigned integers.
[[nodiscard]] inline uint64_t mulhi_u64(uint64_t lhs, uint64_t rhs) noexcept {
#if defined(__SIZEOF_INT128__)
    return static_cast<uint64_t>((static_cast<__uint128_t>(lhs) * rhs) >> 64);
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
    return __umulh(lhs, rhs);
#else
    return mulhi_u64_portable(lhs, rhs);
#endif
}

/// floor(2^64 / modulus), the reciprocal that rem_u64() expects. `modulus`
/// must be at least 2, so that the result is at most 2^63 and fits in 64 bits.
[[nodiscard]] constexpr uint64_t reciprocal_u32(uint32_t modulus) noexcept {
    // 2^64 = q * modulus + s + 1 with q = UINT64_MAX / modulus and
    // s = UINT64_MAX % modulus. The quotient of 2^64 is q + 1 when s + 1 is
    // the modulus, which holds for a power of two, and q for every other
    // modulus. One division gives both, and no 128-bit arithmetic is needed.
    const uint64_t quotient = UINT64_MAX / modulus;
    return UINT64_MAX % modulus == modulus - 1 ? quotient + 1 : quotient;
}

/// The exact remainder of `value` modulo `modulus` for any 64-bit `value` and
/// a `modulus` of at least 2, given `reciprocal` = reciprocal_u32(modulus).
[[nodiscard]] inline uint64_t rem_u64(uint64_t value, uint32_t modulus,
                                      uint64_t reciprocal) noexcept {
    // Write p for the modulus, v for floor(2^64 / p), and e = 2^64 - p * v.
    // From p * v <= 2^64 < p * (v + 1) follows 0 <= e < p.
    //
    // For 0 <= c < 2^64 let q = mulhi(c, v) = floor(c * v / 2^64) and
    // r = c - q * p. The definition of q gives
    //     q * 2^64 <= c * v < (q + 1) * 2^64.
    // Multiply by p and use p * c * v = c * 2^64 - c * e:
    //     p * q <= c - c * e / 2^64 < p * q + p.
    //
    // The left inequality gives r >= c * e / 2^64 >= 0, so the subtraction
    // below never underflows. The right one gives
    //     r < p + c * e / 2^64 < 2 * p,
    // because c < 2^64 and e < p. So r is the remainder or the remainder plus
    // p, and one conditional subtraction makes it exact. The same two
    // inequalities give p * q <= c < p * (q + 2): the estimated quotient is
    // the true quotient or one less.
    const uint64_t quotient = mulhi_u64(value, reciprocal);
    uint64_t remainder = value - quotient * modulus;
    if (remainder >= modulus) {
        remainder -= modulus;
    }
    return remainder;
}

} // namespace gnfs::util
