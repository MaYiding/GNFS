// test_trial_division_reciprocal.cpp
//
// TrialDivider decides divisibility with the reciprocal of each factor-base
// prime, computed once in the constructor, instead of a hardware remainder
// (util::rem_u64), and the algebraic path tests the root condition before the
// norm. These tests hold both against `%`.
//
// 1. util::rem_u64() equals `value % modulus` value by value. The moduli run
//    from 2 to the largest prime below 2^32, with the 32-bit prime factors of
//    2^64 - 1, three primes next to 2^31, and three next to 2^32. The
//    dividends cover the edges of the 64-bit range, the multiples of the
//    modulus, and random values.
// 2. The rational and the algebraic trial division equal a reference written
//    here with `%` alone and in the former order of the tests: the remainder
//    of the value or of the norm first, the root condition second. The inputs
//    cover random values, products of prime powers, norms above 64 bits on the
//    uint128 and the GMP tier, projective roots, and b equal to zero or to a
//    multiple of a factor-base prime.

#include <gnfs/cofactor/trial_division.hpp>
#include <gnfs/core/integer.hpp>
#include <gnfs/factor_base/factor_base.hpp>
#include <gnfs/util/primes.hpp>
#include <gnfs/util/reciprocal_mod.hpp>

#include "support/test_assert.hpp"

#include <gmp.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using gnfs::cofactor::TrialDivider;
using gnfs::cofactor::TrialDivisionResult;
using gnfs::core::Integer;
using gnfs::factor_base::FactorBase;
using gnfs::test::run_case;
using gnfs::util::rem_u64;

constexpr uint32_t PROJECTIVE_ROOT = gnfs::core::AlgebraicPrime::PROJECTIVE_ROOT;
constexpr uint64_t INT64_MAX_AS_U64 = static_cast<uint64_t>(INT64_MAX);

// The primes at or below `limit`, in increasing order.
std::vector<uint32_t> primes_up_to(uint32_t limit) {
    std::vector<uint32_t> primes;
    for (uint32_t p = 2; p <= limit; ++p) {
        if (gnfs::util::is_prime_u32(p)) {
            primes.push_back(p);
        }
    }
    return primes;
}

// The `count` largest primes at or below `start`.
std::vector<uint32_t> primes_ending_at(uint64_t start, size_t count) {
    std::vector<uint32_t> primes;
    for (uint64_t candidate = start; primes.size() < count; --candidate) {
        if (gnfs::util::is_prime_u64(candidate)) {
            primes.push_back(static_cast<uint32_t>(candidate));
        }
    }
    return primes;
}

FactorBase make_rational_fb(const std::vector<uint32_t>& primes, uint32_t bound) {
    FactorBase fb(gnfs::core::FactorBaseParams{bound, bound, bound});
    for (uint32_t p : primes) {
        // The logarithm of the prime does not enter trial division.
        fb.add_rational(p, 1);
    }
    return fb;
}

bool same_result(const TrialDivisionResult& actual, const TrialDivisionResult& expected) {
    return actual.is_smooth == expected.is_smooth &&
           actual.factor_indices == expected.factor_indices &&
           actual.exponents == expected.exponents && actual.cofactor == expected.cofactor;
}

// ----- 1. the reciprocal remainder against the hardware remainder -----

void check_remainder(uint64_t value, uint32_t modulus) {
    const uint64_t actual = rem_u64(value, modulus, gnfs::util::reciprocal_u32(modulus));
    const uint64_t expected = value % modulus;
    if (actual != expected) {
        std::fprintf(stderr, "rem_u64 mismatch: value=%llu modulus=%u got=%llu expected=%llu\n",
                     (unsigned long long)value, modulus, (unsigned long long)actual,
                     (unsigned long long)expected);
        TEST_ASSERT(false);
    }
}

