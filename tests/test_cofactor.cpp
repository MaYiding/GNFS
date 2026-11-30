// test_cofactor.cpp - Test cofactorization components

#include <gnfs/cofactor/cofactorizer.hpp>
#include <gnfs/cofactor/smooth_check.hpp>
#include <gnfs/cofactor/trial_division.hpp>
#include <gnfs/core/polynomial_context.hpp>
#include <gnfs/factor_base/builder.hpp>
#include <gnfs/relation/filter.hpp>

#include "support/test_assert.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using gnfs::test::run_case;
using namespace gnfs;
using namespace gnfs::cofactor;
using namespace gnfs::relation;

[[noreturn]] static void check_failed(const char* expression, int line) {
    const std::string message = "CHECK failed at line " + std::to_string(line) + ": " + expression;
    std::cerr << message << '\n';
    throw std::runtime_error(message);
}

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition))                                                                          \
            check_failed(#condition, __LINE__);                                                    \
    } while (false)

// Test primality checking
void test_primality() {
    std::cout << "Testing primality check..." << std::endl;

    // Small primes
    TEST_ASSERT(is_probable_prime_u64(2));
    TEST_ASSERT(is_probable_prime_u64(3));
    TEST_ASSERT(is_probable_prime_u64(5));
    TEST_ASSERT(is_probable_prime_u64(7));
    TEST_ASSERT(is_probable_prime_u64(11));
    TEST_ASSERT(is_probable_prime_u64(13));
    TEST_ASSERT(is_probable_prime_u64(97));
    TEST_ASSERT(is_probable_prime_u64(101));

    // Non-primes
    TEST_ASSERT(!is_probable_prime_u64(0));
    TEST_ASSERT(!is_probable_prime_u64(1));
    TEST_ASSERT(!is_probable_prime_u64(4));
    TEST_ASSERT(!is_probable_prime_u64(6));
    TEST_ASSERT(!is_probable_prime_u64(9));
    TEST_ASSERT(!is_probable_prime_u64(15));
    TEST_ASSERT(!is_probable_prime_u64(100));

    // Large primes
    TEST_ASSERT(is_probable_prime_u64(104729));   // 10000th prime
    TEST_ASSERT(is_probable_prime_u64(1299709));  // 100000th prime
    TEST_ASSERT(is_probable_prime_u64(15485863)); // 1000000th prime

    // Large non-primes
    TEST_ASSERT(!is_probable_prime_u64(104729 * 2));
    TEST_ASSERT(!is_probable_prime_u64(1299709 * 3));

    std::cout << "  Primality check: PASSED" << std::endl;
}

// Independent oracle for the small-number primality shortcut.
void test_small_primality_oracle() {
    std::cout << "Testing small primality against independent trial division..." << std::endl;
    for (uint64_t n = 0; n <= 1000; ++n) {
        bool prime = n >= 2;
        for (uint64_t divisor = 2; divisor <= n / divisor; ++divisor) {
            if (n % divisor == 0) {
                prime = false;
                break;
            }
        }
        CHECK(is_probable_prime_u64(n) == prime);
        CHECK(is_probable_prime(core::Integer(n)) == prime);
    }
    std::cout << "  Small primality oracle: PASSED (1001 inputs)" << std::endl;
}

void test_small_composite_classification() {
    std::cout << "Testing small composite cofactor classification..." << std::endl;
    // Both residuals fit B^2 and have only prime factors within B. Treating
    // either residual as prime incorrectly rejects it as larger than B.
    const auto square = classify_cofactor(core::Integer(49), 7);
    const auto semiprime = classify_cofactor(core::Integer(77), 11);
    CHECK(square.type == CofactorClass::PrimePower);
    CHECK(square.factor1 == 7 && square.power == 2);
    CHECK(semiprime.type == CofactorClass::Semiprime);
    CHECK(semiprime.factor1 == 7 && semiprime.factor2 == 11);
    std::cout << "  Small composite classification: PASSED" << std::endl;
}

// A perfect power may first be found with a composite base, such as 81 = 9^2.
// Classification must recover the prime base and retain the full valuation.
void test_nested_prime_power_classification() {
    std::cout << "Testing nested prime-power classification..." << std::endl;
    const auto fourth_power = classify_cofactor(core::Integer(81), 9);
    CHECK(fourth_power.type == CofactorClass::PrimePower);
    CHECK(fourth_power.factor1 == 3 && fourth_power.power == 4);

    // Construct every representable exponent for these known primes. GMP
    // supplies the independent bound and product oracles, including p^6,
    // p^12, and powers near UINT64_MAX.
    for (uint64_t prime : {2u, 3u, 5u, 7u, 11u, 13u, 17u, 251u, 65521u}) {
        uint64_t value = prime;
        for (uint8_t exponent = 2; value <= UINT64_MAX / prime; ++exponent) {
            value *= prime;
            const core::Integer input(value);
            core::Integer bound;
            mpz_sqrt(bound.get_mpz(), input.get_mpz());
            if (bound * bound < input)
                bound += core::Integer(1);
            const auto cls = classify_cofactor(input, bound.to_uint64());
            CHECK(cls.type == CofactorClass::PrimePower);
            CHECK(cls.factor1 == prime && cls.power == exponent);
            CHECK(core::pow(core::Integer(cls.factor1), cls.power) == input);
            // Recovering the primitive base must not widen the B^2 window.
            CHECK(classify_cofactor(input, bound.to_uint64() - 1).type == CofactorClass::TooLarge);
        }
    }

    // An irreducible composite base must not become a single-prime result.
    for (uint64_t base : {15u, 21u, 35u}) {
        for (uint32_t exponent : {2u, 4u, 6u}) {
            const auto cls =
                classify_cofactor(core::pow(core::Integer(base), exponent), UINT64_MAX);
            CHECK(cls.type == CofactorClass::Composite);
        }
    }

    // Crossing UINT64_MAX must preserve the same classification contract.
    // The final case approaches the 128-bit limit imposed by uint64 B^2.
    const std::pair<uint64_t, uint32_t> wide_powers[] = {
        {2, 64}, {2, 127}, {65537, 4}, {65537, 6}, {251, 12}, {3, 80}, {4294967291, 4}};
    for (const auto& [prime, exponent] : wide_powers) {
        const core::Integer input = core::pow(core::Integer(prime), exponent);
        CHECK(!input.fits_uint64());
        core::Integer bound;
        mpz_sqrt(bound.get_mpz(), input.get_mpz());
        if (bound * bound < input)
            bound += core::Integer(1);
        CHECK(bound.fits_uint64());
        const auto cls = classify_cofactor(input, bound.to_uint64());
        CHECK(cls.type == CofactorClass::PrimePower);
        CHECK(cls.factor1 == prime && cls.power == exponent);
        CHECK(core::pow(core::Integer(cls.factor1), cls.power) == input);
        CHECK(classify_cofactor(input, bound.to_uint64() - 1).type == CofactorClass::TooLarge);
    }
    const std::pair<uint64_t, uint32_t> wide_composites[] = {{6, 26}, {15, 20}, {35, 20}};
    for (const auto& [base, exponent] : wide_composites) {
        const core::Integer input = core::pow(core::Integer(base), exponent);
        CHECK(!input.fits_uint64());
        CHECK(classify_cofactor(input, UINT64_MAX).type == CofactorClass::Composite);
    }
    CHECK(classify_cofactor(core::pow(core::Integer(2), 128), UINT64_MAX).type ==
          CofactorClass::TooLarge);

    // Check both sides of valid small and wide candidates through the seeded
    // public path. Prime powers must not consume an ECM randomness schedule.
    struct NoRandomness final : CofactorSeedProvider {
        CofactorSeed256 seed_for(const CofactorSeedRequestV1&) const override {
            throw std::runtime_error("prime-power classification requested randomness");
        }
    } no_randomness;
    for (uint64_t prime : {3u, 65537u}) {
        const core::Integer input = core::pow(core::Integer(prime), 4);
        const core::Integer m = input + core::Integer(1);
        core::PolynomialContext ctx(core::Integer(101), {-m, core::Integer(1)}, m);
        CHECK(ctx.verify());
        CHECK(ctx.rational_value(1, 1) == -input && ctx.algebraic_norm(1, 1) == -input);
        factor_base::FactorBase fb(core::FactorBaseParams{2, 2, prime * prime});
        Cofactorizer verifier(ctx, fb);
        const auto relation = verifier.verify(1, 1, 0, 0, {}, no_randomness);
        CHECK(relation.has_value());
        CHECK(relation->rational_factors.empty() && relation->algebraic_factors.empty());
        CHECK(relation->rational_large_prime.size() == 1);
        CHECK(relation->algebraic_large_prime.size() == 1);
        const auto& rational = relation->rational_large_prime.front();
        const auto& algebraic = relation->algebraic_large_prime.front();
        CHECK(rational.p == prime && rational.e == 4);
        CHECK(algebraic.p == prime && algebraic.r == 1 && algebraic.e == 4);
        CHECK(core::pow(core::Integer(rational.p), rational.e) == input);
        CHECK(core::pow(core::Integer(algebraic.p), algebraic.e) == input);
        CHECK(verifier.stats().full_relations == 1);

        CofactorizerConfig disabled;
        disabled.allow_1lp = false;
        Cofactorizer rejecting(ctx, fb, disabled);
        CHECK(!rejecting.verify(1, 1).has_value());
    }
    std::cout << "  Nested prime-power classification: PASSED" << std::endl;
}

void test_wide_signed_algebraic_norm() {
    using core::Integer;
    constexpr int64_t base = (int64_t{1} << 24) + 1; // 97 * 257 * 673
    factor_base::FactorBase fb(core::FactorBaseParams{2, 673, 1000});
    fb.add_rational(2, 1);
    for (uint32_t prime : {97u, 257u, 673u})
        fb.add_algebraic(prime, 0, 1);

    for (const int sign : {-1, 1}) {
        const int64_t a = sign * base;
        // f(x) = x^3 + x - a, so f(a) = a^3 and |a - m| = 2^24.
        core::PolynomialContext ctx(
            Integer(base - 2), {Integer(-a), Integer(1), Integer(0), Integer(1)}, Integer(sign));
        CHECK(ctx.verify());
        CHECK(ctx.algebraic_norm(a, 1) == core::pow(Integer(a), 3));
        Cofactorizer verifier(ctx, fb);
        const auto rel = verifier.verify(a, 1);
        CHECK(rel.has_value());
        CHECK(rel->rational_factors == std::vector<uint32_t>(24, 0));
        CHECK((rel->algebraic_factors == std::vector<uint32_t>{0, 0, 0, 1, 1, 1, 2, 2, 2}));
        CHECK(rel->rational_large_prime.empty());
        CHECK(rel->algebraic_large_prime.empty());
    }
}

