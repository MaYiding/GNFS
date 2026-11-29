// test_hensel_product_tree.cpp - Balanced product tree for the Hensel lift
//
// HenselSqrt::compute_product_mod() and compute_product_mod_parallel() build
// the product of all (a - b*x) factors in Z[x]/(f, modulus) with a bottom-up
// balanced product tree instead of a per-factor sequential accumulation. The
// ring is commutative and associative, so the tree must return the same
// coefficients bit for bit. This binary pins that equivalence for several
// primes, moduli, degrees, and factor counts against two oracles:
//   * a sequential accumulation kept here as the reference, which calls the
//     same HenselSqrt::poly_mul_mod() as the tree, and
//   * an independent schoolbook oracle that uses plain Integer arithmetic.
//
// The worker-path case also runs in the narrow ThreadSanitizer lane
// (./scripts/test.sh tsan-relation). A value comparison only exposes a race
// between the workers of one level when the timing happens to show it, so the
// lane is what pins the read and write isolation of a level.

#include <gnfs/core/integer.hpp>
#include <gnfs/sqrt/hensel_sqrt.hpp>

#include "support/test_assert.hpp"

#include <cstddef>
#include <cstdint>
#include <gmp.h>
#include <iostream>
#include <thread>
#include <utility>
#include <vector>

using gnfs::core::Integer;
using gnfs::test::run_case;

namespace {

using Factors = std::vector<std::pair<int64_t, uint64_t>>;

// One quotient ring Z[x]/(f, modulus) with d + 1 coefficients in f.
struct Ring {
    std::vector<Integer> f;
    uint32_t d = 0;
    Integer modulus;
};

} // namespace

namespace gnfs::sqrt {

/// Test-executable-only bridge to the private product helpers of HenselSqrt.
struct HenselProductTestPeer final {
    /// Balanced product tree on the calling thread.
    [[nodiscard]] static std::vector<Integer> tree(const Factors& pairs, const Ring& ring) {
        return HenselSqrt::compute_product_mod(pairs, ring.f, ring.d, ring.modulus);
    }

    /// Balanced product tree as compute_product_mod_parallel() runs it in
    /// production. A zero max_threads selects the hardware thread count.
    [[nodiscard]] static std::vector<Integer>
    tree_with_threads(const Factors& pairs, const Ring& ring, size_t max_threads) {
        return HenselSqrt::compute_product_mod_parallel(pairs, ring.f, ring.d, ring.modulus, false,
                                                        max_threads);
    }

    /// Sequential accumulation of canonical factors, the algorithm the tree
    /// replaced. It stays here as the reference the tree must match bit for bit.
    [[nodiscard]] static std::vector<Integer> reference(const Factors& pairs, const Ring& ring) {
        const std::vector<Integer>& f = ring.f;
        const uint32_t d = ring.d;
        const Integer& modulus = ring.modulus;

        auto fli = HenselSqrt::compute_f_lead_inv(f, d, modulus);
        Integer linear_constant;
        if (d == 1) {
            linear_constant = f[0] * fli;
            linear_constant %= modulus;
        }
        Integer b_value;
        std::vector<Integer> product(d);
        product[0] = int64_t(1);
        std::vector<Integer> factor(d);
        for (const auto& [a, b] : pairs) {
            factor[0] = a;
            if (d == 1) {
                b_value = b;
                mpz_addmul(factor[0].get_mpz(), b_value.get_mpz(), linear_constant.get_mpz());
            }
            factor[0] %= modulus;
            if (factor[0].is_negative())
                factor[0] += modulus;
            if (d > 1) {
                factor[1] = b;
                factor[1].negate();
                factor[1] %= modulus;
                if (factor[1].is_negative())
                    factor[1] += modulus;
            }
            product = HenselSqrt::poly_mul_mod(product, factor, f, d, modulus, fli);
        }
        return product;
    }
};

} // namespace gnfs::sqrt

using gnfs::sqrt::HenselProductTestPeer;

namespace {

// Reduces v into [0, modulus).
void canonicalize(Integer& v, const Integer& modulus) {
    v %= modulus;
    if (v.is_negative())
        v += modulus;
}

bool same_coefficients(const std::vector<Integer>& a, const std::vector<Integer>& b) {
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].compare(b[i]) != 0)
            return false;
    }
    return true;
}

bool canonical_representative(const std::vector<Integer>& v, const Integer& modulus) {
    for (const Integer& coefficient : v) {
        if (coefficient.is_negative() || coefficient.compare(modulus) >= 0)
            return false;
    }
    return true;
}