void test_reciprocal_remainder_matches_hardware() {
    std::cout << "  rem_u64 vs % ..." << std::flush;
    // The fixed moduli include the 32-bit prime factors of 2^64 - 1 (3, 5, 17,
    // 257, 641, 65537, and 6700417), which divide 2^64 - 1 evenly.
    std::vector<uint32_t> primes = {2,   3,   5,     7,       11,      13,         17,
                                    257, 641, 65537, 6700417, 1000003, 1000000007U};
    for (uint32_t p : primes_ending_at((uint64_t{1} << 31) - 1, 3)) {
        primes.push_back(p);
    }
    for (uint32_t p : primes_ending_at(UINT32_MAX, 3)) {
        primes.push_back(p);
    }

    std::mt19937_64 rng(0x5EEDC0FFEE123457ULL);
    size_t checks = 0;
    for (uint32_t p : primes) {
        const uint64_t modulus = p;
#if defined(__SIZEOF_INT128__)
        // The reciprocal is the floor of 2^64 / p: the largest integer whose
        // product with p does not exceed 2^64.
        const __uint128_t product = static_cast<__uint128_t>(gnfs::util::reciprocal_u32(p)) * p;
        TEST_ASSERT(product <= (static_cast<__uint128_t>(1) << 64));
        TEST_ASSERT(product + p > (static_cast<__uint128_t>(1) << 64));
#endif
        // The largest multiple of p below 2^64, where the estimated quotient is
        // the largest and the remainder is zero.
        const uint64_t largest_multiple = UINT64_MAX - UINT64_MAX % modulus;
        std::vector<uint64_t> values = {0,
                                        1,
                                        modulus - 1,
                                        modulus,
                                        modulus + 1,
                                        2 * modulus,
                                        2 * modulus - 1,
                                        UINT32_MAX,
                                        uint64_t{1} << 32,
                                        uint64_t{1} << 63,
                                        (uint64_t{1} << 63) - 1,
                                        UINT64_MAX,
                                        UINT64_MAX - 1,
                                        largest_multiple,
                                        largest_multiple - 1,
                                        largest_multiple - modulus};
        for (uint64_t k = 0; k < 64; ++k) {
            values.push_back(UINT64_MAX - k);
        }
        for (size_t i = 0; i < 6000; ++i) {
            values.push_back(rng());
        }
        for (size_t i = 0; i < 1000; ++i) {
            // A random multiple of p plus a random remainder below p.
            const uint64_t quotient = rng() % (largest_multiple / modulus + 1);
            values.push_back(quotient * modulus + rng() % modulus);
        }
        for (uint64_t value : values) {
            check_remainder(value, p);
            ++checks;
        }
    }
    TEST_ASSERT(checks >= 100000);
    std::cout << " PASS (" << checks << " pairs)\n";
}

void test_mulhi_backends_agree() {
    std::cout << "  mulhi_u64 portable fallback vs platform..." << std::flush;
    using gnfs::util::mulhi_u64;
    using gnfs::util::mulhi_u64_portable;
    const std::vector<std::pair<uint64_t, uint64_t>> corners = {
        {0, 0},
        {0, UINT64_MAX},
        {1, UINT64_MAX},
        {UINT64_MAX, UINT64_MAX},
        {UINT64_MAX, 2},
        {2, UINT64_MAX},
        {uint64_t{1} << 63, uint64_t{1} << 63},
        {(uint64_t{1} << 63) - 1, uint64_t{1} << 63},
        {UINT32_MAX, UINT32_MAX},
        {UINT32_MAX, uint64_t{1} << 32},
        {uint64_t{1} << 32, uint64_t{1} << 32},
        {4294967299ULL, UINT64_MAX},
        {0xDEADBEEFULL, 0xCAFEBABE12345677ULL}};
    const auto check = [](uint64_t lhs, uint64_t rhs) {
        if (mulhi_u64(lhs, rhs) != mulhi_u64_portable(lhs, rhs)) {
            std::fprintf(stderr, "mulhi_u64 mismatch: lhs=%llu rhs=%llu\n", (unsigned long long)lhs,
                         (unsigned long long)rhs);
            TEST_ASSERT(false);
        }
    };
    for (const auto& [lhs, rhs] : corners) {
        check(lhs, rhs);
    }
    std::mt19937_64 rng(0x4D4C484931323334ULL);
    for (size_t i = 0; i < 200000; ++i) {
        check(rng(), rng());
    }
    std::cout << " PASS\n";
}

// ----- 2. the references, with `%` in the former order of the tests -----

// divide_rational_u64_from() before the reciprocal pre-check. The wheel prefix
// is the plain loop that wheel235.hpp documents as its equivalent.
TrialDivisionResult reference_divide_rational_u64(uint64_t value, const FactorBase& fb,
                                                  uint32_t start_idx) {
    TrialDivisionResult result;
    if (value == 0) {
        result.is_smooth = true;
        result.cofactor = int64_t(1);
        return result;
    }

    const auto& rationals = fb.rational();
    uint32_t idx_start = start_idx;
    if (start_idx == 0 && rationals.size() >= 3 && rationals[0].p == 2 && rationals[1].p == 3 &&
        rationals[2].p == 5) {
        uint8_t e2 = 0, e3 = 0, e5 = 0;
        while (value % 2 == 0 && e2 < 255) {
            value /= 2;
            ++e2;
        }
        while (value % 3 == 0 && e3 < 255) {
            value /= 3;
            ++e3;
        }
        while (value % 5 == 0 && e5 < 255) {
            value /= 5;
            ++e5;
        }
        if (e2 > 0) {
            result.factor_indices.push_back(0U);
            result.exponents.push_back(e2);
        }
        if (e3 > 0) {
            result.factor_indices.push_back(1U);
            result.exponents.push_back(e3);
        }
        if (e5 > 0) {
            result.factor_indices.push_back(2U);
            result.exponents.push_back(e5);
        }
        idx_start = 3;

        if (value == 1) {
            result.is_smooth = true;
            result.cofactor = uint64_t{1};
            return result;
        }
        if (idx_start < rationals.size()) {
            if (value < rationals[idx_start].p) {
                result.cofactor = value;
                return result;
            }
        } else {
            result.cofactor = value;
            return result;
        }
    }

    for (uint32_t idx = idx_start; idx < rationals.size(); ++idx) {
        const uint32_t p = rationals[idx].p;
        uint8_t exp = 0;
        while (value % p == 0 && exp < 255) {
            value /= p;
            ++exp;
        }
        if (exp > 0) {
            result.factor_indices.push_back(idx);
            result.exponents.push_back(exp);
        }
        if (value == 1) {
            result.is_smooth = true;
            break;
        }
        if (idx + 1 < rationals.size()) {
            if (value < rationals[idx + 1].p) {
                break;
            }
        }
        if (value > fb.params().rational_bound && value < static_cast<uint64_t>(p) * p) {
            break;
        }
    }

    result.cofactor = value;
    if (value == 1) {
        result.is_smooth = true;
    }
    return result;
}