void test_full_factor_base_valuations() {
    using core::Integer;
    const Integer power = core::pow(Integer(2), 256);
    // f(1) = power and f(m) = 2 * power * N. Both sides of (1, 1)
    // have magnitude 2^256, with 2 in the factor base on both sides.
    const Integer n = power + Integer(5);
    const Integer m = power + Integer(1);
    core::PolynomialContext ctx(n, {Integer(-8), power + Integer(7), Integer(1)}, m);
    CHECK(ctx.verify());
    CHECK(ctx.rational_value(1, 1) == -power);
    CHECK(ctx.algebraic_norm(1, 1) == power);
    CHECK(core::gcd(power, n).is_one());
    factor_base::FactorBaseBuilder::Options options;
    options.rational_bound = 2;
    options.algebraic_bound = 2;
    options.parallel = false;
    const auto fb = factor_base::FactorBaseBuilder::build(ctx, options);
    const auto rat_index = fb.find_rational(2);
    const auto alg_index = fb.find_algebraic(2, 1);
    CHECK(rat_index.has_value() && alg_index.has_value());
    TrialDivider divider(fb);
    for (const unsigned exponent : {254u, 255u, 256u, 510u, 511u}) {
        const Integer magnitude = core::pow(Integer(2), exponent) * Integer(3);
        const auto check_valuation = [&](const TrialDivisionResult& divided, uint32_t column) {
            CHECK(divided.cofactor == Integer(3));
            CHECK(divided.factor_indices.size() == divided.exponents.size());
            unsigned recovered = 0;
            for (size_t i = 0; i < divided.factor_indices.size(); ++i) {
                CHECK(divided.factor_indices[i] == column);
                CHECK(divided.exponents[i] > 0);
                recovered += divided.exponents[i];
            }
            CHECK(recovered == exponent);
        };
        check_valuation(divider.divide_rational(-magnitude), *rat_index);
        check_valuation(divider.divide_algebraic(magnitude, 1, 1), *alg_index);
    }
    CofactorizerConfig config;
    config.allow_1lp = false;
    config.allow_2lp = false;
    config.allow_3lp = false;
    Cofactorizer cofactorizer(ctx, fb, config);
    const auto relation = cofactorizer.verify(1, 1);
    CHECK(relation.has_value());
    CHECK(relation->rational_factors == std::vector<uint32_t>(256, *rat_index));
    CHECK(relation->algebraic_factors == std::vector<uint32_t>(256, *alg_index));
    CHECK(relation->rational_large_prime.empty());
    CHECK(relation->algebraic_large_prime.empty());

    factor_base::FactorBase mixed(core::FactorBaseParams{3, 3, 100});
    mixed.add_rational(2, 1);
    mixed.add_rational(3, 1);
    mixed.add_algebraic(2, 1, 1);
    mixed.add_algebraic(3, 1, 1);
    TrialDivider mixed_divider(mixed);
    const Integer product = core::pow(Integer(2), 255) * core::pow(Integer(3), 256) * Integer(5);
    const auto rational = mixed_divider.divide_rational(product);
    const auto algebraic = mixed_divider.divide_algebraic(product, 1, 1);
    for (const auto* result : {&rational, &algebraic}) {
        CHECK(result->cofactor == Integer(5));
        CHECK((result->factor_indices == std::vector<uint32_t>{0, 1, 1}));
        CHECK((result->exponents == std::vector<uint8_t>{255, 255, 1}));
    }
}

void test_relation_factor_count_limit() {
    using core::Integer;
    constexpr uint32_t limit = core::Relation::MAX_SERIALIZED_FACTORS;
    factor_base::FactorBase fb(core::FactorBaseParams{2, 2, 100});
    fb.add_rational(2, 1);
    fb.add_algebraic(2, 1, 1);
    for (const uint32_t exponent : {limit, limit + 1}) {
        const Integer t = core::pow(Integer(2), exponent);
        core::PolynomialContext both(t + Integer(5), {Integer(-8), t + Integer(7), Integer(1)},
                                     t + Integer(1));
        CHECK(both.verify());
        Cofactorizer verifier(both, fb);
        const auto relation = verifier.verify(1, 1);
        if (exponent == limit) {
            CHECK(relation.has_value());
            CHECK(relation->rational_factors.size() == limit);
            CHECK(relation->algebraic_factors.size() == limit);
            std::ostringstream serialized;
            relation->serialize(serialized);
            CHECK(serialized.good() && serialized.tellp() > 0);
        } else {
            CHECK(!relation.has_value());
            CHECK(verifier.stats().rational_rejects == 1);
            CHECK(verifier.stats().full_relations == 0);
        }
    }

    // Keep the rational value at -1 to reach the algebraic-side limit.
    // f(2) = 143 and f(1) = t.
    const Integer t = core::pow(Integer(2), limit + 1);
    core::PolynomialContext algebraic(
        Integer(143), {t + t - Integer(141), Integer(140) - t, Integer(1)}, Integer(2));
    CHECK(algebraic.verify());
    CHECK(algebraic.rational_value(1, 1) == Integer(-1));
    CHECK(algebraic.algebraic_norm(1, 1) == t);
    Cofactorizer verifier(algebraic, fb);
    CHECK(!verifier.verify(1, 1).has_value());
    CHECK(verifier.stats().algebraic_rejects == 1);
    CHECK(verifier.stats().full_relations == 0);
}

void test_large_valuation_outside_sieve_prefix() {
    using core::Integer;
    constexpr uint32_t exponent = core::Relation::MAX_SERIALIZED_LARGE_PRIMES * UINT8_MAX + 1;
    const Integer t = core::pow(Integer(3), exponent);
    core::PolynomialContext ctx(Integer(143), {t + t - Integer(141), Integer(140) - t, Integer(1)},
                                Integer(2));
    CHECK(ctx.verify() && ctx.algebraic_norm(1, 1) == t);
    factor_base::FactorBase fb(core::FactorBaseParams{2, 2, 100});
    fb.add_algebraic(3, 1, 1);
    fb.set_sieve_algebraic_count_explicit(0);
    CofactorizerConfig config;
    config.allow_1lp = config.allow_2lp = config.allow_3lp = false;
    Cofactorizer verifier(ctx, fb, config);
    // With no designated special-q, this factor is outside the trial prefix.
    CHECK(!verifier.verify(1, 1).has_value());
    CHECK(verifier.stats().algebraic_rejects == 1);
}

// Test perfect power detection
void test_perfect_power() {
    std::cout << "Testing perfect power detection..." << std::endl;

    uint64_t base;
    uint8_t exp;

    // Perfect squares
    TEST_ASSERT(is_perfect_power(4, base, exp) && base == 2 && exp == 2);
    TEST_ASSERT(is_perfect_power(9, base, exp) && base == 3 && exp == 2);
    TEST_ASSERT(is_perfect_power(16, base, exp)); // 2^4
    TEST_ASSERT(is_perfect_power(25, base, exp) && base == 5 && exp == 2);
    TEST_ASSERT(is_perfect_power(49, base, exp) && base == 7 && exp == 2);

    // Perfect cubes
    TEST_ASSERT(is_perfect_power(8, base, exp) && base == 2 && exp == 3);
    TEST_ASSERT(is_perfect_power(27, base, exp) && base == 3 && exp == 3);
    TEST_ASSERT(is_perfect_power(64, base, exp)); // 2^6 or 4^3
    TEST_ASSERT(is_perfect_power(125, base, exp) && base == 5 && exp == 3);

    // Higher powers
    TEST_ASSERT(is_perfect_power(32, base, exp) && base == 2 && exp == 5);
    TEST_ASSERT(is_perfect_power(243, base, exp) && base == 3 && exp == 5);

    // Perfect square check
    uint64_t root;
    TEST_ASSERT(is_perfect_square(1, root) && root == 1);
    TEST_ASSERT(is_perfect_square(4, root) && root == 2);
    TEST_ASSERT(is_perfect_square(9, root) && root == 3);
    TEST_ASSERT(is_perfect_square(100, root) && root == 10);
    TEST_ASSERT(!is_perfect_square(2, root));
    TEST_ASSERT(!is_perfect_square(3, root));
    TEST_ASSERT(!is_perfect_square(5, root));

    std::cout << "  Perfect power detection: PASSED" << std::endl;
}

// Test Pollard's rho factorization
void test_pollard_rho() {
    std::cout << "Testing Pollard's rho..." << std::endl;

    // Small semiprimes
    uint64_t f;

    f = pollard_rho(15); // 3 * 5
    TEST_ASSERT(f == 3 || f == 5);

    f = pollard_rho(21); // 3 * 7
    TEST_ASSERT(f == 3 || f == 7);

    f = pollard_rho(35); // 5 * 7
    TEST_ASSERT(f == 5 || f == 7);

    f = pollard_rho(77); // 7 * 11
    TEST_ASSERT(f == 7 || f == 11);

    // Larger semiprimes
    f = pollard_rho(1147); // 31 * 37
    TEST_ASSERT(f == 31 || f == 37);

    f = pollard_rho(10403); // 101 * 103
    TEST_ASSERT(f == 101 || f == 103);

    // Edge cases
    CHECK(pollard_rho(0) == 1);                              // no factor for zero
    CHECK(pollard_rho(1) == 1);                              // no factor for one
    TEST_ASSERT(pollard_rho(4) == 2);                        // 2^2
    TEST_ASSERT(pollard_rho(6) == 2 || pollard_rho(6) == 3); // 2 * 3

    // n = p² 边界:Pollard rho 的 cycle structure 在素数平方下可能退化,
    // 需验证多次重试(13 个 c 值)能找到唯一素因子 p。
    f = pollard_rho(49); // 7^2
    TEST_ASSERT(f == 7);
    f = pollard_rho(169); // 13^2
    TEST_ASSERT(f == 13);
    f = pollard_rho(10609); // 103^2
    TEST_ASSERT(f == 103);
    f = pollard_rho(1018081); // 1009^2 (中等大小,需 Brent batch GCD 顺利)
    TEST_ASSERT(f == 1009);

    // The iteration limit is a hard total across all polynomial retries and
    // includes the individual backtracking evaluations. Four evaluations do
    // not let 35 reach the second c retry, while six do find factor 5.
    CHECK(pollard_rho(35, 4) == 1);
    CHECK(pollard_rho(35, 6) == 5);

    // A batch GCD can report n at the budget boundary. Backtracking must not
    // overrun that boundary: six evaluations are insufficient for 49, while
    // a larger shared budget still finds factor 7.
    CHECK(pollard_rho(49, 6) == 1);
    CHECK(pollard_rho(49, 10) == 7);

    std::cout << "  Pollard's rho: PASSED" << std::endl;
}

// Test cofactor classification
void test_cofactor_classification() {
    std::cout << "Testing cofactor classification..." << std::endl;

    uint64_t lpb = 1000000; // Large prime bound = 10^6

    // Smooth (cofactor = 1)
    core::Integer one(1);
    auto cls = classify_cofactor(one, lpb);
    TEST_ASSERT(cls.type == CofactorClass::Smooth);

    // Single prime within bound
    core::Integer prime_small(997);
    cls = classify_cofactor(prime_small, lpb);
    TEST_ASSERT(cls.type == CofactorClass::Prime);
    TEST_ASSERT(cls.factor1 == 997);

    // Single prime at bound
    core::Integer prime_at_bound(999983); // largest 6-digit prime
    cls = classify_cofactor(prime_at_bound, lpb);
    TEST_ASSERT(cls.type == CofactorClass::Prime);

    // Single prime above bound
    core::Integer prime_large(1000003); // first 7-digit prime
    cls = classify_cofactor(prime_large, lpb);
    TEST_ASSERT(cls.type == CofactorClass::TooLarge);

    // Prime power
    core::Integer prime_power(static_cast<unsigned long long>(997 * 997));
    cls = classify_cofactor(prime_power, lpb);
    TEST_ASSERT(cls.type == CofactorClass::PrimePower);
    TEST_ASSERT(cls.factor1 == 997);
    TEST_ASSERT(cls.power == 2);

    // Semiprime within bound - use factors with different sizes for easier factoring
    // 101 * 103 = 10403 (Pollard's rho handles this well)
    core::Integer semiprime(static_cast<unsigned long long>(101 * 103));
    cls = classify_cofactor(semiprime, lpb);
    TEST_ASSERT(cls.type == CofactorClass::Semiprime);
    TEST_ASSERT((cls.factor1 == 101 && cls.factor2 == 103) ||
                (cls.factor1 == 103 && cls.factor2 == 101));

    // Too large (> lpb^2)
    core::Integer too_large(static_cast<unsigned long long>(lpb) * lpb + 1);
    cls = classify_cofactor(too_large, lpb);
    TEST_ASSERT(cls.type == CofactorClass::TooLarge);

    std::cout << "  Cofactor classification: PASSED" << std::endl;
}