// Independent oracle that uses no HenselSqrt helper. It multiplies the running
// product by (a - b*x) over Z[x], removes the x^d term with
// x^d = -(f[0] + ... + f[d-1] x^(d-1)) / f[d], and keeps every coefficient in
// [0, modulus).
std::vector<Integer> schoolbook_product(const Factors& pairs, const Ring& ring) {
    const std::vector<Integer>& f = ring.f;
    const uint32_t d = ring.d;
    const Integer& modulus = ring.modulus;

    Integer f_lead = f[d];
    canonicalize(f_lead, modulus);
    Integer f_lead_inv;
    TEST_ASSERT(mpz_invert(f_lead_inv.get_mpz(), f_lead.get_mpz(), modulus.get_mpz()) != 0);

    std::vector<Integer> product(d);
    product[0] = int64_t(1);
    for (const auto& [a, b] : pairs) {
        Integer constant(a);
        Integer linear(b);
        linear.negate();
        std::vector<Integer> next(d + 1U);
        for (uint32_t i = 0; i < d; ++i) {
            mpz_addmul(next[i].get_mpz(), product[i].get_mpz(), constant.get_mpz());
            mpz_addmul(next[i + 1].get_mpz(), product[i].get_mpz(), linear.get_mpz());
        }
        Integer scaled_lead = next[d];
        canonicalize(scaled_lead, modulus);
        if (!scaled_lead.is_zero()) {
            scaled_lead *= f_lead_inv;
            canonicalize(scaled_lead, modulus);
            for (uint32_t i = 0; i < d; ++i) {
                Integer subtrahend = scaled_lead;
                subtrahend *= f[i];
                canonicalize(subtrahend, modulus);
                next[i] -= subtrahend;
            }
        }
        for (uint32_t i = 0; i < d; ++i) {
            canonicalize(next[i], modulus);
            product[i] = next[i];
        }
    }
    return product;
}

// Compares one tree result with the sequential reference and the schoolbook
// oracle. The reference must be canonical, which is the representative the
// former production code returned.
bool check_against_oracles(const char* label, const std::vector<Integer>& actual,
                           const Factors& pairs, const Ring& ring) {
    const auto expected = HenselProductTestPeer::reference(pairs, ring);
    const auto oracle = schoolbook_product(pairs, ring);
    const bool reference_canonical = canonical_representative(expected, ring.modulus);
    const bool oracle_matches = same_coefficients(oracle, expected);
    const bool tree_matches = same_coefficients(actual, expected);
    const bool tree_canonical = canonical_representative(actual, ring.modulus);
    if (!reference_canonical || !oracle_matches || !tree_matches || !tree_canonical) {
        std::cout << "  MISMATCH in the " << label << " for degree " << ring.d << " with "
                  << pairs.size() << " factors: reference canonical=" << reference_canonical
                  << ", oracle matches=" << oracle_matches << ", tree matches=" << tree_matches
                  << ", tree canonical=" << tree_canonical << std::endl;
        return false;
    }
    return true;
}

// Deterministic factors from a 64-bit linear congruential generator. Every
// seventh factor is a pure constant (b = 0) and every eleventh one has a = 0,
// so the paths that meet zero leading coefficients are covered. `wide` switches
// b from small values to full 64-bit ones.
Factors make_pairs(size_t count, uint64_t seed, bool wide) {
    Factors pairs;
    pairs.reserve(count);
    uint64_t state = seed * 6364136223846793005ULL + 1442695040888963407ULL;
    for (size_t i = 0; i < count; ++i) {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        int64_t a = static_cast<int64_t>(state >> 33) % 2003 - 1001;
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        uint64_t b = wide ? state : (state >> 11) % 97U;
        if (i % 7 == 0) {
            b = 0;
        }
        if (i % 11 == 0) {
            a = 0;
        }
        pairs.emplace_back(a, b);
    }
    return pairs;
}

// Modulus prime^(2^lifts), the shape of final_mod in the Hensel lift.
Integer lifted_modulus(uint64_t prime, unsigned lifts) {
    Integer modulus;
    mpz_ui_pow_ui(modulus.get_mpz(), static_cast<unsigned long>(prime),
                  static_cast<unsigned long>(1ULL << lifts));
    return modulus;
}

// Defining polynomials of degree one to five. Every leading coefficient stays
// coprime to the test primes, so the reduction by f is well defined modulo
// every test modulus.
std::vector<std::vector<Integer>> fields() {
    return {
        // 7 + 3x
        {Integer(7), Integer(3)},
        // 5 - 3x + x^2
        {Integer(5), Integer(-3), Integer(1)},
        // 2 + x + 3x^2
        {Integer(2), Integer(1), Integer(3)},
        // 2 - x + x^3
        {Integer(2), Integer(0), Integer(-1), Integer(1)},
        // 7 + 2x - x^3 + 6x^5
        {Integer(7), Integer(2), Integer(0), Integer(-1), Integer(0), Integer(6)},
    };
}

struct ModulusCase {
    uint64_t prime;
    unsigned lifts;
};

std::vector<ModulusCase> modulus_cases() {
    return {{1009, 0}, {1013, 1}, {1009, 3}, {1013, 6}, {1009, 7}};
}