// The GMP helpers of TrialDivider, as they are.
bool reference_divisible_by(const Integer& value, uint32_t p) {
    if (value.fits_uint64()) {
        return value.to_uint64() % p == 0;
    }
    return mpz_divisible_ui_p(value.get_mpz(), p) != 0;
}

void reference_divide_exact(Integer& value, uint32_t p) {
    if (value.fits_uint64()) {
        value = value.to_uint64() / p;
    } else {
        mpz_divexact_ui(value.get_mpz(), value.get_mpz(), p);
    }
}

uint8_t reference_divide_gmp_prime(Integer& value, uint32_t p, uint32_t idx,
                                   TrialDivisionResult& result) {
    uint8_t exponent = 0;
    while (exponent < UINT8_MAX && reference_divisible_by(value, p)) {
        reference_divide_exact(value, p);
        ++exponent;
    }
    if (exponent == UINT8_MAX && p >= 2 && mpz_divisible_ui_p(value.get_mpz(), p)) {
        const Integer prime(p);
        mp_bitcnt_t remaining = mpz_remove(value.get_mpz(), value.get_mpz(), prime.get_mpz());
        while (remaining > 0) {
            result.factor_indices.push_back(idx);
            result.exponents.push_back(exponent);
            exponent = static_cast<uint8_t>(std::min<mp_bitcnt_t>(remaining, UINT8_MAX));
            remaining -= exponent;
        }
    }
    return exponent;
}

// divide_rational() for a value of more than 127 bits, where it stays with GMP
// until the rest fits in 64 bits and the 64-bit loop takes over.
TrialDivisionResult reference_divide_rational_big(Integer value, const FactorBase& fb) {
    TrialDivisionResult result;
    if (value.is_negative()) {
        value.negate();
    }
    if (value.is_zero()) {
        result.is_smooth = true;
        result.cofactor = int64_t(1);
        return result;
    }

    const auto& rationals = fb.rational();
    for (uint32_t idx = 0; idx < rationals.size(); ++idx) {
        const uint32_t p = rationals[idx].p;
        const uint8_t exp = reference_divide_gmp_prime(value, p, idx, result);
        if (exp > 0) {
            result.factor_indices.push_back(idx);
            result.exponents.push_back(exp);
        }
        if (value.fits_uint64() && value.to_uint64() == 1) {
            result.is_smooth = true;
            break;
        }
        if (value.fits_uint64()) {
            TrialDivisionResult tail =
                reference_divide_rational_u64(value.to_uint64(), fb, idx + 1);
            result.factor_indices.insert(result.factor_indices.end(), tail.factor_indices.begin(),
                                         tail.factor_indices.end());
            result.exponents.insert(result.exponents.end(), tail.exponents.begin(),
                                    tail.exponents.end());
            result.cofactor = std::move(tail.cofactor);
            result.is_smooth = tail.is_smooth;
            return result;
        }
    }

    result.cofactor = std::move(value);
    if (result.cofactor.fits_uint64() && result.cofactor.to_uint64() == 1) {
        result.is_smooth = true;
    }
    return result;
}