// Test trial division
void test_trial_division() {
    std::cout << "Testing trial division..." << std::endl;

    // Create a simple polynomial and factor base
    // f(x) = x^2 - 143 where N = 143 = 11 * 13
    // m = 12 since f(12) = 144 - 143 = 1 ≡ 1 (mod 143)
    // We use N=143 so that small primes 2,3,5,7 are NOT excluded from factor base
    std::vector<core::Integer> coeffs;
    coeffs.push_back(core::Integer(static_cast<int64_t>(-143))); // constant term
    coeffs.push_back(core::Integer(static_cast<int64_t>(0)));    // x term
    coeffs.push_back(core::Integer(static_cast<int64_t>(1)));    // x^2 term

    core::Integer N(static_cast<int64_t>(143)); // 11 * 13, so 2,3,5,7 are in factor base
    core::Integer M(static_cast<int64_t>(12));
    core::PolynomialContext ctx(std::move(N), std::move(coeffs), std::move(M));

    // Build factor base
    factor_base::FactorBaseBuilder::Options opts;
    opts.rational_bound = 100;
    opts.algebraic_bound = 100;

    auto fb = factor_base::FactorBaseBuilder::build(ctx, opts);

    // Test trial division
    TrialDivider divider(fb);

    // Test with 2 * 3 * 5 * 7 = 210
    core::Integer value(210);
    auto result = divider.divide_rational(std::move(value));

    TEST_ASSERT(result.is_smooth);                  // 210 should be smooth over small primes
    TEST_ASSERT(result.factor_indices.size() >= 4); // 2, 3, 5, 7

    // Test with a number that has a cofactor
    core::Integer value2(210 * 101); // 101 is prime > 100
    result = divider.divide_rational(std::move(value2));

    TEST_ASSERT(!result.is_smooth); // Should have cofactor 101
    // Safety check: ensure cofactor fits before converting
    if (!result.cofactor.fits_uint64()) {
        std::cerr << "  ERROR: cofactor doesn't fit in uint64: " << result.cofactor.to_string()
                  << std::endl;
        TEST_ASSERT(false);
    }
    TEST_ASSERT(result.cofactor.to_uint64() == 101);

    std::cout << "  Trial division: PASSED" << std::endl;
}

void test_quick_divide_remainder() {
    factor_base::FactorBase fb(core::FactorBaseParams{3, 3, 100});
    fb.add_rational(2, 1);
    fb.add_rational(3, 1);
    TrialDivider divider(fb);
    CHECK(divider.quick_divide(core::Integer(0)).is_zero());
    CHECK(divider.quick_divide(core::Integer(0), 0).is_zero());
    CHECK(divider.quick_divide(core::Integer(-84), 1) == core::Integer(21));
    CHECK(divider.quick_divide(core::Integer(-84)) == core::Integer(7));
}

// Test relation filter
void test_relation_filter() {
    std::cout << "Testing relation filter..." << std::endl;

    // Create some test relations
    std::vector<core::Relation> relations;

    // Relation 1: has large prime 1001 (singleton)
    core::Relation rel1(1, 1);
    rel1.rational_large_prime.push_back(core::PrimePower{1001, 1});
    relations.push_back(std::move(rel1));

    // Relation 2: has large prime 1003 (appears twice)
    core::Relation rel2(2, 1);
    rel2.rational_large_prime.push_back(core::PrimePower{1003, 1});
    relations.push_back(std::move(rel2));

    // Relation 3: also has large prime 1003
    core::Relation rel3(3, 1);
    rel3.rational_large_prime.push_back(core::PrimePower{1003, 1});
    relations.push_back(std::move(rel3));

    // Relation 4: no large primes (full relation)
    core::Relation rel4(4, 1);
    relations.push_back(std::move(rel4));

    // Relation 5: has large prime 1007 (singleton)
    core::Relation rel5(5, 1);
    rel5.algebraic_large_prime.push_back(core::PrimePower{1007, 1});
    relations.push_back(std::move(rel5));

    // Filter
    FilterConfig config;
    config.remove_singletons = true;
    config.max_passes = 5;

    RelationFilter filter(config);
    auto filtered = filter.filter(std::move(relations));

    // Should remove rel1 (singleton 1001) and rel5 (singleton 1007)
    // Keep rel2, rel3 (share 1003), rel4 (no LP)
    TEST_ASSERT(filtered.size() == 3);

    auto& stats = filter.stats();
    TEST_ASSERT(stats.input_relations == 5);
    TEST_ASSERT(stats.output_relations == 3);
    TEST_ASSERT(stats.singletons_removed == 2);

    std::cout << "  Relation filter: PASSED" << std::endl;
}

// Test large prime counting
void test_large_prime_counting() {
    std::cout << "Testing large prime counting..." << std::endl;

    std::vector<core::Relation> relations;

    // Create relations with various large primes
    core::Relation rel1(1, 1);
    rel1.rational_large_prime.push_back(core::PrimePower{101, 1});
    rel1.rational_large_prime.push_back(core::PrimePower{103, 1});
    relations.push_back(std::move(rel1));

    core::Relation rel2(2, 1);
    rel2.rational_large_prime.push_back(core::PrimePower{101, 1});
    rel2.algebraic_large_prime.push_back(core::PrimePower{107, 1});
    relations.push_back(std::move(rel2));

    core::Relation rel3(3, 1);
    rel3.algebraic_large_prime.push_back(core::PrimePower{107, 1});
    rel3.algebraic_large_prime.push_back(core::PrimePower{109, 1});
    relations.push_back(std::move(rel3));

    // Count large primes
    auto counts = RelationFilter::count_large_primes(relations);

    // 101 (rat) appears 2 times
    LargePrimeKey key_101_rat{101, 0, false};
    TEST_ASSERT(counts[key_101_rat] == 2);

    // 103 (rat) appears 1 time
    LargePrimeKey key_103_rat{103, 0, false};
    TEST_ASSERT(counts[key_103_rat] == 1);

    // 107 (alg) appears 2 times
    LargePrimeKey key_107_alg{107, 0, true};
    TEST_ASSERT(counts[key_107_alg] == 2);

    // 109 (alg) appears 1 time
    LargePrimeKey key_109_alg{109, 0, true};
    TEST_ASSERT(counts[key_109_alg] == 1);

    // Get unique primes
    auto unique = RelationFilter::get_unique_large_primes(relations);
    TEST_ASSERT(unique.size() == 4); // 101, 103, 107, 109

    std::cout << "  Large prime counting: PASSED" << std::endl;
}

// Cofactorizer statistics must classify the effective GF(2) LP support, not
// the number of raw PrimePower entries. CHECK remains active under NDEBUG.
void test_effective_large_prime_stats() {
    std::cout << "Testing effective large prime statistics..." << std::endl;

    std::vector<core::Integer> coeffs;
    coeffs.emplace_back(static_cast<int64_t>(-1));
    coeffs.emplace_back(static_cast<int64_t>(1));
    core::PolynomialContext ctx(core::Integer(15), std::move(coeffs), core::Integer(1));

    core::FactorBaseParams params;
    params.large_prime_bound = 1000;
    factor_base::FactorBase fb(params);
    Cofactorizer cofactorizer(ctx, fb);

    core::Relation even_exponent(7, 8);
    even_exponent.rational_large_prime.push_back(core::PrimePower{101, 0, 2});
    cofactorizer.update_stats(even_exponent);

    core::Relation repeated_key(9, 10);
    repeated_key.algebraic_large_prime.push_back(core::PrimePower{103, 7, 1});
    repeated_key.algebraic_large_prime.push_back(core::PrimePower{103, 7, 1});
    cofactorizer.update_stats(repeated_key);

    core::Relation three_lp(11, 12);
    three_lp.rational_large_prime.push_back(core::PrimePower{107, 0, 1});
    three_lp.rational_large_prime.push_back(core::PrimePower{109, 0, 1});
    three_lp.algebraic_large_prime.push_back(core::PrimePower{113, 5, 1});
    cofactorizer.update_stats(three_lp);

    const auto stats = cofactorizer.stats();
    CHECK(stats.full_relations == 2);
    CHECK(stats.partial_1lp == 0);
    CHECK(stats.partial_2lp == 0);
    CHECK(stats.partial_3lp == 1);

    std::cout << "  Effective large prime statistics: PASSED" << std::endl;
}

// Test relation requirement calculation
void test_relation_requirements() {
    std::cout << "Testing relation requirements..." << std::endl;

    // Factor base size = 1000, unique large primes = 500
    size_t fb_size = 1000;
    size_t ulp = 500;

    size_t required = required_relations(fb_size, ulp, 1.05);
    // Expected: (1000 + 500) * 1.05 + 1 = 1575 + 1 = 1576
    TEST_ASSERT(required == 1576);

    // Test has_enough_relations
    TEST_ASSERT(!has_enough_relations(1500, fb_size, ulp, 1.05));
    TEST_ASSERT(has_enough_relations(1576, fb_size, ulp, 1.05));
    TEST_ASSERT(has_enough_relations(2000, fb_size, ulp, 1.05));

    std::cout << "  Relation requirements: PASSED" << std::endl;
}

// Test separate_relations
void test_separate_relations() {
    std::cout << "Testing relation separation..." << std::endl;

    std::vector<core::Relation> relations;

    // Full relation (no large primes)
    core::Relation full1(1, 1);
    relations.push_back(std::move(full1));

    // Partial relation (has large primes)
    core::Relation partial1(2, 1);
    partial1.rational_large_prime.push_back(core::PrimePower{101, 1});
    relations.push_back(std::move(partial1));

    // Another full relation
    core::Relation full2(3, 1);
    relations.push_back(std::move(full2));

    // Another partial
    core::Relation partial2(4, 1);
    partial2.algebraic_large_prime.push_back(core::PrimePower{103, 1});
    partial2.algebraic_large_prime.push_back(core::PrimePower{107, 1});
    relations.push_back(std::move(partial2));

    auto separated = separate_relations(std::move(relations));

    TEST_ASSERT(separated.full.size() == 2);
    TEST_ASSERT(separated.partial.size() == 2);

    // Verify full relations have no large primes
    for (const auto& rel : separated.full) {
        TEST_ASSERT(rel.is_full());
    }

    // Verify partial relations have large primes
    for (const auto& rel : separated.partial) {
        TEST_ASSERT(!rel.is_full());
    }

    std::cout << "  Relation separation: PASSED" << std::endl;
}