void test_identity_and_single_factor() {
    std::cout << "Testing the empty product and a single factor..." << std::endl;

    Ring ring;
    ring.f = {Integer(2), Integer(0), Integer(-1), Integer(1)}; // x^3 - x + 2
    ring.d = 3;
    ring.modulus = lifted_modulus(1009U, 1);

    const Factors empty;
    const auto identity = HenselProductTestPeer::tree(empty, ring);
    TEST_ASSERT(identity.size() == 3);
    TEST_ASSERT(identity[0].is_one());
    TEST_ASSERT(identity[1].is_zero());
    TEST_ASSERT(identity[2].is_zero());

    // The single factor (-5) - 7x reduces to residues in [0, modulus).
    const Factors single_pair = {{-5, 7}};
    const auto single = HenselProductTestPeer::tree(single_pair, ring);
    TEST_ASSERT(single.size() == 3);
    TEST_ASSERT(single[0].compare(ring.modulus - Integer(5)) == 0);
    TEST_ASSERT(single[1].compare(ring.modulus - Integer(7)) == 0);
    TEST_ASSERT(single[2].is_zero());
    TEST_ASSERT(check_against_oracles("serial tree", single, single_pair, ring));

    // Constants only: 3 * (-3) = -9 has no x^d term to reduce, so the tree has
    // to canonicalize the signed root itself.
    const Factors constants = {{3, 0}, {-3, 0}};
    const auto negative = HenselProductTestPeer::tree(constants, ring);
    TEST_ASSERT(negative.size() == 3);
    TEST_ASSERT(negative[0].compare(ring.modulus - Integer(9)) == 0);
    TEST_ASSERT(negative[1].is_zero());
    TEST_ASSERT(negative[2].is_zero());
    TEST_ASSERT(check_against_oracles("serial tree", negative, constants, ring));

    // (-x)^2 = x^2 needs no reduction at all.
    const Factors pure_linear = {{0, 1}, {0, 1}};
    const auto square = HenselProductTestPeer::tree(pure_linear, ring);
    TEST_ASSERT(square.size() == 3);
    TEST_ASSERT(square[0].is_zero());
    TEST_ASSERT(square[1].is_zero());
    TEST_ASSERT(square[2].is_one());
    TEST_ASSERT(check_against_oracles("serial tree", square, pure_linear, ring));

    std::cout << "  Empty product and single factor: PASSED" << std::endl;
}

void test_tree_matches_sequential_reference() {
    std::cout << "Testing the product tree against the sequential reference..." << std::endl;

    // Odd and even counts, both sides of every power of two up to 256, and a
    // few hundred factors as in a real dependency.
    const size_t counts[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 33, 100, 128, 129, 300};

    size_t checked = 0;
    for (const ModulusCase& modulus_case : modulus_cases()) {
        Ring ring;
        ring.modulus = lifted_modulus(modulus_case.prime, modulus_case.lifts);
        // Full 64-bit b values make the coefficients outgrow the larger moduli,
        // so both regimes run: intermediates below the modulus and above it.
        const bool wide = modulus_case.lifts >= 3;
        for (const std::vector<Integer>& f : fields()) {
            ring.f = f;
            ring.d = static_cast<uint32_t>(f.size() - 1);
            for (const size_t count : counts) {
                const Factors pairs = make_pairs(count, 11 * count + modulus_case.prime, wide);
                const auto tree = HenselProductTestPeer::tree(pairs, ring);
                TEST_ASSERT(check_against_oracles("serial tree", tree, pairs, ring));
                ++checked;
            }
        }
    }
    std::cout << "  " << checked << " products matched bit for bit: PASSED" << std::endl;
}

void test_parallel_tree_matches_sequential_tree() {
    std::cout << "Testing the parallel product tree against the sequential tree..." << std::endl;

    // 600 factors clear the 50-per-thread threshold for 12 workers, so every
    // host with at least two hardware threads takes the worker path.
    const unsigned hw = std::thread::hardware_concurrency();
    if (hw <= 1) {
        std::cout << "  SKIP: hardware concurrency " << hw << " cannot run the worker path"
                  << std::endl;
        return;
    }

    Ring ring;
    ring.modulus = lifted_modulus(1013U, 6);
    const Factors pairs = make_pairs(600, 4242, true);
    for (const std::vector<Integer>& f : fields()) {
        ring.f = f;
        ring.d = static_cast<uint32_t>(f.size() - 1);
        const auto expected = HenselProductTestPeer::tree(pairs, ring);
        TEST_ASSERT(check_against_oracles("serial tree", expected, pairs, ring));
        for (const size_t threads : {size_t(2), size_t(4), size_t(12)}) {
            const auto parallel = HenselProductTestPeer::tree_with_threads(pairs, ring, threads);
            TEST_ASSERT(same_coefficients(parallel, expected));
        }
    }
    std::cout << "  Parallel and sequential trees agree: PASSED" << std::endl;
}

} // namespace

int main() {
    int failed = 0;

    std::cout << "=== Hensel Product Tree Tests ===" << std::endl << std::endl;

    failed += !run_case(test_identity_and_single_factor);
    failed += !run_case(test_tree_matches_sequential_reference);
    failed += !run_case(test_parallel_tree_matches_sequential_tree);

    if (failed != 0) {
        std::cout << failed << " test case(s) failed" << std::endl;
        return 1;
    }

    std::cout << std::endl << "=== All Hensel Product Tree Tests PASSED ===" << std::endl;
    return 0;
}