// divide_algebraic_prefix() before the root condition moved ahead: the norm
// decides first, and every remainder is `%`.
TrialDivisionResult reference_divide_algebraic(Integer norm, int64_t a, uint64_t b,
                                               const FactorBase& fb, size_t prefix_size) {
    TrialDivisionResult result;
    if (norm.is_negative()) {
        norm.negate();
    }
    if (norm.is_zero()) {
        result.is_smooth = true;
        result.cofactor = int64_t(1);
        return result;
    }

    const auto& algebraics = fb.algebraic();
    const size_t alg_limit = std::min(prefix_size, algebraics.size());

    bool use_u64 = norm.fits_uint64();
    uint64_t norm_u64 = use_u64 ? norm.to_uint64() : 0;
    bool use_u128 = false;
#if defined(__SIZEOF_INT128__)
    __uint128_t norm_u128 = 0;
    if (!use_u64 && norm.bit_length() <= 127) {
        use_u128 = true;
        norm_u128 = gnfs::cofactor::detail::trial_u128_from_integer(norm);
    }
#endif

    for (uint32_t idx = 0; idx < alg_limit; ++idx) {
        const uint32_t p = algebraics[idx].p;
        const uint32_t r = algebraics[idx].r;

        // The former order: the norm decides first.
        if (use_u64) {
            if (norm_u64 % p != 0)
                continue;
#if defined(__SIZEOF_INT128__)
        } else if (use_u128) {
            if (norm_u128 % p != 0)
                continue;
#endif
        } else {
            if (mpz_divisible_ui_p(norm.get_mpz(), p) == 0)
                continue;
        }

        if (r != PROJECTIVE_ROOT) {
            uint64_t p64 = p;
            uint64_t b_mod = b % p64;
            uint64_t br_mod = (b_mod * static_cast<uint64_t>(r)) % p64;
            int64_t a_mod = a % static_cast<int64_t>(p);
            if (a_mod < 0)
                a_mod += p;
            if (static_cast<uint64_t>(a_mod) != br_mod)
                continue;
        } else {
            if (b % p != 0)
                continue;
        }

        uint8_t exp = 0;
        if (use_u64) {
            while (norm_u64 % p == 0 && exp < 255) {
                norm_u64 /= p;
                ++exp;
            }
#if defined(__SIZEOF_INT128__)
        } else if (use_u128) {
            while (norm_u128 % p == 0 && exp < 255) {
                norm_u128 /= p;
                ++exp;
            }
            if (norm_u128 <= UINT64_MAX) {
                use_u64 = true;
                use_u128 = false;
                norm_u64 = static_cast<uint64_t>(norm_u128);
            }
#endif
        } else {
            exp = reference_divide_gmp_prime(norm, p, idx, result);
            if (norm.fits_uint64()) {
                use_u64 = true;
                norm_u64 = norm.to_uint64();
#if defined(__SIZEOF_INT128__)
            } else if (norm.bit_length() <= 127) {
                use_u128 = true;
                norm_u128 = gnfs::cofactor::detail::trial_u128_from_integer(norm);
#endif
            }
        }

        if (exp > 0) {
            result.factor_indices.push_back(idx);
            result.exponents.push_back(exp);
        }

        if (use_u64 && norm_u64 == 1) {
            result.is_smooth = true;
            break;
        }
#if defined(__SIZEOF_INT128__)
        if (use_u128 && norm_u128 == 1) {
            result.is_smooth = true;
            break;
        }
#endif
        if (use_u64 && norm_u64 > 0 && norm_u64 < p) {
            break;
        }
        if (use_u64 && norm_u64 > fb.params().algebraic_bound &&
            norm_u64 < static_cast<uint64_t>(p) * p) {
            break;
        }
    }

    if (use_u64) {
        result.cofactor = norm_u64;
        if (norm_u64 == 1)
            result.is_smooth = true;
#if defined(__SIZEOF_INT128__)
    } else if (use_u128) {
        if (norm_u128 <= UINT64_MAX) {
            result.cofactor = static_cast<uint64_t>(norm_u128);
        } else {
            gnfs::cofactor::detail::trial_integer_from_u128(result.cofactor, norm_u128);
        }
        if (norm_u128 == 1)
            result.is_smooth = true;
#endif
    } else {
        result.cofactor = std::move(norm);
        if (result.cofactor.fits_uint64() && result.cofactor.to_uint64() == 1) {
            result.is_smooth = true;
        }
    }
    return result;
}

// ----- the rational path -----

void test_rational_matches_hardware_reference() {
    std::cout << "  rational trial division vs % reference..." << std::flush;
    const std::vector<uint32_t> primes = primes_up_to(1000);
    const std::vector<uint32_t> without_235(primes.begin() + 3, primes.end());
    const std::vector<uint32_t> only_235 = {2, 3, 5};
    const FactorBase full = make_rational_fb(primes, 1000);
    const FactorBase no_wheel = make_rational_fb(without_235, 50);
    const FactorBase three = make_rational_fb(only_235, 10);
    const FactorBase bound_tight = make_rational_fb(primes, 20);
    const FactorBase empty(gnfs::core::FactorBaseParams{10, 10, 10});
    const std::array<const FactorBase*, 5> bases = {&full, &no_wheel, &three, &empty, &bound_tight};

    std::vector<uint64_t> values = {0,
                                    1,
                                    2,
                                    UINT64_MAX,
                                    UINT64_MAX - 1,
                                    uint64_t{1} << 63,
                                    (uint64_t{1} << 63) - 1,
                                    UINT32_MAX,
                                    uint64_t{1} << 32,
                                    30,
                                    30 * 53,
                                    77};
    std::mt19937_64 rng(0xA5A5A5A5C0FFEE01ULL);
    for (size_t i = 0; i < 3000; ++i) {
        values.push_back(rng());
    }
    for (size_t i = 0; i < 1000; ++i) {
        values.push_back(rng() % (uint64_t{1} << 32));
    }
    // Products of factor-base primes, each followed by zero or more copies of
    // the prime, with a residual cofactor half of the time.
    for (size_t i = 0; i < 3000; ++i) {
        uint64_t value = 1;
        const size_t factors = 1 + rng() % 12;
        for (size_t k = 0; k < factors; ++k) {
            const uint64_t p = primes[rng() % primes.size()];
            const uint64_t exponent = rng() % 4;
            for (uint64_t e = 0; e < exponent && value <= UINT64_MAX / p; ++e) {
                value *= p;
            }
        }
        if (rng() % 2 == 0) {
            const uint64_t residual = static_cast<uint64_t>(1 + rng() % 1000000);
            if (value <= UINT64_MAX / residual) {
                value *= residual;
            }
        }
        values.push_back(value);
    }

    size_t checks = 0;
    for (const FactorBase* fb : bases) {
        const TrialDivider divider(*fb);
        for (const uint64_t value : values) {
            const TrialDivisionResult actual = divider.divide_rational_u64(value);
            const TrialDivisionResult expected = reference_divide_rational_u64(value, *fb, 0);
            if (!same_result(actual, expected)) {
                std::fprintf(stderr, "rational mismatch: value=%llu\n", (unsigned long long)value);
                TEST_ASSERT(false);
            }
            if (checks % 7 == 0) {
                // The Integer entry point takes the same 64-bit path.
                const TrialDivisionResult from_integer = divider.divide_rational(Integer(value));
                if (!same_result(from_integer, expected)) {
                    std::fprintf(stderr, "rational mismatch through Integer: value=%llu\n",
                                 (unsigned long long)value);
                    TEST_ASSERT(false);
                }
            }
            ++checks;
        }
    }
    std::cout << " PASS (" << checks << " values)\n";
}