// Test quick cofactor check
void test_quick_cofactor_check() {
    std::cout << "Testing quick cofactor check..." << std::endl;

    uint64_t lpb = 1000;

    // Smooth
    core::Integer c1(1);
    TEST_ASSERT(quick_cofactor_check(c1, lpb, true));

    // Single LP within bound
    core::Integer c2(500);
    TEST_ASSERT(quick_cofactor_check(c2, lpb, true));

    // Single LP at bound
    core::Integer c3(1000);
    TEST_ASSERT(quick_cofactor_check(c3, lpb, true));

    // 2LP within bound^2
    core::Integer c4(500 * 600); // 300000 < 1000000
    TEST_ASSERT(quick_cofactor_check(c4, lpb, true));

    // 2LP at bound^2
    core::Integer c5(static_cast<unsigned long long>(lpb * lpb));
    TEST_ASSERT(quick_cofactor_check(c5, lpb, true));

    // Too large for 2LP
    core::Integer c6(static_cast<unsigned long long>(lpb * lpb + 1));
    TEST_ASSERT(!quick_cofactor_check(c6, lpb, true));

    // 2LP disabled
    core::Integer c7(500 * 600);
    TEST_ASSERT(!quick_cofactor_check(c7, lpb, false)); // > lpb, 2LP disabled

    std::cout << "  Quick cofactor check: PASSED" << std::endl;
}

// Test lpb² overflow protection for large_prime_bound > 2^32
// Bug: large_prime_bound * large_prime_bound overflows uint64 when lpb > ~4.29e9
// causing valid 2LP cofactors to be incorrectly rejected
void test_lpb_squared_overflow() {
    std::cout << "Testing lpb² overflow protection..." << std::endl;

    // lpb = 5×10^9 > 2^32 (4.29×10^9)
    // Real lpb² = 2.5×10^19 (overflows uint64_t, max ≈ 1.84×10^19)
    // Without fix, lpb*lpb wraps to ≈6.55×10^18
    uint64_t lpb = 5000000000ULL;

    // --- quick_cofactor_check tests ---

    // Case 1: cofactor = 1e19, between overflowed lpb² and real lpb²
    // 1e19 > 6.55e18 (overflowed) but < 2.5e19 (real)
    // Without fix: rejected. With fix: accepted as potential 2LP.
    core::Integer cof_in_range(static_cast<uint64_t>(10000000000000000000ULL));
    TEST_ASSERT(quick_cofactor_check(cof_in_range, lpb, true) &&
                "Cofactor in valid 2LP range must not be rejected due to overflow");

    // Case 2: cofactor = 1.8e19, near UINT64_MAX but still < real lpb²
    core::Integer cof_near_max(static_cast<uint64_t>(18000000000000000000ULL));
    TEST_ASSERT(quick_cofactor_check(cof_near_max, lpb, true) &&
                "Cofactor near UINT64_MAX but below real lpb² must pass");

    // Case 3: cofactor > real lpb² (as Integer, since 3e19 > UINT64_MAX)
    core::Integer cof_too_large("30000000000000000000"); // 3e19 > 2.5e19
    TEST_ASSERT(!quick_cofactor_check(cof_too_large, lpb, true) &&
                "Cofactor above real lpb² must be rejected");

    // Case 4: single LP within bound still works
    core::Integer cof_single_lp(static_cast<uint64_t>(4000000000ULL));
    TEST_ASSERT(quick_cofactor_check(cof_single_lp, lpb, true) &&
                "Single LP within bound must pass");

    // Case 5: 2LP disabled, cofactor > lpb should fail
    core::Integer cof_above_lpb(static_cast<uint64_t>(6000000000ULL));
    TEST_ASSERT(!quick_cofactor_check(cof_above_lpb, lpb, false) &&
                "With 2LP disabled, cofactor > lpb must fail");

    // --- classify_cofactor tests ---

    // Case 6: classify_cofactor must NOT prematurely return TooLarge
    auto cls = classify_cofactor(cof_in_range, lpb);
    TEST_ASSERT(cls.type != CofactorClass::TooLarge &&
                "classify_cofactor must not return TooLarge for cofactor < real lpb²");

    // Case 7: cofactor > real lpb² should be TooLarge
    auto cls2 = classify_cofactor(cof_too_large, lpb);
    TEST_ASSERT(cls2.type == CofactorClass::TooLarge &&
                "classify_cofactor must return TooLarge for cofactor > real lpb²");

    std::cout << "  lpb² overflow protection: PASSED" << std::endl;
}

// Test PrimePower stores uint64_t primes without truncation
void test_prime_power_uint64_storage() {
    std::cout << "Testing PrimePower uint64 storage..." << std::endl;

    // --- PrimePower must store primes > UINT32_MAX ---

    uint64_t large_p = 5000000000ULL; // > UINT32_MAX (4294967295)
    uint64_t large_r = 4999999999ULL; // root mod p, also > UINT32_MAX

    // Case 1: Two-arg constructor (p, e) — for rational side
    core::PrimePower pp1(large_p, static_cast<uint8_t>(1));
    TEST_ASSERT(pp1.p == large_p &&
                "PrimePower(p, e) must store p > UINT32_MAX without truncation");
    TEST_ASSERT(pp1.e == 1);

    // Case 2: Three-arg constructor (p, r, e) — for algebraic side
    core::PrimePower pp2(large_p, large_r, static_cast<uint8_t>(2));
    TEST_ASSERT(pp2.p == large_p && "PrimePower(p, r, e) must store p > UINT32_MAX");
    TEST_ASSERT(pp2.r == large_r && "PrimePower(p, r, e) must store r > UINT32_MAX");
    TEST_ASSERT(pp2.e == 2);

    // Case 3: Comparison operators with large values
    core::PrimePower pp3(large_p + 1, large_r, static_cast<uint8_t>(1));
    TEST_ASSERT(pp2 < pp3 && "Comparison must work for large primes");
    TEST_ASSERT(!(pp3 < pp2));

    // Case 4: Equality with large values
    core::PrimePower pp4(large_p, large_r, static_cast<uint8_t>(2));
    TEST_ASSERT(pp2 == pp4 && "Equality must work for large primes");
    TEST_ASSERT(pp2 != pp3);

    // Case 5: Hash must distinguish large primes
    core::PrimePowerHash hasher;
    size_t h1 = hasher(pp2);
    size_t h2 = hasher(pp3);
    TEST_ASSERT(h1 != h2 && "Hash must distinguish different large primes");

    // Case 6: Near UINT32_MAX boundary
    core::PrimePower pp_boundary(static_cast<uint64_t>(UINT32_MAX) + 1, static_cast<uint8_t>(1));
    TEST_ASSERT(pp_boundary.p == static_cast<uint64_t>(UINT32_MAX) + 1 &&
                "PrimePower must handle UINT32_MAX+1 correctly");

    // Case 7: UINT64_MAX-range prime
    uint64_t huge_p = 18000000000000000000ULL; // ~1.8e19
    core::PrimePower pp_huge(huge_p, static_cast<uint8_t>(1));
    TEST_ASSERT(pp_huge.p == huge_p && "PrimePower must handle very large primes near UINT64_MAX");

    std::cout << "  PrimePower uint64 storage: PASSED" << std::endl;
}

// Test FactorBaseParams stores uint64_t large_prime_bound
void test_factor_base_params_uint64_lpb() {
    std::cout << "Testing FactorBaseParams uint64 large_prime_bound..." << std::endl;

    uint64_t large_lpb = 5000000000ULL; // > UINT32_MAX

    // Case 1: Direct assignment
    core::FactorBaseParams params;
    params.large_prime_bound = large_lpb;
    TEST_ASSERT(params.large_prime_bound == large_lpb &&
                "FactorBaseParams::large_prime_bound must store values > UINT32_MAX");

    // Case 2: Constructor
    core::FactorBaseParams params2(1000, 2000, large_lpb);
    TEST_ASSERT(params2.large_prime_bound == large_lpb &&
                "FactorBaseParams constructor must preserve uint64 large_prime_bound");
    TEST_ASSERT(params2.rational_bound == 1000);
    TEST_ASSERT(params2.algebraic_bound == 2000);

    // Case 3: Round-trip through cofactorizer config
    // When large_prime_bound is set in FactorBaseParams, cofactorizer should use it
    // (indirect test: verify the value isn't truncated anywhere in the chain)
    uint64_t near_max = static_cast<uint64_t>(UINT32_MAX) + 100;
    core::FactorBaseParams params3;
    params3.large_prime_bound = near_max;
    TEST_ASSERT(params3.large_prime_bound == near_max &&
                "large_prime_bound near UINT32_MAX boundary must not truncate");

    std::cout << "  FactorBaseParams uint64 lpb: PASSED" << std::endl;
}

// Test cofactorizer stores large primes correctly via classify_cofactor
void test_cofactorizer_large_prime_storage() {
    std::cout << "Testing cofactorizer large prime storage..." << std::endl;

    uint64_t lpb = 5000000000ULL; // > UINT32_MAX

    // Case 1: A prime cofactor just below lpb should be stored correctly
    uint64_t prime_val = 4999999937ULL; // A prime near 5e9
    core::Integer cof_prime(prime_val);

    auto cls = classify_cofactor(cof_prime, lpb);
    TEST_ASSERT(cls.type == CofactorClass::Prime && "Prime < lpb should classify as Prime");
    TEST_ASSERT(cls.factor1 == prime_val &&
                "classify_cofactor must store the full uint64 prime in factor1");

    // Case 2: Semiprime cofactor — both factors should be stored
    // Use two primes whose product < lpb²
    // 4294967311 is prime (just above UINT32_MAX)
    // 4294967357 is prime
    // Their product is ~1.844e19 < (5e9)² = 2.5e19
    uint64_t p1 = 4294967311ULL; // prime > UINT32_MAX
    uint64_t p2 = 4294967357ULL; // prime > UINT32_MAX

    // Verify these are actually > UINT32_MAX
    TEST_ASSERT(p1 > UINT32_MAX && p2 > UINT32_MAX);

    // Create the product as an Integer
    core::Integer product(p1);
    product *= core::Integer(p2);

    auto cls2 = classify_cofactor(product, lpb);

    // The cofactor is a semiprime of two large primes
    // classify_cofactor should find both factors
    if (cls2.type == CofactorClass::Semiprime) {
        // Both factors should be > UINT32_MAX
        TEST_ASSERT(cls2.factor1 > UINT32_MAX &&
                    "Semiprime factor1 must not be truncated to uint32");
        TEST_ASSERT(cls2.factor2 > UINT32_MAX &&
                    "Semiprime factor2 must not be truncated to uint32");
        // Factors should multiply back to the product
        TEST_ASSERT(cls2.factor1 * cls2.factor2 == p1 * p2 &&
                    "Factors must reconstruct the original product");
    }
    // Note: classify_cofactor may fail to factor with Pollard's rho
    // (some semiprimes are harder), so we also test the PrimePower storage path

    // Case 3: Direct test of PrimePower storage for large primes in relations
    // This simulates what cofactorizer::add_large_primes does
    core::Relation rel(42, 1);
    rel.rational_large_prime.push_back(core::PrimePower{p1, static_cast<uint8_t>(1)});
    rel.algebraic_large_prime.push_back(core::PrimePower{p2, p2 - 100, static_cast<uint8_t>(1)});

    TEST_ASSERT(rel.rational_large_prime[0].p == p1 &&
                "Relation must store rational large prime > UINT32_MAX");
    TEST_ASSERT(rel.algebraic_large_prime[0].p == p2 &&
                "Relation must store algebraic large prime > UINT32_MAX");
    TEST_ASSERT(rel.algebraic_large_prime[0].r == p2 - 100 &&
                "Relation must store algebraic root > UINT32_MAX");

    // Case 4: Serialization round-trip preserves large primes
    std::stringstream ss;
    rel.serialize(ss);
    auto rel2 = core::Relation::deserialize(ss);
    TEST_ASSERT(rel2.rational_large_prime[0].p == p1 &&
                "Deserialized rational large prime must be preserved");
    TEST_ASSERT(rel2.algebraic_large_prime[0].p == p2 &&
                "Deserialized algebraic large prime must be preserved");
    TEST_ASSERT(rel2.algebraic_large_prime[0].r == p2 - 100 &&
                "Deserialized algebraic root must be preserved");

    std::cout << "  Cofactorizer large prime storage: PASSED" << std::endl;
}

