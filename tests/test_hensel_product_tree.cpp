// test_hensel_product_tree.cpp - Balanced product tree for the Hensel lift
//
// HenselSqrt::compute_product_mod() and compute_product_mod_parallel() build
// the product of all (a - b*x) factors in Z[x]/(f, modulus) with a bottom-up
// balanced product tree instead of a per-factor sequential accumulation. The
// ring is commutative and associative, so the tree must return the same
// coefficients bit for bit. This binary pins that equivalence for several
// primes, moduli, degrees, and factor counts against two oracles:
//   * a sequential accumulation kept here as the reference, which calls the
//     same HenselSqrt::poly_mul_mod() as the all-modular tree, and
//   * an independent schoolbook oracle that uses plain Integer arithmetic.
//
// While every coefficient of a node stays below half the width of the modulus,
// the tree multiplies with HenselSqrt::poly_mul_small(): exact integer
// arithmetic reduced by f, which multiplies the element by f[d] in every
// reduction step and divides f[d]^E out again at the root. The third case
// compares that tree with the all-modular tree and with the reference for
// monic polynomials and for polynomials with the composite leading
// coefficients 12 and 60, in degrees two to five.
//
// The worker-path case also runs in the narrow ThreadSanitizer lane
// (./scripts/test.sh tsan-relation). A value comparison only exposes a race
// between the workers of one level when the timing happens to show it, so the
// lane is what pins the read and write isolation of a level.

#include <gnfs/core/integer.hpp>
#include <gnfs/sqrt/hensel_sqrt.hpp>

#include "support/test_assert.hpp"