void test_rational_gmp_fallback_matches_hardware_reference() {
    std::cout << "  rational GMP fallback vs % reference..." << std::flush;
    const std::vector<uint32_t> primes = primes_up_to(500);
    const std::vector<uint32_t> without_235(primes.begin() + 3, primes.end());
    const FactorBase full = make_rational_fb(primes, 500);
    const FactorBase no_wheel = make_rational_fb(without_235, 50);
    const std::array<const FactorBase*, 2> bases = {&full, &no_wheel};

    std::mt19937_64 rng(0x0B0B0B0B0C0C0C0CULL);
    size_t checks = 0;
    for (const FactorBase* fb : bases) {
        const TrialDivider divider(*fb);
        const auto& rationals = fb->rational();
        for (size_t i = 0; i < 3000; ++i) {
            // One power above 127 bits, with the valuation around the 255 cap
            // of an exponent entry, then a residual for the 64-bit tail.
            const uint32_t p = rationals[rng() % rationals.size()].p;
            const uint32_t exponent = static_cast<uint32_t>(128 + rng() % 150);
            Integer value = gnfs::core::pow(Integer(p), exponent);
            const unsigned residual_kind = static_cast<unsigned>(rng() % 3);
            if (residual_kind == 1) {
                value *= static_cast<uint64_t>(1 + rng() % 1000000000);
            } else if (residual_kind == 2) {
                const size_t factors = 1 + rng() % 6;
                for (size_t k = 0; k < factors; ++k) {
                    const uint32_t q = rationals[rng() % rationals.size()].p;
                    value *= gnfs::core::pow(Integer(q), static_cast<uint32_t>(1 + rng() % 2));
                }
            }
            if (!value.fits_uint64() && value.bit_length() > 127) {
                const TrialDivisionResult actual = divider.divide_rational(Integer(value));
                const TrialDivisionResult expected = reference_divide_rational_big(value, *fb);
                if (!same_result(actual, expected)) {
                    std::fprintf(stderr, "rational GMP mismatch: p=%u exponent=%u residual=%u\n", p,
                                 exponent, residual_kind);
                    TEST_ASSERT(false);
                }
                ++checks;
            }
        }
    }
    TEST_ASSERT(checks > 5000);
    std::cout << " PASS (" << checks << " values)\n";
}

// ----- the algebraic path -----

struct Entry {
    uint32_t p;
    uint32_t r;
};

// One factor of a generated norm.
struct Power {
    uint32_t p;
    uint32_t exponent;
};

FactorBase make_algebraic_fb(const std::vector<Entry>& entries, uint32_t algebraic_bound) {
    FactorBase fb(gnfs::core::FactorBaseParams{10, algebraic_bound, 1000});
    for (const Entry& entry : entries) {
        fb.add_algebraic(entry.p, entry.r, 1);
    }
    return fb;
}

// Primes up to 200 with one or two roots and a few projective roots, then the
// primes next to 2^31 and to 2^32 with roots at both ends of their range. The
// roots are arbitrary: trial division only reads the pair (p, r).
std::vector<Entry> algebraic_entries() {
    std::mt19937_64 rng(0x0A1B2C3D4E5F6071ULL);
    std::vector<Entry> entries;
    const std::vector<uint32_t> small = primes_up_to(200);
    for (size_t i = 0; i < small.size(); ++i) {
        const uint32_t p = small[i];
        const uint32_t root = static_cast<uint32_t>(rng() % p);
        entries.push_back({p, root});
        if (i % 3 == 0) {
            // A second root, as a polynomial of degree two or more has.
            entries.push_back({p, (root + 1) % p});
        }
        if (p == 2 || p == 7 || p == 13 || p == 97 || p == 199) {
            entries.push_back({p, PROJECTIVE_ROOT});
        }
    }
    entries.push_back({2147483647U, 0U});
    entries.push_back({2147483647U, 2147483646U});
    entries.push_back({2147483647U, 123456789U});
    entries.push_back({4294967291U, 0U});
    entries.push_back({4294967291U, 4294967290U});
    entries.push_back({4294967291U, static_cast<uint32_t>(rng() % 4294967291ULL)});
    entries.push_back({4294967291U, PROJECTIVE_ROOT});
    entries.push_back({4294967293U, 3037000500U});
    return entries;
}