void test_zero_algebraic_norm_rejected() {
    core::PolynomialContext ctx(core::Integer(143),
                                {core::Integer(-1), core::Integer(0), core::Integer(1)},
                                core::Integer(1));
    CHECK(ctx.verify());
    CHECK(ctx.rational_value(-1, 1) == core::Integer(-2));
    CHECK(ctx.algebraic_norm(-1, 1).is_zero());
    factor_base::FactorBaseBuilder::Options options;
    options.rational_bound = 5;
    options.algebraic_bound = 2;
    options.special_q_bound = 5;
    options.parallel = false;
    const auto fb = factor_base::FactorBaseBuilder::build(ctx, options);
    Cofactorizer cofactorizer(ctx, fb);
    const auto ordinary = cofactorizer.verify(-1, 1);
    const auto special_q = cofactorizer.verify(-1, 1, 3, 2);
    CHECK(!ordinary.has_value());
    CHECK(!special_q.has_value());
    CHECK(cofactorizer.stats().algebraic_rejects == 2);
    CHECK(cofactorizer.verify(3, 1).has_value());
}

// Special-Q metadata identifies a prime ideal, so verify() must reject a root
// that does not match the candidate's a/b identity. CHECK stays active in
// Release builds, where the ordinary assert macro is compiled out.
void test_special_q_root_identity_validation() {
    std::cout << "Testing Special-Q root identity validation..." << std::endl;

    core::FactorBaseParams params;
    params.large_prime_bound = 1000;
    factor_base::FactorBase fb(params);
    const uint32_t projective_root = core::AlgebraicPrime::PROJECTIVE_ROOT;

    // Ordinary root: f(x) = x - 1, N = 15, m = 1. For (a,b) = (8,1)
    // the algebraic norm is 7 and the Special-Q root is 8/1 mod 7 = 1.
    std::vector<core::Integer> ordinary_coeffs;
    ordinary_coeffs.emplace_back(static_cast<int64_t>(-1));
    ordinary_coeffs.emplace_back(static_cast<int64_t>(1));
    core::PolynomialContext ordinary_ctx(core::Integer(15), std::move(ordinary_coeffs),
                                         core::Integer(1));
    Cofactorizer ordinary_cofactorizer(ordinary_ctx, fb);

    auto ordinary = ordinary_cofactorizer.verify(8, 1, 7, 1);
    CHECK(ordinary.has_value());
    CHECK(ordinary->algebraic_large_prime.size() == 1);
    CHECK(ordinary->algebraic_large_prime[0].p == 7);
    CHECK(ordinary->algebraic_large_prime[0].r == 1);
    CHECK(ordinary->algebraic_large_prime[0].e == 1);
    CHECK(!ordinary_cofactorizer.verify(8, 1, 7, 2).has_value());
    CHECK(!ordinary_cofactorizer.verify(8, 1, 7, 8).has_value());
    CHECK(!ordinary_cofactorizer.verify(8, 1, 1, projective_root).has_value());
    CHECK(Cofactorizer::special_q_root_matches(-5, 3, 7, 3));
    CHECK(!Cofactorizer::special_q_root_matches(-5, 3, 7, projective_root));
    CHECK(!Cofactorizer::special_q_root_matches(1, 7, 7, 0));
    CHECK(!Cofactorizer::special_q_root_matches(1, 1, 7, projective_root));

    // f(2) = 143 and f(1) = 9. Recording q=9 as one prime ideal
    // would turn the even valuation of the actual prime 3 into odd parity.
    core::PolynomialContext square_ctx(core::Integer(143),
                                       {core::Integer(-123), core::Integer(131), core::Integer(1)},
                                       core::Integer(2));
    CHECK(square_ctx.verify() && square_ctx.algebraic_norm(1, 1) == core::Integer(9));
    factor_base::FactorBase no_factors(core::FactorBaseParams{2, 2, 100});
    Cofactorizer square_verifier(square_ctx, no_factors);
    const auto prime = square_verifier.verify(1, 1, 3, 1);
    CHECK(prime && prime->algebraic_large_prime.size() == 1);
    CHECK(prime->algebraic_large_prime.front().p == 3);
    CHECK(prime->algebraic_large_prime.front().e == 2);
    CHECK(!square_verifier.verify(1, 1, 9, 1));
    CHECK(!Cofactorizer::special_q_root_matches(1, 9, 9, projective_root));
    CHECK(!Cofactorizer::special_q_root_matches(1, 1, 257u * 263u, 1));
    CHECK(Cofactorizer::special_q_root_matches(1, 3, 3, projective_root));

    constexpr uint32_t LARGE_Q = 4294967291U;
    CHECK(Cofactorizer::special_q_root_matches(1, LARGE_Q - 1, LARGE_Q, LARGE_Q - 1));
    const uint32_t min_root = static_cast<uint32_t>(
        Cofactorizer::compute_alg_lp_root(std::numeric_limits<int64_t>::min(), 3, 7));
    CHECK(
        Cofactorizer::special_q_root_matches(std::numeric_limits<int64_t>::min(), 3, 7, min_root));

    // Projective root: q | b makes b non-invertible modulo q. With
    // f(x) = 7x - 1, N = 15, m = 13 and (a,b) = (2,7), the norm is 7,
    // and compute_alg_lp_root() specifies the PROJECTIVE_ROOT sentinel.
    std::vector<core::Integer> projective_coeffs;
    projective_coeffs.emplace_back(static_cast<int64_t>(-1));
    projective_coeffs.emplace_back(static_cast<int64_t>(7));
    core::PolynomialContext projective_ctx(core::Integer(15), std::move(projective_coeffs),
                                           core::Integer(13));
    Cofactorizer projective_cofactorizer(projective_ctx, fb);

    auto projective = projective_cofactorizer.verify(2, 7, 7, projective_root);
    CHECK(projective.has_value());
    CHECK(projective->algebraic_large_prime.size() == 1);
    CHECK(projective->algebraic_large_prime[0].p == 7);
    CHECK(projective->algebraic_large_prime[0].r == projective_root);
    CHECK(projective->algebraic_large_prime[0].e == 1);
    CHECK(!projective_cofactorizer.verify(2, 7, 7, 0).has_value());

    // Both candidates have rational and algebraic value 7. A congruence
    // for q=11 alone does not make it a factor of either algebraic norm.
    CHECK(ordinary_cofactorizer.verify(8, 1).has_value());
    CHECK(ordinary_cofactorizer.verify(18, 11).has_value());
    CHECK(Cofactorizer::special_q_root_matches(8, 1, 11, 8));
    CHECK(Cofactorizer::special_q_root_matches(18, 11, 11, projective_root));
    const auto rejects = ordinary_cofactorizer.stats().algebraic_rejects;
    CHECK(!ordinary_cofactorizer.verify(8, 1, 11, 8));
    CHECK(!ordinary_cofactorizer.verify(18, 11, 11, projective_root));
    CHECK(ordinary_cofactorizer.stats().algebraic_rejects == rejects + 2);

    // The step timings count each of the eight candidates once. Three
    // returned a relation and two the special-q prime turned down. The three
    // whose root did not match returned before the first step, so total alone
    // counts them.
    const auto step = ordinary_cofactorizer.step_timings();
    const auto snapshot = ordinary_cofactorizer.stats();
    CHECK(step.total == 8 && step.accepted == 3 && step.special_q_rejects == 2);
    CHECK(step.gcd_rejects == 0 && step.rational_fast_rejects == 0 &&
          step.rational_classify_rejects == 0 && step.algebraic_rejects == 0);
    CHECK(step.total == snapshot.total_candidates &&
          step.special_q_rejects == snapshot.algebraic_rejects);
    const size_t relations = snapshot.full_relations + snapshot.partial_1lp + snapshot.partial_2lp +
                             snapshot.partial_3lp;
    CHECK(step.accepted == relations);

    // reset_stats() clears the step timings with the statistics.
    ordinary_cofactorizer.reset_stats();
    CHECK(ordinary_cofactorizer.stats().total_candidates == 0);
    CHECK(ordinary_cofactorizer.step_timings() == CofactorStepTimings{});

    std::cout << "  Special-Q root identity validation: PASSED" << std::endl;
}

// The step timings name the step that rejected each candidate. One fixture
// reaches every rejection count but the three that the construction of the
// relation causes, one of which test_special_q_valuation_chunks pins:
// f(x) = x^2 + 5 with N = 15 and m = 5, an empty factor base, and a
// large-prime bound of 10 with one and two large primes allowed. The rational
// value is a - 5b and the algebraic norm is a^2 + 5b^2, and the empty factor
// base leaves both undivided.
void test_cofactorizer_step_rejection_counts() {
    std::cout << "Testing Cofactorizer step rejection counts..." << std::endl;

    core::PolynomialContext ctx(core::Integer(15),
                                {core::Integer(5), core::Integer(0), core::Integer(1)},
                                core::Integer(5));
    CHECK(ctx.verify());
    const factor_base::FactorBase fb(core::FactorBaseParams{2, 2, 10});
    CofactorizerConfig config;
    config.large_prime_bound = 10;
    Cofactorizer cofactorizer(ctx, fb, config);

    // |8 - 5| = 3 shares a factor with N.
    CHECK(!cofactorizer.verify(8, 1).has_value());
    // 106 - 5 = 101 lies above the square of the bound: the fast rejection.
    CHECK(!cofactorizer.verify(106, 1).has_value());
    // 58 - 5 = 53 is a prime between the bound and its square: TooLarge.
    CHECK(!cofactorizer.verify(58, 1).has_value());
    // 12 - 5 = 7 is a large prime, but 5 is no root of f modulo 7, so the
    // norm 149 is not divisible by the special-q prime.
    CHECK(!cofactorizer.verify(12, 1, 7, 5).has_value());
    // The rational value is 1 and the norm 36 + 5 = 41 is a prime above the bound.
    CHECK(!cofactorizer.verify(6, 1).has_value());
    // The rational value is the large prime 7 and the norm 149 lies above the square.
    CHECK(!cofactorizer.verify(12, 1).has_value());
    // The rational value -4 is 2^2 and the norm 1 + 5 = 6 is 2 * 3.
    CHECK(cofactorizer.verify(1, 1).has_value());
    // A pair that is not coprime returns before the first step.
    CHECK(!cofactorizer.verify(6, 2).has_value());

    const auto step = cofactorizer.step_timings();
    CHECK(step.total == 8 && step.accepted == 1);
    CHECK(step.gcd_rejects == 1 && step.rational_fast_rejects == 1);
    CHECK(step.rational_classify_rejects == 1 && step.special_q_rejects == 1);
    CHECK(step.algebraic_rejects == 2);
    // The statistics count the same rejections by side; a gcd rejection
    // precedes both sides.
    const auto snapshot = cofactorizer.stats();
    CHECK(snapshot.total_candidates == 8 && snapshot.lucky_factor_hits == 1);
    CHECK(snapshot.rational_rejects == 2 && snapshot.algebraic_rejects == 3);

    std::cout << "  Cofactorizer step rejection counts: PASSED" << std::endl;
}