#include <bit>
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
    using Stats = HenselSqrt::ProductTreeStats;

    /// Balanced product tree on the calling thread, as production runs it.
    [[nodiscard]] static std::vector<Integer> tree(const Factors& pairs, const Ring& ring) {
        return HenselSqrt::compute_product_mod(pairs, ring.f, ring.d, ring.modulus);
    }

    /// The bound of the small-coefficient path that production uses for the ring.
    [[nodiscard]] static size_t default_small_bits(const Ring& ring) {
        return HenselSqrt::default_small_coefficient_bits(ring.modulus);
    }

    /// Balanced product tree on the calling thread with an explicit bound of
    /// the small-coefficient path, and the statistics of its levels. A node
    /// stays small while every coefficient is shorter than `small_bits` bits;
    /// zero forbids small nodes and gives the all-modular tree.
    [[nodiscard]] static std::vector<Integer>
    tree_with_bound(const Factors& pairs, const Ring& ring, size_t small_bits, Stats& stats) {
        return HenselSqrt::compute_product_mod_tree(pairs, ring.f, ring.d, ring.modulus, 1, &stats,
                                                    small_bits);
    }

    /// Balanced product tree as compute_product_mod_parallel() runs it in
    /// production, with the statistics of its levels. A zero max_threads
    /// selects the hardware thread count.
    [[nodiscard]] static std::vector<Integer>
    tree_with_threads(const Factors& pairs, const Ring& ring, size_t max_threads, Stats& stats) {
        return HenselSqrt::compute_product_mod_parallel(pairs, ring.f, ring.d, ring.modulus, false,
                                                        max_threads, &stats);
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

// At least one coefficient is not zero. A comparison of two zero products
// says nothing, so the cases that rely on real values check this first.
bool nonzero(const std::vector<Integer>& v) {
    for (const Integer& coefficient : v) {
        if (!coefficient.is_zero())
            return true;
    }
    return false;
}

using Stats = HenselProductTestPeer::Stats;

// The tree reports one entry per level, and every node that a level consumes
// is either small or a full-size residue. `levels` is the number of levels
// that `count` factors produce.
bool levels_count_every_node(const Stats& stats, size_t levels) {
    if (stats.levels != levels || stats.per_level.size() != levels)
        return false;
    for (const Stats::Level& level : stats.per_level) {
        if (level.small_nodes + level.full_nodes != level.nodes)
            return false;
    }
    return true;
}

// Some level of the tree consumes a full-size residue, so the tree switched
// from small coefficients to modular arithmetic. A node that a level carries
// up from below stays small, so a level above the switch can still hold one.
bool some_level_consumes_full_nodes(const Stats& stats) {
    for (const Stats::Level& level : stats.per_level) {
        if (level.full_nodes > 0)
            return true;
    }
    return false;
}

// No level of the tree consumes a small node.
bool no_level_is_small(const Stats& stats) {
    for (const Stats::Level& level : stats.per_level) {
        if (level.small_nodes != 0)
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
// so the paths that meet zero leading coefficients are covered. A zero factor
// would make every product that contains it zero and the comparisons below
// trivial, so each rule keeps the other value away from zero: the constant
// rule skips the factors with a = 0 and never draws a = 0 itself, and the rule
// with a = 0 never keeps a b of zero. `wide` switches b from small values to
// full 64-bit ones.
Factors make_pairs(size_t count, uint64_t seed, bool wide) {
    Factors pairs;
    pairs.reserve(count);
    uint64_t state = seed * 6364136223846793005ULL + 1442695040888963407ULL;
    for (size_t i = 0; i < count; ++i) {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        int64_t a = static_cast<int64_t>(state >> 33) % 2003 - 1001;
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        uint64_t b = wide ? state : (state >> 11) % 97U;
        if (i % 7 == 0 && i % 11 != 0) {
            b = 0;
            if (a == 0) {
                a = 1;
            }
        }
        if (i % 11 == 0) {
            a = 0;
            if (b == 0) {
                b = 1;
            }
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

// Defining polynomials of degree two to five with a monic leading coefficient
// and with the composite leading coefficients 12 and 60. A leading coefficient
// other than one makes poly_mul_small scale by f[d], and the root has to
// divide the scale out again. Every leading coefficient is coprime to the
// test primes.
std::vector<std::vector<Integer>> small_fields() {
    return {
        {Integer(5), Integer(-3), Integer(1)},
        {Integer(5), Integer(-3), Integer(12)},
        {Integer(-7), Integer(13), Integer(60)},
        {Integer(2), Integer(0), Integer(-1), Integer(1)},
        {Integer(2), Integer(0), Integer(-1), Integer(12)},
        {Integer(-3), Integer(5), Integer(7), Integer(60)},
        {Integer(-2), Integer(1), Integer(3), Integer(0), Integer(1)},
        {Integer(1), Integer(-4), Integer(2), Integer(5), Integer(12)},
        {Integer(2), Integer(6), Integer(-1), Integer(4), Integer(60)},
        {Integer(7), Integer(2), Integer(0), Integer(-1), Integer(0), Integer(1)},
        {Integer(7), Integer(2), Integer(0), Integer(-1), Integer(0), Integer(12)},
        {Integer(-11), Integer(2), Integer(0), Integer(-1), Integer(9), Integer(60)},
    };
}

// The wide generator gives the leaves coefficients of up to 64 bits, and its
// constant factors coefficients of up to 10. With the default bound at half the
// width of the modulus, p^4 puts the bound below the wide coefficients, so the
// tree multiplies full-size from the start; p^32 switches between the second
// and the third level, and p^128 between the fourth and the fifth.
std::vector<ModulusCase> small_modulus_cases() {
    return {{1013, 2}, {1009, 5}, {1013, 7}};
}

// The fields of the first case plus two with a composite leading coefficient,
// so the worker path also carries the scale steps of poly_mul_small.
std::vector<std::vector<Integer>> worker_path_fields() {
    auto result = fields();
    result.push_back({Integer(2), Integer(0), Integer(-1), Integer(12)});
    result.push_back({Integer(-11), Integer(2), Integer(0), Integer(-1), Integer(9), Integer(60)});
    return result;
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

    // A zero factor makes the whole product zero, whatever the others are.
    const Factors with_zero = {{0, 0}, {3, 1}, {-4, 2}};
    const auto zero = HenselProductTestPeer::tree(with_zero, ring);
    TEST_ASSERT(zero.size() == 3);
    for (const Integer& coefficient : zero) {
        TEST_ASSERT(coefficient.is_zero());
    }
    TEST_ASSERT(check_against_oracles("serial tree", zero, with_zero, ring));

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

// The small-coefficient tree, the all-modular tree, and the sequential
// reference must agree bit for bit, and the levels must show where the default
// tree switches from small coefficients to full-size residues. `tree` receives
// the product of the tree with the default bound.
bool check_small_tree(const char* label, const Factors& pairs, const Ring& ring, size_t small_bits,
                      std::vector<Integer>& tree) {
    const auto expected = HenselProductTestPeer::reference(pairs, ring);
    Stats small_stats;
    const auto small_tree =
        HenselProductTestPeer::tree_with_bound(pairs, ring, small_bits, small_stats);
    Stats modular_stats;
    const auto modular_tree = HenselProductTestPeer::tree_with_bound(pairs, ring, 0, modular_stats);
    tree = small_tree;

    const size_t count = pairs.size();
    const size_t levels = std::bit_width(count - 1);
    const bool is_nonzero = nonzero(expected);
    // The all-modular tree never meets a small node. With the default bound
    // above the widest coefficient of a leaf, every leaf of the other tree is
    // small; with the bound below it, the wide leaves are full-size from the
    // start. Either way the tree reaches a level that consumes full-size
    // residues.
    const bool wide_leaves_are_small = small_bits > 64;
    const bool values_match = canonical_representative(small_tree, ring.modulus) &&
                              same_coefficients(small_tree, modular_tree) &&
                              same_coefficients(small_tree, expected);
    const bool levels_counted = levels_count_every_node(small_stats, levels) &&
                                levels_count_every_node(modular_stats, levels);
    const bool modular_never_small = no_level_is_small(modular_stats);
    const bool small_switched = some_level_consumes_full_nodes(small_stats);
    const Stats::Level& bottom = small_stats.per_level.front();
    const bool leaves_as_expected =
        wide_leaves_are_small ? bottom.small_nodes == count : bottom.full_nodes > 0;
    const bool ok = is_nonzero && values_match && levels_counted && modular_never_small &&
                    small_switched && leaves_as_expected;
    if (!ok) {
        std::cout << "  MISMATCH in the " << label << " for degree " << ring.d << " with " << count
                  << " factors and the small bound " << small_bits << ", nonzero=" << is_nonzero
                  << ", values match=" << values_match << ", levels counted=" << levels_counted
                  << ", all-modular tree never small=" << modular_never_small
                  << ", small tree switched=" << small_switched
                  << ", leaves as expected=" << leaves_as_expected << std::endl;
    }
    return ok;
}

void test_small_coefficient_tree_matches_all_modular_tree() {
    std::cout << "Testing the small-coefficient tree against the all-modular tree..." << std::endl;

    // Two counts, an odd one just above a power of two and an even one six
    // times that power of two, under every modulus.
    const unsigned hw = std::thread::hardware_concurrency();
    size_t checked = 0;
    for (const ModulusCase& modulus_case : small_modulus_cases()) {
        Ring ring;
        ring.modulus = lifted_modulus(modulus_case.prime, modulus_case.lifts);
        const size_t small_bits = HenselProductTestPeer::default_small_bits(ring);
        for (const std::vector<Integer>& f : small_fields()) {
            ring.f = f;
            ring.d = static_cast<uint32_t>(f.size() - 1);
            for (const size_t count : {size_t(257), size_t(1536)}) {
                const Factors pairs = make_pairs(count, 11 * count + modulus_case.prime, true);
                std::vector<Integer> serial;
                bool ok =
                    check_small_tree("small-coefficient tree", pairs, ring, small_bits, serial);
                if (count == 1536 && hw > 1) {
                    // Below the worker bound every level stays on the calling
                    // thread, so this is the production shape of the tree.
                    Stats stats;
                    const auto parallel =
                        HenselProductTestPeer::tree_with_threads(pairs, ring, 2, stats);
                    ok = ok && same_coefficients(parallel, serial);
                }
                TEST_ASSERT(ok);
                ++checked;
            }
        }
    }
    std::cout << "  " << checked << " products matched bit for bit: PASSED" << std::endl;

    // A leading coefficient that a prime of the modulus divides has no inverse,
    // so the scale of poly_mul_small could not come off. The tree then stays
    // all-modular, whatever bound it gets, and returns what the former tree
    // returned for such an input. The product is not zero, so the comparisons
    // compare real residues.
    Ring ring;
    ring.f = {Integer(1), Integer(0), Integer(1013)};
    ring.d = 2;
    ring.modulus = lifted_modulus(1013U, 5);
    const Factors pairs = make_pairs(600, 4242, false);
    const auto expected = HenselProductTestPeer::reference(pairs, ring);
    TEST_ASSERT(nonzero(expected));
    Stats stats;
    const auto product = HenselProductTestPeer::tree_with_bound(pairs, ring, 1000, stats);
    TEST_ASSERT(same_coefficients(product, expected));
    TEST_ASSERT(same_coefficients(HenselProductTestPeer::tree(pairs, ring), expected));
    TEST_ASSERT(no_level_is_small(stats));
    std::cout << "  A leading coefficient without an inverse keeps the tree all-modular: PASSED"
              << std::endl;
}

void test_parallel_tree_matches_sequential_tree() {
    std::cout << "Testing the parallel product tree against the sequential tree..." << std::endl;

    const unsigned hw = std::thread::hardware_concurrency();
    if (hw <= 1) {
        std::cout << "  SKIP: hardware concurrency " << hw << " cannot run the worker path"
                  << std::endl;
        return;
    }

    // 10240 factors clear the 50-per-thread threshold for 12 workers. The tree
    // hands a level to workers once its pair count times the longest
    // coefficient of its nodes reaches PRODUCT_TREE_SERIAL_WORK_BITS. The wide
    // leaves have 64-bit coefficients, so the bottom level counts 5120 × 64,
    // and the next three levels count as much or more: four levels run on
    // workers. The first three multiply with poly_mul_small, the fourth with
    // poly_mul_mod after its nodes switched to full-size residues; the levels
    // above stay on the calling thread.
    Ring ring;
    ring.modulus = lifted_modulus(1013U, 6);
    const Factors pairs = make_pairs(10240, 4242, true);
    const size_t levels = std::bit_width(pairs.size() - 1);
    for (const std::vector<Integer>& f : worker_path_fields()) {
        ring.f = f;
        ring.d = static_cast<uint32_t>(f.size() - 1);
        const auto expected = HenselProductTestPeer::tree(pairs, ring);
        TEST_ASSERT(check_against_oracles("serial tree", expected, pairs, ring));
        for (const size_t threads : {size_t(2), size_t(4), size_t(12)}) {
            Stats stats;
            const auto parallel =
                HenselProductTestPeer::tree_with_threads(pairs, ring, threads, stats);
            TEST_ASSERT(same_coefficients(parallel, expected));
            TEST_ASSERT(levels_count_every_node(stats, levels));
            for (const Stats::Level& level : stats.per_level) {
                TEST_ASSERT(level.workers >= 1);
                TEST_ASSERT(level.workers <= threads);
            }
            // The premise of this case: workers multiplied the bottom four
            // levels, and the single pair under the root stayed on the calling
            // thread.
            for (size_t level = 0; level < 4; ++level) {
                TEST_ASSERT(stats.per_level[level].workers > 1);
            }
            TEST_ASSERT(stats.per_level.back().workers == 1);
            if (ring.d > 1) {
                // The leaves are small, and the fourth level consumes full-size
                // residues only.
                TEST_ASSERT(stats.per_level[0].small_nodes == stats.per_level[0].nodes);
                TEST_ASSERT(stats.per_level[3].full_nodes == stats.per_level[3].nodes);
            }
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
    failed += !run_case(test_small_coefficient_tree_matches_all_modular_tree);
    failed += !run_case(test_parallel_tree_matches_sequential_tree);

    if (failed != 0) {
        std::cout << failed << " test case(s) failed" << std::endl;
        return 1;
    }

    std::cout << std::endl << "=== All Hensel Product Tree Tests PASSED ===" << std::endl;
    return 0;
}