// Replace (residue, modulus) by the unique x below modulus * prime with
// x ≡ residue (mod modulus) and x ≡ target (mod prime), for a prime that does
// not divide modulus. Returns false when the product would exceed 64 bits.
bool merge_residue(uint64_t& residue, uint64_t& modulus, uint64_t target, uint64_t prime) {
    if (prime == 0 || modulus > UINT64_MAX / prime) {
        return false;
    }
    // Fermat's little theorem gives the inverse of modulus modulo the prime.
    const uint64_t inverse = gnfs::util::pow_mod_u64(modulus % prime, prime - 2, prime);
    const uint64_t difference = (target + prime - residue % prime) % prime;
    const uint64_t step = gnfs::util::mul_mod_u64(difference, inverse, prime);
    residue += modulus * step;
    modulus *= prime;
    return true;
}

void check_algebraic(const TrialDivider& divider, const FactorBase& fb, const Integer& norm,
                     int64_t a, uint64_t b, size_t prefix, const char* label) {
    const TrialDivisionResult actual = divider.divide_algebraic_prefix(Integer(norm), a, b, prefix);
    const TrialDivisionResult expected =
        reference_divide_algebraic(Integer(norm), a, b, fb, prefix);
    if (!same_result(actual, expected)) {
        std::fprintf(stderr,
                     "algebraic mismatch (%s): norm=%s a=%lld b=%llu prefix=%zu "
                     "smooth=%d/%d factors=%zu/%zu\n",
                     label, norm.to_string().c_str(), (long long)a, (unsigned long long)b, prefix,
                     int(actual.is_smooth), int(expected.is_smooth), actual.factor_indices.size(),
                     expected.factor_indices.size());
        TEST_ASSERT(false);
    }
}