// Classifies a uint64 cofactor the way classify_cofactor() did before Pollard
// rho moved ahead of SQUFOF: the 2LP window, the primality test, the
// perfect-power test, trial division by `%`, and then SQUFOF::factor() and
// pollard_rho() in that order, with the caps and the budgets of the
// classification. It has no ECM, so a cofactor that neither method splits
// comes back Composite.
static CofactorClassification reference_classify_squfof_first(uint64_t c, uint64_t bound) {
    CofactorClassification result;
    if (c == 1) {
        result.type = CofactorClass::Smooth;
        return result;
    }
    // Above the square of the bound, as with 3LP off. A bound whose square
    // does not fit uint64 keeps the window open, as in the classification.
    const bool square_fits = bound != 0 && bound <= UINT64_MAX / bound;
    if (square_fits && (c / bound > bound || (c / bound == bound && c % bound != 0))) {
        result.type = CofactorClass::TooLarge;
        return result;
    }
    if (is_probable_prime_u64(c)) {
        if (c <= bound) {
            result.type = CofactorClass::Prime;
            result.factor1 = c;
        } else {
            result.type = CofactorClass::TooLarge;
        }
        return result;
    }

    uint64_t base;
    uint8_t exp;
    if (is_perfect_power(c, base, exp) && exp > 1) {
        for (;;) {
            if (is_probable_prime_u64(base)) {
                if (base <= bound) {
                    result.type = CofactorClass::PrimePower;
                    result.factor1 = base;
                    result.power = exp;
                } else {
                    result.type = CofactorClass::TooLarge;
                }
                return result;
            }
            uint64_t nested_base;
            uint8_t nested_exp;
            if (!is_perfect_power(base, nested_base, nested_exp))
                break;
            base = nested_base;
            exp = static_cast<uint8_t>(exp * nested_exp);
        }
    }

    constexpr uint64_t small_primes[] = {2,  3,  5,  7,  11, 13, 17, 19, 23, 29, 31, 37, 41,
                                         43, 47, 53, 59, 61, 67, 71, 73, 79, 83, 89, 97};
    uint64_t factor = 1;
    for (uint64_t p : small_primes) {
        if (c % p == 0) {
            factor = p;
            break;
        }
    }
    if (factor == 1 && c < UINT64_C(0x100000000)) {
        const uint64_t limit = static_cast<uint64_t>(std::sqrt(static_cast<double>(c))) + 1;
        for (uint64_t p : get_mid_primes()) {
            if (p > limit)
                break;
            if (c % p == 0) {
                factor = p;
                break;
            }
        }
    }
    if (factor == 1 && c < (UINT64_C(1) << 62)) {
        const uint32_t cap = (c < (UINT64_C(1) << 40))   ? 2000
                             : (c < (UINT64_C(1) << 50)) ? 5000
                                                         : 20000;
        factor = SQUFOF::factor(c, cap);
    }
    if (factor == 1) {
        factor = pollard_rho(c, (c < (UINT64_C(1) << 40)) ? 10000 : 100000);
    }
    if (factor != 1 && factor != c) {
        const uint64_t other = c / factor;
        if (is_probable_prime_u64(factor) && is_probable_prime_u64(other) && factor <= bound &&
            other <= bound) {
            result.type = CofactorClass::Semiprime;
            result.factor1 = std::min(factor, other);
            result.factor2 = std::max(factor, other);
            return result;
        }
    }
    result.type = CofactorClass::Composite;
    return result;
}

// The order of the factoring steps changes no classification: the class and
// the two factors follow from the cofactor and the bound alone, whichever of
// SQUFOF and Pollard rho splits the cofactor. The batch covers every class
// of the 2LP window with the bound 2^23 of a 50-digit run, and ends with the
// three semiprimes of test_cofactorizer_classify_step_counters under the
// bound 2^30 that they use there.
void test_cofactor_classification_rho_first_matches_squfof_first() {
    std::cout << "Testing classification against the SQUFOF-first reference..." << std::endl;

    constexpr uint64_t bound = UINT64_C(1) << 23;
    const uint64_t below[] = {101, 103, 251, 1009, 65537, 104729, 1299709, 8388593};
    const uint64_t above[] = {8388617, 8389651, 8488609};
    std::vector<std::pair<uint64_t, uint64_t>> batch;
    const auto add = [&](uint64_t c, uint64_t b) { batch.emplace_back(c, b); };

    add(1, bound);
    add(49, bound);
    add(77, bound);
    add(7 * 104729, bound);
    add(101 * 103, bound);
    // The square and the cube of a composite without a small prime factor.
    add(UINT64_C(10403) * 10403, bound);
    add(UINT64_C(10403) * 10403 * 10403, bound);
    for (uint64_t p : below) {
        // A prime at most the bound.
        add(p, bound);
        for (uint64_t q : below) {
            // Two primes at most the bound.
            add(p * q, bound);
        }
        for (uint64_t q : above) {
            // One prime above the bound, or a composite above the square.
            add(p * q, bound);
        }
        for (uint64_t power = p * p; power <= bound * bound; power *= p) {
            // Prime powers, all with the base at most the bound.
            add(power, bound);
            if (power > bound * bound / p) {
                break;
            }
        }
    }
    for (uint64_t q : above) {
        // A prime above the bound and at most its square.
        add(q, bound);
    }
    add(UINT64_C(8388617) * 8389651, bound);
    // Pollard rho splits the first of these, SQUFOF only the second, and
    // neither the third; the larger factor of each lies above 2^30.
    constexpr uint64_t bound_2_30 = UINT64_C(1) << 30;
    add(UINT64_C(104729) * 1073741827, bound_2_30);
    add(UINT64_C(725160113) * 1122632317, bound_2_30);
    add(UINT64_C(538496149) * 1179938381, bound_2_30);

    std::vector<size_t> classes(8, 0);
    for (const auto& [c, b] : batch) {
        const CofactorClassification actual = classify_cofactor(core::Integer(c), b);
        const CofactorClassification expected = reference_classify_squfof_first(c, b);
        CHECK(actual.type == expected.type);
        CHECK(actual.factor1 == expected.factor1 && actual.factor2 == expected.factor2);
        CHECK(actual.factor3 == expected.factor3 && actual.power == expected.power);
        classes[static_cast<size_t>(actual.type)] += 1;
    }
    // The batch reached Smooth once, Prime for the eight primes below the
    // bound, and the four classes of the composites many times; ThreeLP
    // needs 3LP and Unknown never comes out of the uint64 path.
    CHECK(classes[static_cast<size_t>(CofactorClass::Smooth)] == 1);
    CHECK(classes[static_cast<size_t>(CofactorClass::Prime)] == 8);
    CHECK(classes[static_cast<size_t>(CofactorClass::PrimePower)] >= 25);
    CHECK(classes[static_cast<size_t>(CofactorClass::Semiprime)] >= 40);
    CHECK(classes[static_cast<size_t>(CofactorClass::Composite)] >= 27);
    CHECK(classes[static_cast<size_t>(CofactorClass::TooLarge)] >= 6);
    CHECK(classes[static_cast<size_t>(CofactorClass::ThreeLP)] == 0);
    CHECK(classes[static_cast<size_t>(CofactorClass::Unknown)] == 0);

    // What the construction promises, without the reference.
    const auto semiprime = classify_cofactor(core::Integer(UINT64_C(104729) * 1299709), bound);
    CHECK(semiprime.type == CofactorClass::Semiprime);
    CHECK(semiprime.factor1 == 104729 && semiprime.factor2 == 1299709);
    const auto one_above = classify_cofactor(core::Integer(UINT64_C(104729) * 8388617), bound);
    CHECK(one_above.type == CofactorClass::Composite);
    CHECK(one_above.factor1 == 0 && one_above.factor2 == 0);
    const auto prime_above = classify_cofactor(core::Integer(8388617), bound);
    CHECK(prime_above.type == CofactorClass::TooLarge);
    const auto prime_below = classify_cofactor(core::Integer(8388593), bound);
    CHECK(prime_below.type == CofactorClass::Prime && prime_below.factor1 == 8388593);
    const auto square = classify_cofactor(core::Integer(UINT64_C(65537) * 65537), bound);
    CHECK(square.type == CofactorClass::PrimePower);
    CHECK(square.factor1 == 65537 && square.power == 2);
    const auto beyond = classify_cofactor(core::Integer(UINT64_C(8388617) * 8389651), bound);
    CHECK(beyond.type == CofactorClass::TooLarge);

    std::cout << "  SQUFOF-first reference: PASSED" << std::endl;
}