void test_algebraic_matches_norm_first_reference() {
    std::cout << "  algebraic trial division vs norm-first % reference..." << std::flush;
    const std::vector<Entry> entries = algebraic_entries();
    const FactorBase loose = make_algebraic_fb(entries, 4294967291U);
    const FactorBase medium = make_algebraic_fb(entries, 1000);
    const FactorBase tight = make_algebraic_fb(entries, 2);
    const std::array<const FactorBase*, 3> bases = {&loose, &medium, &tight};
    const TrialDivider loose_divider(loose);
    const TrialDivider medium_divider(medium);
    const TrialDivider tight_divider(tight);
    const std::array<const TrialDivider*, 3> dividers = {&loose_divider, &medium_divider,
                                                         &tight_divider};

    // Fixed cases: valuations around the 255 cap of an exponent entry on the
    // GMP tier, a norm below 2^64 built from the largest factor-base prime,
    // and the trivial norms.
    const Integer largest_prime(4294967291ULL);
    const Integer largest_root(4294967290U);
    for (size_t base = 0; base < bases.size(); ++base) {
        for (const uint32_t exponent : {254U, 255U, 256U, 509U, 510U, 511U}) {
            const Integer norm = gnfs::core::pow(Integer(2), exponent) * Integer(3);
            // b = 0: the root condition holds for the primes that divide a.
            check_algebraic(*dividers[base], *bases[base], norm, 6, 0, entries.size(), "cap");
            check_algebraic(*dividers[base], *bases[base], norm, 5, 0, entries.size(), "cap");
            check_algebraic(*dividers[base], *bases[base], norm, 0, 0, entries.size(), "cap");
        }
        const Integer square = largest_prime * largest_prime;
        check_algebraic(*dividers[base], *bases[base], square, 4294967290LL, 1, entries.size(),
                        "square");
        check_algebraic(*dividers[base], *bases[base], square, 1, 1, entries.size(), "square");
        check_algebraic(*dividers[base], *bases[base], square, 0, 4294967291ULL, entries.size(),
                        "square");
        check_algebraic(*dividers[base], *bases[base], square * Integer(3) * largest_prime,
                        4294967291LL, 4294967291ULL, entries.size(), "square");
        check_algebraic(*dividers[base], *bases[base], largest_prime, 4294967290LL, 3,
                        entries.size(), "prime");
        check_algebraic(*dividers[base], *bases[base], Integer(0), -7, 3, entries.size(), "zero");
        check_algebraic(*dividers[base], *bases[base], Integer(1), -7, 3, entries.size(), "one");
        check_algebraic(*dividers[base], *bases[base], Integer(-101), -101, 5, entries.size(),
                        "negative");
        // Norms of exactly 2^64 - 1, 2^64, and 3 * 2^64: the first stays in the
        // uint64 tier, the others start above it and step down while dividing.
        check_algebraic(*dividers[base], *bases[base], Integer(UINT64_MAX), 3, 5, entries.size(),
                        "uint64 max");
        const Integer two_to_64 = gnfs::core::pow(Integer(2), 64);
        check_algebraic(*dividers[base], *bases[base], two_to_64, 4, 2, entries.size(), "2^64");
        check_algebraic(*dividers[base], *bases[base], two_to_64 * Integer(3), 4, 2, entries.size(),
                        "3 * 2^64");
        check_algebraic(*dividers[base], *bases[base], largest_prime * largest_root, 4294967290LL,
                        1, entries.size(), "uint64");
        // The projective entry does the dividing: b is a multiple of p and a is
        // not, so the roots of p fail and the entry for the prime at infinity
        // passes.
        for (const uint32_t p : {2U, 7U, 13U, 97U, 199U, 4294967291U}) {
            const Integer norm = gnfs::core::pow(Integer(p), 2) * Integer(3);
            check_algebraic(*dividers[base], *bases[base], norm, 1, p, entries.size(),
                            "projective");
        }
        // Every prefix size of the first few entries.
        const Integer norm = Integer(2) * Integer(3) * Integer(7) * Integer(2147483647U);
        for (size_t prefix = 0; prefix <= 6; ++prefix) {
            check_algebraic(*dividers[base], *bases[base], norm, 6, 1, prefix, "prefix");
        }
    }

    std::mt19937_64 rng(0x1122334455667788ULL);
    size_t checks = 0;
    for (size_t i = 0; i < 6000; ++i) {
        // --- the norm: factor-base prime powers times a residual. The tier
        // picks where the norm starts: below 2^64 twice, between 2^64 and
        // 2^127, or above 2^127.
        const unsigned tier = static_cast<unsigned>(i % 4);
        std::vector<Power> powers;
        if (tier == 3) {
            const uint32_t p = rng() % 2 == 0 ? 2U : 3U;
            const uint64_t exponent = p == 2 ? 128 + rng() % 300 : 81 + rng() % 260;
            powers.push_back({p, static_cast<uint32_t>(exponent)});
        }
        const size_t extra = rng() % 6;
        for (size_t k = 0; k < extra; ++k) {
            const Entry& entry = entries[rng() % entries.size()];
            if (entry.r == PROJECTIVE_ROOT) {
                continue;
            }
            uint32_t exponent = static_cast<uint32_t>(1 + rng() % 3);
            if (tier == 3 && entry.p < 50 && rng() % 3 == 0) {
                exponent = static_cast<uint32_t>(1 + rng() % 70);
            }
            powers.push_back({entry.p, exponent});
        }

        Integer norm(1);
        std::vector<uint32_t> norm_primes;
        const auto record = [&norm_primes](uint32_t p) {
            if (std::find(norm_primes.begin(), norm_primes.end(), p) == norm_primes.end()) {
                norm_primes.push_back(p);
            }
        };
        if (tier < 2) {
            // Below 2^64: a small or a large odd residual, then the powers
            // that still fit.
            uint64_t norm64 = tier == 0 ? static_cast<uint64_t>(1 + rng() % 1000000) : rng() | 1ULL;
            for (const Power& power : powers) {
                const Integer factor = gnfs::core::pow(Integer(power.p), power.exponent);
                if (!factor.fits_uint64()) {
                    continue;
                }
                const uint64_t factor64 = factor.to_uint64();
                if (norm64 > UINT64_MAX / factor64) {
                    continue;
                }
                norm64 *= factor64;
                record(power.p);
            }
            norm = norm64;
        } else {
            if (tier == 2) {
                norm = static_cast<uint64_t>(rng() | 1ULL);
            }
            for (const Power& power : powers) {
                const Integer factor = gnfs::core::pow(Integer(power.p), power.exponent);
                if (tier == 2 && norm.bit_length() + factor.bit_length() > 127) {
                    continue;
                }
                norm *= factor;
                record(power.p);
            }
            if (tier == 2) {
                while (norm.bit_length() <= 64) {
                    norm *= Integer(3);
                    record(3);
                }
            } else if (rng() % 2 == 0) {
                norm *= static_cast<uint64_t>(1 + rng() % 1000000);
            }
        }

        // --- the pair (a, b).
        int64_t a = 0;
        uint64_t b = 0;
        switch (i % 4) {
        case 0: {
            // An unrelated pair; b covers the whole 64-bit range.
            a = static_cast<int64_t>(rng() % (uint64_t{1} << 63));
            b = rng();
            break;
        }
        case 1: {
            // The root condition holds for some small primes of the norm.
            b = rng() % 3 == 0 ? 0 : rng() % 1000;
            uint64_t residue = 0;
            uint64_t modulus = 1;
            for (const uint32_t p : norm_primes) {
                if (p >= 65536 || rng() % 2 == 0) {
                    continue;
                }
                uint64_t root = 0;
                for (const Entry& entry : entries) {
                    if (entry.p == p && entry.r != PROJECTIVE_ROOT) {
                        root = entry.r;
                        break;
                    }
                }
                const uint64_t target = gnfs::util::mul_mod_u64(b % p, root, p);
                merge_residue(residue, modulus, target, p);
            }
            a = static_cast<int64_t>(residue + modulus * (rng() % (INT64_MAX_AS_U64 / modulus)));
            break;
        }
        case 2: {
            // b is zero: the root condition holds for the primes that divide
            // a, and the projective condition for every prime.
            b = 0;
            uint64_t product = 1;
            for (const uint32_t p : norm_primes) {
                if (rng() % 2 == 0 && product <= INT64_MAX_AS_U64 / p) {
                    product *= p;
                }
            }
            a = static_cast<int64_t>(product);
            break;
        }
        default: {
            // b is a multiple of one factor-base prime, so its projective
            // entry passes, and a satisfies one root of the same prime.
            const Entry& entry = entries[rng() % entries.size()];
            const uint64_t modulus = entry.p;
            b = modulus * (rng() % 3 == 0 ? 0 : 1 + rng() % 1000);
            const uint64_t root = entry.r == PROJECTIVE_ROOT ? 0 : entry.r;
            const uint64_t target = gnfs::util::mul_mod_u64(b % modulus, root, modulus);
            a = static_cast<int64_t>(target + modulus * (rng() % (INT64_MAX_AS_U64 / modulus)));
            break;
        }
        }
        if (rng() % 2 == 0) {
            a = -a;
        }
        if (rng() % 4 == 0) {
            norm.negate();
        }
        const size_t prefix = i % 5 == 0 ? rng() % (entries.size() + 3) : entries.size();
        const size_t base = i % bases.size();
        check_algebraic(*dividers[base], *bases[base], norm, a, b, prefix, "random");
        ++checks;
    }
    std::cout << " PASS (" << checks << " random norms)\n";
}