// The classification steps of the uint64 path end in the step timings of the
// Cofactorizer, one count per call. The fixture is that of
// test_cofactorizer_step_rejection_counts, f(x) = x^2 + 5 with N = 15 and
// m = 5, so the rational value of (c + 5, 1) is c. The seeded path reads no
// GNFS_COFACTOR_BRENT. One large prime is not allowed and two are: the first
// instance has a bound of 5000 and the larger cofactors below one of 2^30,
// and every cofactor is classified on the rational side and turns the
// candidate down there, so the counters hold the classification of that
// cofactor and nothing else.
void test_cofactorizer_classify_step_counters() {
    std::cout << "Testing Cofactorizer classify step counters..." << std::endl;

    core::PolynomialContext ctx(core::Integer(15),
                                {core::Integer(5), core::Integer(0), core::Integer(1)},
                                core::Integer(5));
    CHECK(ctx.verify());
    const factor_base::FactorBase fb(core::FactorBaseParams{2, 2, 5000});
    CofactorizerConfig config;
    config.large_prime_bound = 5000;
    config.allow_1lp = false;
    config.allow_2lp = true;
    config.allow_3lp = false;
    Cofactorizer cofactorizer(ctx, fb, config);
    // The all-zero digest is a valid seed. The seeded path asks for one only
    // when a stage that needs it runs.
    struct FixedSeed final : CofactorSeedProvider {
        CofactorSeed256 seed_for(const CofactorSeedRequestV1&) const override {
            return CofactorSeed256{};
        }
    } provider;

    // Verifies (cofactor + 5, 1) on `instance` through the seeded path, so
    // that the rational cofactor is `cofactor`, and returns the relation.
    const auto seeded_verify = [&](Cofactorizer& instance, std::uint64_t cofactor) {
        return instance.verify(static_cast<int64_t>(cofactor + 5), 1, 0, 0,
                               CofactorAttemptCoordinates{}, provider);
    };
    // Classifies `cofactor` on `instance`, which every configuration below
    // turns down, and returns the change of the classification counters.
    const auto classify_of = [&](Cofactorizer& instance, std::uint64_t cofactor) {
        const ClassifyStepCounters before = instance.step_timings().classify;
        CHECK(!seeded_verify(instance, cofactor).has_value());
        return instance.step_timings().classify.change_since(before);
    };

    // The prime 104729 lies above the bound: TooLarge after one primality
    // test, and no other step runs.
    const ClassifyStepCounters prime = classify_of(cofactorizer, 104729);
    CHECK(prime.prime_calls == 1 && prime.power_calls == 0 && prime.trial_calls == 0);
    CHECK(prime.brent_calls == 0 && prime.rho_calls == 0 && prime.squfof_calls == 0);
    CHECK(prime.ecm_calls == 0 && prime.squfof_iters == 0);

    // 2401 is 49^2 and 49 is 7^2: two perfect-power tests reach the prime
    // base, which one large prime turned off makes unacceptable.
    const ClassifyStepCounters power = classify_of(cofactorizer, 2401);
    CHECK(power.prime_calls == 1 && power.power_calls == 2 && power.trial_calls == 0);
    CHECK(power.brent_calls == 0 && power.rho_calls == 0 && power.squfof_calls == 0);
    CHECK(power.ecm_calls == 0 && power.squfof_iters == 0);

    // 7 * 104729 has a factor among the 25 small primes, and 101 * 104729,
    // which is below 2^32, one in the table up to 65521. Both leave 104729
    // above the bound, so both are composites and neither reaches a
    // factoring step.
    const ClassifyStepCounters small = classify_of(cofactorizer, 7 * 104729);
    const ClassifyStepCounters mid = classify_of(cofactorizer, 101 * 104729);
    for (const ClassifyStepCounters& counters : {small, mid}) {
        CHECK(counters.prime_calls == 1 && counters.power_calls == 1);
        CHECK(counters.trial_calls == 1);
        CHECK(counters.brent_calls == 0 && counters.rho_calls == 0);
        CHECK(counters.squfof_calls == 0 && counters.ecm_calls == 0);
        CHECK(counters.squfof_iters == 0);
    }

    // The instance holds the sum of the four classifications. A step that
    // never ran holds no time either.
    const ClassifyStepCounters total = cofactorizer.step_timings().classify;
    CHECK(total.prime_calls == 4 && total.power_calls == 4 && total.trial_calls == 2);
    CHECK(total.brent_calls == 0 && total.rho_calls == 0 && total.squfof_calls == 0);
    CHECK(total.ecm_calls == 0 && total.squfof_fail == 0 && total.rho_fail == 0);
    CHECK(total.brent_fail == 0 && total.squfof_iters == 0);
    CHECK(total.squfof_ns == 0 && total.rho_ns == 0 && total.brent_ns == 0);
    CHECK(total.ecm_ns == 0);
    CHECK(cofactorizer.step_timings().rational_classify_rejects == 4);

    // accumulate() adds the classification of one value to another, and
    // reset_stats() clears it with the rest.
    CofactorStepTimings summed;
    summed.accumulate(cofactorizer.step_timings());
    summed.accumulate(cofactorizer.step_timings());
    CHECK(summed.classify.prime_calls == 8 && summed.classify.power_calls == 8);
    CHECK(summed.classify.trial_calls == 4 && summed.total == 8);
    cofactorizer.reset_stats();
    CHECK(cofactorizer.step_timings() == CofactorStepTimings{});

    // The factoring steps, with a bound of 2^30. The three semiprimes have
    // their larger factor above the bound, so each turns its candidate down
    // after its classification. Pollard rho splits 104729 * 1073741827. It
    // fails on 725160113 * 1122632317 within its 100,000 evaluations, and
    // SQUFOF then splits it with its multiplier 15 after the multiplier 1
    // spent its cap of 20,000 iterations. It fails on 538496149 * 1179938381
    // as well, SQUFOF fails on that one after the cap on each of the seven
    // multipliers whose discriminant fits, and the classification goes on to
    // ECM. The outcomes are those of the fixed polynomials of both methods
    // on these three cofactors.
    CofactorizerConfig large_config = config;
    large_config.large_prime_bound = UINT64_C(1) << 30;
    Cofactorizer large(ctx, fb, large_config);
    constexpr std::uint64_t rho_split_cofactor = UINT64_C(104729) * 1073741827;
    constexpr std::uint64_t squfof_split_cofactor = UINT64_C(725160113) * 1122632317;
    constexpr std::uint64_t neither_cofactor = UINT64_C(538496149) * 1179938381;

    const ClassifyStepCounters rho_split = classify_of(large, rho_split_cofactor);
    CHECK(rho_split.prime_calls == 1 && rho_split.power_calls == 1);
    CHECK(rho_split.trial_calls == 1 && rho_split.brent_calls == 0);
    CHECK(rho_split.rho_calls == 1 && rho_split.rho_fail == 0);
    CHECK(rho_split.squfof_calls == 0 && rho_split.squfof_fail == 0);
    CHECK(rho_split.squfof_iters == 0 && rho_split.ecm_calls == 0);
    CHECK(rho_split.squfof_ns == 0 && rho_split.ecm_ns == 0);

    const ClassifyStepCounters squfof_split = classify_of(large, squfof_split_cofactor);
    CHECK(squfof_split.brent_calls == 0 && squfof_split.rho_calls == 1);
    CHECK(squfof_split.rho_fail == 1 && squfof_split.squfof_calls == 1);
    CHECK(squfof_split.squfof_fail == 0 && squfof_split.squfof_iters == 20000 + 20);
    CHECK(squfof_split.ecm_calls == 0 && squfof_split.ecm_ns == 0);

    const ClassifyStepCounters neither = classify_of(large, neither_cofactor);
    CHECK(neither.brent_calls == 0 && neither.rho_calls == 1 && neither.rho_fail == 1);
    CHECK(neither.squfof_calls == 1 && neither.squfof_fail == 1);
    CHECK(neither.squfof_iters == 7 * 20000 && neither.ecm_calls == 1);

    const ClassifyStepCounters large_total = large.step_timings().classify;
    CHECK(large_total.prime_calls == 3 && large_total.trial_calls == 3);
    CHECK(large_total.rho_calls == 3 && large_total.rho_fail == 2);
    CHECK(large_total.squfof_calls == 2 && large_total.squfof_fail == 1);
    CHECK(large_total.squfof_iters == 20000 + 20 + 7 * 20000);
    CHECK(large_total.ecm_calls == 1 && large_total.brent_calls == 0);
    CHECK(large.step_timings().rational_classify_rejects == 3);

    // With the seeded Brent stage on and its budget of 10,000 evaluations,
    // the first polynomial of the stage splits the first cofactor, and
    // neither rho stage nor SQUFOF runs.
    CofactorizerConfig brent_config = large_config;
    brent_config.seeded_brent_pollard_enabled = true;
    Cofactorizer with_brent(ctx, fb, brent_config);
    const ClassifyStepCounters brent_split = classify_of(with_brent, rho_split_cofactor);
    CHECK(brent_split.brent_calls == 1 && brent_split.brent_fail == 0);
    CHECK(brent_split.rho_calls == 0 && brent_split.squfof_calls == 0);
    CHECK(brent_split.ecm_calls == 0 && brent_split.squfof_iters == 0);

    std::cout << "  Cofactorizer classify step counters: PASSED" << std::endl;
}

void test_special_q_valuation_chunks() {
    // f(x) = (x-2)^2 + c(x-2) + norm. Choosing c = 1 + (norm mod (6*91))
    // gives f(1) = 0 mod N, with roots 1 mod 2 and 1,2 mod 3.
    const core::Integer one(1), two(2), four(4);
    factor_base::FactorBase fb(core::FactorBaseParams{2, 2, 100});
    fb.add_rational(2, 1);
    fb.add_algebraic(2, 1, 1);
    fb.add_algebraic(3, 1, 1);
    fb.add_algebraic(3, 2, 1);
    fb.set_sieve_algebraic_count_explicit(1);

    // `rejected_at_special_q` tells that the special-q prime divides the norm
    // more often than a relation can store, which is the only rejection of
    // this fixture before the algebraic trial division.
    const auto verify = [&](unsigned exponent, unsigned residual, bool allow_1lp, bool accepted,
                            bool rejected_at_special_q = false) {
        const core::Integer norm = core::pow(core::Integer(3), exponent) * core::Integer(residual);
        const core::Integer c = one + norm % core::Integer(6 * 91);
        core::PolynomialContext ctx(core::Integer(91), {norm + four - two * c, c - four, one}, one);
        CHECK(ctx.verify());
        CHECK(ctx.rational_value(2, 1) == one && ctx.algebraic_norm(2, 1) == norm);
        CHECK(ctx.evaluate_mod(1, 2) == 0);
        CHECK(ctx.evaluate_mod(1, 3) == 0 && ctx.evaluate_mod(2, 3) == 0);
        CofactorizerConfig config;
        config.allow_1lp = allow_1lp;
        config.allow_2lp = false;
        config.allow_3lp = false;
        Cofactorizer cofactorizer(ctx, fb, config);
        const auto rel = cofactorizer.verify(2, 1, 3, 2);
        const auto stats = cofactorizer.stats();
        CHECK(rel.has_value() == accepted);
        CHECK(stats.total_candidates == 1 && stats.algebraic_rejects == !accepted);
        // The step timings split the rejections of the stats by the step that
        // rejected the candidate, and every candidate counts once.
        const auto step = cofactorizer.step_timings();
        CHECK(step.total == stats.total_candidates && step.accepted == (accepted ? 1U : 0U));
        CHECK(step.gcd_rejects + step.rational_fast_rejects + step.rational_classify_rejects ==
              stats.rational_rejects);
        CHECK(step.special_q_rejects == (rejected_at_special_q ? 1U : 0U));
        CHECK(step.special_q_rejects + step.algebraic_rejects == stats.algebraic_rejects);
        const unsigned odd_keys = exponent % 2 + (residual != 1);
        CHECK(stats.full_relations == (accepted && odd_keys == 0));
        CHECK(stats.partial_1lp == (accepted && odd_keys == 1));
        CHECK(stats.partial_2lp == (accepted && odd_keys == 2));
        CHECK(stats.partial_3lp == 0);
        if (!accepted)
            return;

        const size_t chunks = (exponent + 254) / 255;
        CHECK(rel->rational_factors.empty() && rel->rational_large_prime.empty());
        CHECK(rel->algebraic_factors.empty());
        CHECK(rel->algebraic_large_prime.size() == chunks + (residual != 1));
        unsigned remaining = exponent;
        for (size_t i = 0; i < chunks; ++i) {
            const auto& factor = rel->algebraic_large_prime[i];
            CHECK(factor.p == 3 && factor.r == 2);
            CHECK(factor.e == std::min(remaining, 255u));
            remaining -= factor.e;
        }
        if (residual != 1) {
            const auto& factor = rel->algebraic_large_prime.back();
            CHECK(factor.p == residual && factor.r == 2 && factor.e == 1);
        }
        std::stringstream stream;
        rel->serialize(stream);
        CHECK(core::Relation::deserialize(stream).algebraic_large_prime ==
              rel->algebraic_large_prime);
    };

    verify(255, 1, false, true);
    verify(256, 1, false, true);
    // The residual 5 is a large prime that the configuration does not allow,
    // so the classification rejects the candidate.
    verify(256, 5, false, false);
    verify(15 * 255, 5, true, true);
    verify(16 * 255, 1, false, true);
    // Sixteen chunks fill the large primes of a relation, so the residual has
    // no room while the relation is built.
    verify(16 * 255, 5, true, false);
    // 3^4081 holds one factor of 3 more than a relation can store.
    verify(16 * 255 + 1, 1, true, false, true);

    fb.set_sieve_algebraic_count_explicit(0);
    verify(15 * 255, 5, true, true);
    verify(15 * 255 + 1, 1, false, true);
    // Sixteen chunks again leave no room for the residual.
    verify(15 * 255 + 1, 5, true, false);
}

// compute_alg_lp_root: 当 p | b 时,b 不可逆 mod p,LP 对应"投影根"理想 (p, 1/α)。
// 返回 AlgebraicPrime::PROJECTIVE_ROOT 让 matrix_builder 把该 LP 合并到投影根列。
// 此测试锁住该边界:对几个 (a, b, p) 组合验证返回 PROJECTIVE_ROOT 标记。
void test_compute_alg_lp_root_projective() {
    std::cout << "Testing compute_alg_lp_root projective root (p | b)..." << std::endl;

    const uint64_t PROJ = static_cast<uint64_t>(core::AlgebraicPrime::PROJECTIVE_ROOT);

    // (a=1, b=3, p=3): p | b → projective
    TEST_ASSERT(Cofactorizer::compute_alg_lp_root(1, 3, 3) == PROJ);

    // (a=7, b=15, p=5): p | b (5 | 15) → projective
    TEST_ASSERT(Cofactorizer::compute_alg_lp_root(7, 15, 5) == PROJ);

    // (a=100, b=49, p=7): p | b (7 | 49) → projective
    TEST_ASSERT(Cofactorizer::compute_alg_lp_root(100, 49, 7) == PROJ);

    // 非投影根 sanity check:(a=10, b=3, p=7): b=3 mod 7 invertible
    // r = a * b^{-1} mod p; b^{-1} mod 7: 3*5=15≡1 mod 7 → b^{-1}=5
    // r = 10 * 5 mod 7 = 50 mod 7 = 1
    uint64_t r = Cofactorizer::compute_alg_lp_root(10, 3, 7);
    TEST_ASSERT(r != PROJ);
    TEST_ASSERT(r == 1);

    // 负 a 投影根: (a=-5, b=11, p=11) → projective
    TEST_ASSERT(Cofactorizer::compute_alg_lp_root(-5, 11, 11) == PROJ);

    std::cout << "  compute_alg_lp_root projective: PASSED" << std::endl;
}

// Invalid moduli must be rejected without evaluating b % p, and a valid
// uint64_t prime above INT64_MAX must not be narrowed before inversion.
void test_compute_alg_lp_root_input_guards() {
    std::cout << "Testing compute_alg_lp_root input guards..." << std::endl;

    CHECK(Cofactorizer::compute_alg_lp_root(1, 3, 0) == Cofactorizer::INVALID_ROOT);
    CHECK(Cofactorizer::compute_alg_lp_root(1, 3, 1) == Cofactorizer::INVALID_ROOT);

    constexpr uint64_t LARGE_PRIME = 18446744073709551557ULL;
    // 3^-1 * 10 mod LARGE_PRIME. This path must not cast the modulus to
    // int64_t (which would make it negative on LP64 and LLP64 alike).
    CHECK(Cofactorizer::compute_alg_lp_root(10, 3, LARGE_PRIME) == UINT64_C(6148914691236517189));
    CHECK(Cofactorizer::compute_alg_lp_root(-5, 11, LARGE_PRIME) == UINT64_C(8384883669867977980));

    // UINT32_MAX is reserved for projective roots. A finite root with that
    // value under a larger modulus is therefore rejected instead of being
    // silently interpreted as projective by matrix construction.
    constexpr uint64_t ROOT_SENTINEL_COLLISION_PRIME = 4294967311ULL;
    CHECK(Cofactorizer::compute_alg_lp_root(
              static_cast<int64_t>(core::AlgebraicPrime::PROJECTIVE_ROOT), 1,
              ROOT_SENTINEL_COLLISION_PRIME) == Cofactorizer::INVALID_ROOT);

    // A non-invertible denominator is a malformed finite-root request, not a
    // projective root: b is not divisible by p here, but gcd(b, p) != 1.
    CHECK(Cofactorizer::compute_alg_lp_root(1, 2, 6) == Cofactorizer::INVALID_ROOT);

    // Composite moduli are invalid even when b is invertible. They must not
    // be accepted as finite roots or as projective roots when p divides b.
    CHECK(Cofactorizer::compute_alg_lp_root(1, 2, 15) == Cofactorizer::INVALID_ROOT);
    CHECK(Cofactorizer::compute_alg_lp_root(1, 15, 15) == Cofactorizer::INVALID_ROOT);

    std::cout << "  compute_alg_lp_root input guards: PASSED" << std::endl;
}

void test_explicit_empty_algebraic_prefix() {
    std::cout << "Testing explicit empty algebraic sieve prefix..." << std::endl;
    core::PolynomialContext ctx(core::Integer(143),
                                {core::Integer(-1), core::Integer(0), core::Integer(1)},
                                core::Integer(1));
    CHECK(ctx.verify());
    CHECK(ctx.rational_value(5, 2) == core::Integer(3));
    CHECK(ctx.algebraic_norm(5, 2) == core::Integer(21));
    for (bool include_other_sq : {false, true}) {
        factor_base::FactorBase fb(core::FactorBaseParams{3, 2, 100});
        fb.add_rational(3, 1);
        if (include_other_sq) {
            fb.add_algebraic(3, 1, 1);
        }
        fb.add_algebraic(7, 6, 1);
        fb.set_sieve_algebraic_count_explicit(0);
        CHECK(fb.sieve_algebraic_count() == 0);
        for (bool allow_one : {false, true}) {
            CofactorizerConfig cfg;
            cfg.allow_1lp = allow_one;
            cfg.allow_2lp = false;
            cfg.allow_3lp = false;
            Cofactorizer cofactorizer(ctx, fb, cfg);
            auto rel = cofactorizer.verify(5, 2, 7, 6);
            CHECK(rel.has_value() == allow_one);
            if (rel) {
                CHECK(rel->rational_factors == std::vector<uint32_t>{0});
                CHECK(rel->algebraic_factors.empty());
                CHECK(rel->algebraic_large_prime.size() == 2);
                const auto has_prime = [&](uint64_t prime, uint64_t root) {
                    return std::any_of(
                        rel->algebraic_large_prime.begin(), rel->algebraic_large_prime.end(),
                        [&](const core::PrimePower& factor) {
                            return factor.p == prime && factor.r == root && factor.e == 1;
                        });
                };
                CHECK(has_prime(3, 1));
                CHECK(has_prime(7, 6));
                CHECK(rel->algebraic_large_prime[0].p * rel->algebraic_large_prime[1].p == 21);
            }
        }
    }

    factor_base::FactorBase legacy(core::FactorBaseParams{3, 7, 100});
    legacy.add_algebraic(3, 1, 1);
    legacy.add_algebraic(7, 6, 1);
    CHECK(!legacy.has_explicit_sieve_algebraic_count());
    CHECK(legacy.sieve_algebraic_count() == 2);
    TrialDivider divider(legacy);
    for (unsigned shift : {0u, 70u, 140u}) {
        core::Integer power(1);
        mpz_mul_2exp(power.get_mpz(), power.get_mpz(), shift);
        const core::Integer input = power * core::Integer(21);
        const auto empty = divider.divide_algebraic_prefix(input, 5, 2, 0);
        CHECK(empty.factor_indices.empty());
        CHECK(empty.cofactor == input);
        const auto all_default = divider.divide_algebraic(input, 5, 2);
        const auto all_zero = divider.divide_algebraic(input, 5, 2, 0);
        const auto first = divider.divide_algebraic_prefix(input, 5, 2, 1);
        const auto all_legacy =
            divider.divide_algebraic_prefix(input, 5, 2, legacy.sieve_algebraic_count());
        CHECK(first.factor_indices == std::vector<uint32_t>{0});
        CHECK(first.exponents == std::vector<uint8_t>{1});
        CHECK(first.cofactor == power * core::Integer(7));
        CHECK(!first.is_smooth);
        for (const auto* result : {&all_default, &all_zero, &all_legacy}) {
            CHECK((result->factor_indices == std::vector<uint32_t>{0, 1}));
            CHECK((result->exponents == std::vector<uint8_t>{1, 1}));
            CHECK(result->cofactor == power);
            CHECK(result->is_smooth == (shift == 0));
        }
    }
    std::cout << "  Explicit empty algebraic sieve prefix: PASSED" << std::endl;
}

int main() {
    int failed = 0;

    std::cout << "=== Cofactorization Tests ===" << std::endl;
    std::cout << std::endl;

    failed += !run_case(test_primality);
    failed += !run_case(test_small_composite_classification);
    failed += !run_case(test_nested_prime_power_classification);
    failed += !run_case(test_small_primality_oracle);
    failed += !run_case(test_wide_signed_algebraic_norm);
    failed += !run_case(test_full_factor_base_valuations);
    failed += !run_case(test_relation_factor_count_limit);
    failed += !run_case(test_large_valuation_outside_sieve_prefix);
    failed += !run_case(test_perfect_power);
    failed += !run_case(test_pollard_rho);
    failed += !run_case(test_cofactor_classification);
    failed += !run_case(test_cofactor_classification_rho_first_matches_squfof_first);
    failed += !run_case(test_zero_algebraic_norm_rejected);
    failed += !run_case(test_trial_division);
    failed += !run_case(test_quick_divide_remainder);
    failed += !run_case(test_relation_filter);
    failed += !run_case(test_large_prime_counting);
    failed += !run_case(test_effective_large_prime_stats);
    failed += !run_case(test_special_q_valuation_chunks);
    failed += !run_case(test_relation_requirements);
    failed += !run_case(test_separate_relations);
    failed += !run_case(test_quick_cofactor_check);
    failed += !run_case(test_lpb_squared_overflow);
    failed += !run_case(test_prime_power_uint64_storage);
    failed += !run_case(test_factor_base_params_uint64_lpb);
    failed += !run_case(test_cofactorizer_large_prime_storage);
    failed += !run_case(test_special_q_root_identity_validation);
    failed += !run_case(test_cofactorizer_step_rejection_counts);
    failed += !run_case(test_cofactorizer_classify_step_counters);
    failed += !run_case(test_explicit_empty_algebraic_prefix);
    failed += !run_case(test_compute_alg_lp_root_projective);
    failed += !run_case(test_compute_alg_lp_root_input_guards);

    if (failed != 0) {
        std::cout << failed << " test case(s) failed" << std::endl;
        return 1;
    }

    std::cout << std::endl;
    std::cout << "=== All Cofactorization Tests PASSED ===" << std::endl;

    return 0;
}