// ----- the factor base must be complete at construction -----

void test_division_rejects_a_grown_factor_base() {
    std::cout << "  a factor base that grew after construction is rejected..." << std::flush;
    FactorBase fb(gnfs::core::FactorBaseParams{10, 10, 10});
    fb.add_rational(2, 1);
    fb.add_algebraic(2, 1, 1);
    const TrialDivider divider(fb);
    (void)divider.divide_rational_u64(8);
    (void)divider.divide_algebraic(Integer(8), 2, 4);

    // A rational prime leaves the algebraic table valid.
    fb.add_rational(3, 1);
    (void)divider.divide_algebraic(Integer(8), 2, 4);
    bool rejected = false;
    try {
        (void)divider.divide_rational_u64(8);
    } catch (const std::logic_error&) {
        rejected = true;
    }
    TEST_ASSERT(rejected);

    fb.add_algebraic(3, 1, 1);
    rejected = false;
    try {
        (void)divider.divide_algebraic(Integer(8), 2, 4);
    } catch (const std::logic_error&) {
        rejected = true;
    }
    TEST_ASSERT(rejected);
    std::cout << " PASS\n";
}

void test_division_rejects_a_replaced_factor_base() {
    std::cout << "  a factor base replaced after construction is rejected..." << std::flush;
    FactorBase fb(gnfs::core::FactorBaseParams{10, 10, 10});
    fb.add_rational(2, 1);
    fb.add_algebraic(2, 1, 1);
    const TrialDivider divider(fb);
    (void)divider.divide_rational_u64(8);
    (void)divider.divide_algebraic(Integer(8), 2, 4);

    // The move assignment leaves one entry on each side, so the counts alone
    // would pass. The primes and the storage differ: without the check of the
    // storage, 9 would be reduced by the reciprocal of 2 and called coprime
    // to 3.
    FactorBase replacement(gnfs::core::FactorBaseParams{10, 10, 10});
    replacement.add_rational(3, 1);
    replacement.add_algebraic(5, 2, 1);
    fb = std::move(replacement);
    bool rejected = false;
    try {
        (void)divider.divide_rational_u64(9);
    } catch (const std::logic_error&) {
        rejected = true;
    }
    TEST_ASSERT(rejected);
    rejected = false;
    try {
        (void)divider.divide_algebraic(Integer(10), 2, 1);
    } catch (const std::logic_error&) {
        rejected = true;
    }
    TEST_ASSERT(rejected);
    std::cout << " PASS\n";
}

} // namespace

int main() {
    int failed = 0;

    std::cout << "=== Trial Division Reciprocal Tests ===\n";

    failed += !run_case(test_mulhi_backends_agree);
    failed += !run_case(test_reciprocal_remainder_matches_hardware);
    failed += !run_case(test_rational_matches_hardware_reference);
    failed += !run_case(test_rational_gmp_fallback_matches_hardware_reference);
    failed += !run_case(test_algebraic_matches_norm_first_reference);
    failed += !run_case(test_division_rejects_a_grown_factor_base);
    failed += !run_case(test_division_rejects_a_replaced_factor_base);

    if (failed != 0) {
        std::cout << failed << " test case(s) failed" << std::endl;
        return 1;
    }

    std::cout << "=== All Trial Division Reciprocal Tests PASSED ===\n";
    return 0;
}
