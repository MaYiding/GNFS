// test_ladder_diagnostics.cpp — Checks for the pure helpers behind the
// diagnostics of the GNFS evidence ladder record, and for its heartbeat thread
//
// tests/test_gnfs_e2e_ladder.cpp runs only nightly and asserts nothing about
// the diagnostics it writes, so a regression in them would change the nightly
// evidence without failing a test. This instant CTest checks the helpers in
// tests/support/ladder_diagnostics.hpp:
//
//   * The F2 arithmetic and the polynomial classification against brute-force
//     references, for every monic polynomial of degree 1 through 8.
//   * The classification of the square-root failure logs on the message texts
//     that src/api/pipeline.cpp and include/gnfs/sqrt/ emit.
//   * The parsing of the log line that ends every square-root attempt with
//     the wall-clock time of its steps.
//   * The parsing of the two summary logs that end the sieve stage, of the
//     summary log that ends the linear algebra phase, and of the summary log
//     of the cofactorization that follows the two sieve summaries.
//   * The attempt tracking that counts the failures the pipeline logs nothing
//     about.
//   * The comparison of two polynomial selections, the category names, and
//     the UTF-8 cut of a message sample.
//   * The heartbeat line that the ladder prints on stderr, and the one-line
//     summary of the log message it carries.
//
// It also checks the thread in tests/support/ladder_heartbeat.hpp: it prints
// the stored state per interval, an event during the run reaches the later
// lines, and a stop wakes the thread and joins it.

#include "support/ladder_diagnostics.hpp"
#include "support/ladder_heartbeat.hpp"
#include "support/scoped_environment_stderr.hpp"

#include "support/test_assert.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using gnfs::api::LogEntry;
using gnfs::api::LogLevel;
using gnfs::api::Phase;
using gnfs::tests::support::ScopedStderrCapture;

// The helpers under test.
namespace diag = gnfs::tests::support;

namespace {

using F2Polynomial = diag::F2Polynomial;
using diag::F2Division;

constexpr int kMaxDegree = 8;

// ------------------------------------------------------------
// Brute-force references, independent of the helpers under test
// ------------------------------------------------------------

[[nodiscard]] F2Polynomial reference_trimmed(F2Polynomial polynomial) {
    while (!polynomial.empty() && polynomial.back() == 0U) {
        polynomial.pop_back();
    }
    return polynomial;
}

// The monic polynomials of `degree`, ascending by the bits of their lower
// coefficients.
[[nodiscard]] std::vector<F2Polynomial> monic_polynomials(int degree) {
    const size_t count = size_t{1} << degree;
    std::vector<F2Polynomial> polynomials;
    polynomials.reserve(count);
    for (size_t bits = 0; bits < count; ++bits) {
        F2Polynomial polynomial(static_cast<size_t>(degree) + 1U, 0U);
        for (int exponent = 0; exponent < degree; ++exponent) {
            const unsigned coefficient = static_cast<unsigned>((bits >> exponent) & 1U);
            polynomial[static_cast<size_t>(exponent)] = coefficient;
        }
        polynomial[static_cast<size_t>(degree)] = 1U;
        polynomials.push_back(std::move(polynomial));
    }
    return polynomials;
}

[[nodiscard]] F2Polynomial reference_product(const F2Polynomial& a, const F2Polynomial& b) {
    F2Polynomial product(a.size() + b.size() + 1U, 0U);
    for (size_t i = 0; i < a.size(); ++i) {
        for (size_t j = 0; j < b.size(); ++j) {
            product[i + j] ^= a[i] & b[j];
        }
    }
    return reference_trimmed(std::move(product));
}

struct ReferenceDivision final {
    F2Polynomial quotient;
    F2Polynomial remainder;
};

// Division by a nonzero monic divisor, from the top coefficient downwards.
[[nodiscard]] ReferenceDivision reference_divide(F2Polynomial dividend,
                                                 const F2Polynomial& divisor) {
    ReferenceDivision division;
    while (!dividend.empty() && dividend.size() >= divisor.size()) {
        const size_t shift = dividend.size() - divisor.size();
        if (division.quotient.size() <= shift) {
            division.quotient.resize(shift + 1U, 0U);
        }
        division.quotient[shift] = 1U;
        for (size_t index = 0; index < divisor.size(); ++index) {
            dividend[shift + index] ^= divisor[index];
        }
        dividend = reference_trimmed(std::move(dividend));
    }
    division.remainder = std::move(dividend);
    return division;
}

// The irreducible monic polynomials of each degree from 1 to kMaxDegree,
// found by trial division against the shorter ones.
class IrreducibleTable final {
public:
    IrreducibleTable() {
        for (int degree = 1; degree <= kMaxDegree; ++degree) {
            std::vector<F2Polynomial> found;
            for (const F2Polynomial& candidate : monic_polynomials(degree)) {
                if (is_irreducible(candidate)) {
                    found.push_back(candidate);
                }
            }
            by_degree_.push_back(std::move(found));
        }
    }

    // The irreducible polynomials of `degree`, which is at least one.
    [[nodiscard]] const std::vector<F2Polynomial>& of_degree(int degree) const {
        return by_degree_[static_cast<size_t>(degree - 1)];
    }

private:
    [[nodiscard]] bool is_irreducible(const F2Polynomial& candidate) const {
        const int degree = static_cast<int>(candidate.size()) - 1;
        for (int lower = 1; 2 * lower <= degree; ++lower) {
            for (const F2Polynomial& divisor : of_degree(lower)) {
                if (reference_divide(candidate, divisor).remainder.empty()) {
                    return false;
                }
            }
        }
        return true;
    }

    std::vector<std::vector<F2Polynomial>> by_degree_;
};

using ReferenceFactor = std::pair<F2Polynomial, size_t>;

// Reference factorization by trial division over the table. Every
// irreducible factor of the input has a degree of at most half the degree
// of the input, except at most one that is left over.
[[nodiscard]] std::vector<ReferenceFactor> reference_factorize(F2Polynomial polynomial,
                                                               const IrreducibleTable& table) {
    std::vector<ReferenceFactor> factors;
    const int degree = static_cast<int>(polynomial.size()) - 1;
    for (int factor_degree = 1; 2 * factor_degree <= degree; ++factor_degree) {
        for (const F2Polynomial& irreducible : table.of_degree(factor_degree)) {
            if (!reference_divide(polynomial, irreducible).remainder.empty()) {
                continue;
            }
            size_t multiplicity = 0;
            while (reference_divide(polynomial, irreducible).remainder.empty()) {
                polynomial = reference_divide(std::move(polynomial), irreducible).quotient;
                ++multiplicity;
            }
            factors.emplace_back(irreducible, multiplicity);
        }
    }
    if (polynomial.size() > 1U) {
        // The rest has no factor of degree up to half the degree of the
        // input, so it is one irreducible polynomial.
        factors.emplace_back(std::move(polynomial), 1U);
    }
    return factors;
}

[[nodiscard]] size_t reference_multiplicity(const std::vector<ReferenceFactor>& factors,
                                            const F2Polynomial& irreducible) {
    for (const ReferenceFactor& factor : factors) {
        if (factor.first == irreducible) {
            return factor.second;
        }
    }
    return 0;
}

[[nodiscard]] F2Polynomial reference_power(const F2Polynomial& base, size_t exponent) {
    F2Polynomial power{1U};
    for (size_t index = 0; index < exponent; ++index) {
        power = reference_product(power, base);
    }
    return power;
}

// A power h^k of a polynomial of lower degree exists or not: try every k that
// divides the degree and every monic base of degree n / k.
[[nodiscard]] bool reference_is_perfect_power(const F2Polynomial& polynomial) {
    const int degree = static_cast<int>(polynomial.size()) - 1;
    for (int exponent = 2; exponent <= degree; ++exponent) {
        if (degree % exponent != 0) {
            continue;
        }
        for (const F2Polynomial& base : monic_polynomials(degree / exponent)) {
            if (reference_power(base, static_cast<size_t>(exponent)) == polynomial) {
                return true;
            }
        }
    }
    return false;
}

// ------------------------------------------------------------
// Polynomials over F2
// ------------------------------------------------------------

void test_f2_classification_examples() {
    using Type = diag::F2PolynomialType;
    // x^3 + x + 1 has no root and is irreducible.
    TEST_ASSERT(diag::f2_classify(F2Polynomial{1U, 1U, 0U, 1U}) == Type{true, 0, false, true});
    // (x + 1)^3 = x^3 + x^2 + x + 1.
    TEST_ASSERT(diag::f2_classify(F2Polynomial{1U, 1U, 1U, 1U}) == Type{false, 3, true, false});
    // (x + 1)^4 = x^4 + 1.
    TEST_ASSERT(diag::f2_classify(F2Polynomial{1U, 0U, 0U, 0U, 1U}) == Type{false, 4, true, false});
    // x^2 + x = x (x + 1) is squarefree and reducible.
    TEST_ASSERT(diag::f2_classify(F2Polynomial{0U, 1U, 1U}) == Type{true, 2, false, false});
    // x^3 + 1 = (x + 1)(x^2 + x + 1).
    TEST_ASSERT(diag::f2_classify(F2Polynomial{1U, 0U, 0U, 1U}) == Type{true, 1, false, false});
    // x^3 + x^2 = x^2 (x + 1) is not a perfect power.
    TEST_ASSERT(diag::f2_classify(F2Polynomial{0U, 0U, 1U, 1U}) == Type{false, 3, false, false});
    // x^4 + x^2 + 1 = (x^2 + x + 1)^2.
    TEST_ASSERT(diag::f2_classify(F2Polynomial{1U, 0U, 1U, 0U, 1U}) == Type{false, 0, true, false});
    // x^2 + x + 1 and x^4 + x + 1 are irreducible.
    TEST_ASSERT(diag::f2_classify(F2Polynomial{1U, 1U, 1U}) == Type{true, 0, false, true});
    TEST_ASSERT(diag::f2_classify(F2Polynomial{1U, 1U, 0U, 0U, 1U}) == Type{true, 0, false, true});
    // The linear polynomials.
    TEST_ASSERT(diag::f2_classify(F2Polynomial{0U, 1U}) == Type{true, 1, false, true});
    TEST_ASSERT(diag::f2_classify(F2Polynomial{1U, 1U}) == Type{true, 1, false, true});

    // Division, gcd, and the derivative on the same examples.
    const F2Division exact = diag::f2_divide(F2Polynomial{1U, 1U, 0U, 1U}, F2Polynomial{1U, 1U});
    TEST_ASSERT(exact.remainder == F2Polynomial{1U});
    TEST_ASSERT(exact.quotient == F2Polynomial{0U, 1U, 1U});
    const F2Division square = diag::f2_divide(F2Polynomial{1U, 1U, 1U, 1U}, F2Polynomial{1U, 1U});
    TEST_ASSERT(square.remainder.empty());
    TEST_ASSERT(square.quotient == F2Polynomial{1U, 0U, 1U});
    // x^2 + 1 is (x + 1)^2 and divides (x + 1)^3; x^3 + x + 1 is coprime
    // with x^2 + x, and the gcd of coprime polynomials is the constant one.
    TEST_ASSERT(diag::f2_gcd(F2Polynomial{1U, 1U, 1U, 1U}, F2Polynomial{1U, 0U, 1U}) ==
                F2Polynomial{1U, 0U, 1U});
    TEST_ASSERT(diag::f2_gcd(F2Polynomial{1U, 1U, 0U, 1U}, F2Polynomial{0U, 1U, 1U}) ==
                F2Polynomial{1U});
    TEST_ASSERT(diag::f2_derivative(F2Polynomial{1U, 1U, 1U, 1U}) == F2Polynomial{1U, 0U, 1U});
    TEST_ASSERT(diag::f2_derivative(F2Polynomial{1U, 0U, 1U, 0U, 1U}).empty());
    std::cout << "  F2 classification examples: PASS" << std::endl;
}

// Every monic polynomial of degree 1 through kMaxDegree: the classification
// and the squarefree factorization agree with the references.
void test_f2_classification_matches_references() {
    const IrreducibleTable table;
    size_t checked = 0;
    for (int degree = 1; degree <= kMaxDegree; ++degree) {
        for (const F2Polynomial& polynomial : monic_polynomials(degree)) {
            const std::vector<ReferenceFactor> reference = reference_factorize(polynomial, table);

            const diag::F2PolynomialType type = diag::f2_classify(polynomial);
            bool squarefree = true;
            size_t linear_factors = 0;
            for (const ReferenceFactor& factor : reference) {
                squarefree = squarefree && factor.second == 1;
                if (factor.first == F2Polynomial{0U, 1U} || factor.first == F2Polynomial{1U, 1U}) {
                    linear_factors += factor.second;
                }
            }
            TEST_ASSERT(type.squarefree == squarefree);
            TEST_ASSERT(type.linear_factors == linear_factors);
            TEST_ASSERT(type.perfect_power == reference_is_perfect_power(polynomial));
            const bool irreducible = reference.size() == 1 && reference.front().second == 1;
            TEST_ASSERT(type.irreducible == irreducible);

            std::vector<diag::F2SquarefreeFactor> factors;
            diag::f2_collect_squarefree_factors(polynomial, size_t{1}, factors);
            F2Polynomial rebuilt{1U};
            for (const diag::F2SquarefreeFactor& factor : factors) {
                // A squarefree factor is squarefree, and every irreducible
                // polynomial in it has the multiplicity of the factor.
                const std::vector<ReferenceFactor> inner =
                    reference_factorize(factor.polynomial, table);
                TEST_ASSERT(!inner.empty());
                for (const ReferenceFactor& component : inner) {
                    TEST_ASSERT(component.second == 1);
                    TEST_ASSERT(reference_multiplicity(reference, component.first) ==
                                factor.multiplicity);
                }
                rebuilt = reference_product(
                    rebuilt, reference_power(factor.polynomial, factor.multiplicity));
            }
            // The powers of the factors rebuild the polynomial. With the
            // multiplicities above, the factors then cover the polynomial
            // exactly and share no irreducible polynomial.
            TEST_ASSERT(rebuilt == polynomial);
            ++checked;
        }
    }
    // Degrees 1 through kMaxDegree hold 2 + 4 + ... + 2^kMaxDegree monic
    // polynomials.
    TEST_ASSERT(checked == (size_t{1} << (kMaxDegree + 1)) - 2U);
    std::cout << "  Classified " << checked << " monic polynomials: PASS" << std::endl;
}

// ------------------------------------------------------------
// Failure logs of the square root stage
// ------------------------------------------------------------

[[nodiscard]] LogEntry make_log(LogLevel level, Phase phase, std::string message) {
    LogEntry entry;
    entry.level = level;
    entry.phase = phase;
    entry.timestamp_s = 0.0;
    entry.message = std::move(message);
    return entry;
}

[[nodiscard]] diag::SqrtFailureMatch classify_warn(std::string_view message,
                                                   bool force_couveignes = false) {
    return diag::classify_sqrt_failure_log(
        make_log(LogLevel::Warn, Phase::SquareRoot, std::string(message)), force_couveignes);
}

[[nodiscard]] size_t matched_count(const diag::SqrtFailureMatch& match) {
    size_t count = 0;
    for (bool matched : match.categories) {
        count += matched ? 1U : 0U;
    }
    return count;
}

// The match holds exactly the expected categories and no other one.
void expect_match(const diag::SqrtFailureMatch& match,
                  std::initializer_list<diag::SqrtFailureCategory> expected) {
    for (const diag::SqrtFailureCategory category : expected) {
        TEST_ASSERT(match.has(category));
    }
    TEST_ASSERT(matched_count(match) == expected.size());
}

// The Warn that the pipeline logs for `label`, such as "dependency 3/5",
// when both square roots succeed but both GCDs are trivial.
[[nodiscard]] std::string gcd_trivial_log(std::string_view label) {
    return "Square roots succeeded but both gcds are trivial for " + std::string(label);
}

void test_sqrt_failure_log_classification() {
    // A short name keeps the expected category lists on one line.
    using Cat = diag::SqrtFailureCategory;
    // The texts come from src/api/pipeline.cpp and include/gnfs/sqrt/.
    const std::string algebraic =
        "Algebraic sqrt failed for dependency 1/5, using algebraic value 1 instead: ";
    const std::string rational = "Rational sqrt failed for dependency 2/5: ";
    const std::string couveignes_text = algebraic + "Couveignes algorithm failed";
    const std::string negative_text =
        rational + "Rational sqrt: signed relation product is negative";

    const auto parity = classify_warn(algebraic + "Algebraic ideal powers parity check failed");
    expect_match(parity, {Cat::AlgebraicSqrtFailed, Cat::IdealParityPrecheckFailed});
    const auto no_relations = classify_warn(algebraic + "No relations in dependency");
    expect_match(no_relations, {Cat::AlgebraicSqrtFailed});
    // Couveignes runs only after Hensel lifting returned no root, unless the
    // process forces the Couveignes path.
    const auto couveignes = classify_warn(couveignes_text);
    expect_match(couveignes, {Cat::AlgebraicSqrtFailed, Cat::CouveignesFailed, Cat::HenselRelated});
    const auto forced = classify_warn(couveignes_text, true);
    expect_match(forced, {Cat::AlgebraicSqrtFailed, Cat::CouveignesFailed});
    const auto hensel = classify_warn(algebraic + "Hensel lifting exhausted");
    expect_match(hensel, {Cat::AlgebraicSqrtFailed, Cat::HenselRelated});
    const auto factor_base_parity = classify_warn(rational + "Factor base exponent not even");
    expect_match(factor_base_parity, {Cat::RationalSqrtFailed, Cat::RationalParityFailed});
    const auto large_prime_parity = classify_warn(rational + "Large prime exponent not even");
    expect_match(large_prime_parity, {Cat::RationalSqrtFailed, Cat::RationalParityFailed});
    const auto negative = classify_warn(negative_text);
    expect_match(negative, {Cat::RationalSqrtFailed});

    // Both square roots succeeded, but no GCD returned a proper factor of N.
    // The pipeline logs this outcome as a Warn that names the attempt, and it
    // falls into its own category only, for a single dependency and for an
    // XOR pair alike.
    expect_match(classify_warn(gcd_trivial_log("dependency 3/5")), {Cat::GcdTrivial});
    expect_match(classify_warn(gcd_trivial_log("XOR dependency 7")), {Cat::GcdTrivial});

    // A square-root Warn or Error that names no failure falls into the other
    // bucket, and the three failure signatures count in any phase.
    const std::string none = "No dependencies to try";
    const LogEntry none_entry = make_log(LogLevel::Error, Phase::SquareRoot, none);
    expect_match(diag::classify_sqrt_failure_log(none_entry, false), {Cat::OtherSquareRoot});
    const LogEntry late_entry = make_log(LogLevel::Warn, Phase::FactorExtraction, couveignes_text);
    const auto late = diag::classify_sqrt_failure_log(late_entry, false);
    expect_match(late, {Cat::AlgebraicSqrtFailed, Cat::CouveignesFailed, Cat::HenselRelated});
    const LogEntry late_trivial_entry =
        make_log(LogLevel::Warn, Phase::FactorExtraction, gcd_trivial_log("dependency 3/5"));
    expect_match(diag::classify_sqrt_failure_log(late_trivial_entry, false), {Cat::GcdTrivial});

    // An Info entry and a Warn from another phase are not failures. The
    // trivial-GCD outcome counts only because the pipeline logs it as a Warn.
    // A Warn of the square root stage that names no failure lands in the
    // other bucket.
    const auto started = classify_warn("Starting factor extraction");
    expect_match(started, {Cat::OtherSquareRoot});
    const LogEntry info_entry = make_log(LogLevel::Info, Phase::SquareRoot, negative_text);
    const auto info_level = diag::classify_sqrt_failure_log(info_entry, false);
    TEST_ASSERT(!info_level.any());
    const LogEntry info_trivial_entry =
        make_log(LogLevel::Info, Phase::SquareRoot, gcd_trivial_log("dependency 3/5"));
    TEST_ASSERT(!diag::classify_sqrt_failure_log(info_trivial_entry, false).any());
    const std::string no_factor = "No non-trivial factor found";
    const LogEntry outcome_entry = make_log(LogLevel::Warn, Phase::FactorExtraction, no_factor);
    const auto outcome = diag::classify_sqrt_failure_log(outcome_entry, false);
    TEST_ASSERT(!outcome.any());
    const std::string dropped = "Dropped dependency 3/5: not a null vector of the 10x9 matrix";
    const LogEntry dropped_entry = make_log(LogLevel::Warn, Phase::LinearAlgebra, dropped);
    const auto dropped_match = diag::classify_sqrt_failure_log(dropped_entry, false);
    TEST_ASSERT(!dropped_match.any());
    std::cout << "  Square-root failure log classification: PASS" << std::endl;
}

void test_sqrt_failure_category_names() {
    std::vector<std::string_view> names;
    for (size_t index = 0; index < diag::kSqrtFailureCategoryCount; ++index) {
        const auto category = static_cast<diag::SqrtFailureCategory>(index);
        const std::string_view name = diag::sqrt_failure_category_name(category);
        TEST_ASSERT(name != "unknown");
        TEST_ASSERT(std::find(names.begin(), names.end(), name) == names.end());
        names.push_back(name);
    }
    TEST_ASSERT(diag::sqrt_failure_category_name(diag::SqrtFailureCategory::GcdTrivial) ==
                "gcd_trivial");
    TEST_ASSERT(diag::sqrt_failure_category_name(diag::SqrtFailureCategory::UnloggedFailure) ==
                "unlogged_failure");
    std::cout << "  Square-root failure category names: PASS" << std::endl;
}

// ------------------------------------------------------------
// Timings of the square-root attempts
// ------------------------------------------------------------

[[nodiscard]] std::optional<diag::SqrtAttemptTimings>
parse_timings(std::string_view message, LogLevel level = LogLevel::Info) {
    return diag::parse_sqrt_timings_log(make_log(level, Phase::SquareRoot, std::string(message)));
}

void test_sqrt_timings_log_parsing() {
    using Timings = diag::SqrtAttemptTimings;
    // The texts come from src/api/pipeline.cpp. A dependency of the
    // structured route that yields its factors.
    const std::string succeeded = "Square root timings for dependency 3/5: verify=0ms "
                                  "materialize=12ms rational=3ms algebraic=12345ms gcd=1ms";
    const auto success = parse_timings(succeeded);
    TEST_ASSERT(success.has_value());
    TEST_ASSERT(*success == (Timings{"dependency 3/5", 0U, 12U, 3U, 12345U, 1U}));
    // A dependency whose rational square root failed. The attempt stopped
    // there, so the later steps report zero.
    const std::string failed = "Square root timings for dependency 2/5: verify=0ms "
                               "materialize=11ms rational=2ms algebraic=0ms gcd=0ms";
    const auto failure = parse_timings(failed);
    TEST_ASSERT(failure.has_value());
    TEST_ASSERT(*failure == (Timings{"dependency 2/5", 0U, 11U, 2U, 0U, 0U}));
    // An attempt of the XOR-pair fallback keeps the label of the pair.
    const std::string xor_attempt = "Square root timings for XOR dependency 7: verify=1ms "
                                    "materialize=9ms rational=2ms algebraic=0ms gcd=0ms";
    const auto pair = parse_timings(xor_attempt);
    TEST_ASSERT(pair.has_value());
    TEST_ASSERT(pair->label == "XOR dependency 7");
    TEST_ASSERT(pair->verify_ms == 1U && pair->materialize_ms == 9U && pair->rational_ms == 2U);
    // The legacy vector route materializes nothing, and a fast attempt may
    // report zero everywhere.
    const auto legacy = parse_timings("Square root timings for dependency 1/1: verify=0ms "
                                      "materialize=0ms rational=0ms algebraic=0ms gcd=0ms");
    TEST_ASSERT(legacy.has_value());
    TEST_ASSERT(*legacy == (Timings{"dependency 1/1", 0U, 0U, 0U, 0U, 0U}));
    // Leading zeros change nothing, and an 18-digit count is still a count.
    const auto padded = parse_timings("Square root timings for dependency 1/2: verify=007ms "
                                      "materialize=0ms rational=0ms algebraic=0ms gcd=0ms");
    TEST_ASSERT(padded.has_value() && padded->verify_ms == 7U);
    const auto widest = parse_timings(
        "Square root timings for dependency 1/2: verify=0ms materialize=0ms rational=0ms "
        "algebraic=0ms gcd=999999999999999999ms");
    TEST_ASSERT(widest.has_value());
    TEST_ASSERT(widest->gcd_ms == 999999999999999999ULL);

    // A malformed line yields no timings instead of a partial record: a
    // missing field, a missing unit, a negative or non-numeric value, a count
    // too wide for its type, a separator other than one space, text after the
    // last field, a missing label, or no label terminator at all.
    const std::string prefix = "Square root timings for dependency 1/5: ";
    for (const std::string& tail : std::vector<std::string>{
             // The gcd field is missing.
             "verify=0ms materialize=0ms rational=0ms algebraic=0ms",
             // A later field is missing.
             "verify=0ms materialize=0ms algebraic=0ms gcd=0ms",
             // The unit is missing, or it is not milliseconds.
             "verify=0ms materialize=0ms rational=0ms algebraic=0ms gcd=5",
             "verify=0ms materialize=0ms rational=0ms algebraic=0ms gcd=5s",
             // Negative, empty, and non-numeric values.
             "verify=-5ms materialize=0ms rational=0ms algebraic=0ms gcd=0ms",
             "verify=0ms materialize=ms rational=0ms algebraic=0ms gcd=0ms",
             "verify=0ms materialize=0ms rational=12a3ms algebraic=0ms gcd=0ms",
             // More digits than the record reads.
             "verify=0ms materialize=0ms rational=0ms algebraic=0ms gcd=99999999999999999999ms",
             // Separators other than exactly one space.
             "verify=0ms  materialize=0ms rational=0ms algebraic=0ms gcd=0ms",
             "verify=0msmaterialize=0ms rational=0ms algebraic=0ms gcd=0ms",
             // Fields out of order.
             "verify=0ms rational=0ms materialize=0ms algebraic=0ms gcd=0ms",
             // Text after the last field.
             "verify=0ms materialize=0ms rational=0ms algebraic=0ms gcd=0ms extra",
             "verify=0ms materialize=0ms rational=0ms algebraic=0ms gcd=0ms ",
             // A truncated line.
             "verify=0ms materialize=0ms rati",
         }) {
        const auto malformed = parse_timings(prefix + tail);
        TEST_ASSERT(!malformed.has_value());
    }
    TEST_ASSERT(!parse_timings("Square root timings for dependency 1/5").has_value());
    TEST_ASSERT(!parse_timings("Square root timings for : verify=0ms materialize=0ms "
                               "rational=0ms algebraic=0ms gcd=0ms")
                     .has_value());
    // Another text and another level are not a timing line, and neither is a
    // failure log of the stage.
    TEST_ASSERT(!parse_timings("Starting factor extraction").has_value());
    TEST_ASSERT(!parse_timings("Square root timings dependency 1/5: verify=0ms materialize=0ms "
                               "rational=0ms algebraic=0ms gcd=0ms")
                     .has_value());
    TEST_ASSERT(!parse_timings("dependency 1/5: verify=0ms materialize=0ms rational=0ms "
                               "algebraic=0ms gcd=0ms")
                     .has_value());
    TEST_ASSERT(!parse_timings(succeeded, LogLevel::Warn).has_value());
    TEST_ASSERT(!parse_timings(succeeded, LogLevel::Error).has_value());
    TEST_ASSERT(!parse_timings(succeeded, LogLevel::Debug).has_value());
    const LogEntry trivial_entry =
        make_log(LogLevel::Warn, Phase::SquareRoot, gcd_trivial_log("dependency 3/5"));
    TEST_ASSERT(!diag::parse_sqrt_timings_log(trivial_entry).has_value());
    // The timing line of an attempt is an Info entry, so it is no failure of
    // the stage and it leaves the attempt tracker unaffected.
    const LogEntry timing_entry = make_log(LogLevel::Info, Phase::SquareRoot, succeeded);
    TEST_ASSERT(!diag::classify_sqrt_failure_log(timing_entry, false).any());
    // The line is read whatever the phase of the entry is, like the three
    // failure signatures.
    const LogEntry extraction_entry =
        make_log(LogLevel::Info, Phase::FactorExtraction, xor_attempt);
    const auto other_phase = diag::parse_sqrt_timings_log(extraction_entry);
    TEST_ASSERT(other_phase.has_value());
    TEST_ASSERT(other_phase->label == "XOR dependency 7");
    std::cout << "  Square-root timings log parsing: PASS" << std::endl;
}

// ------------------------------------------------------------
// Timings of the sieve stage and of the linear algebra
// ------------------------------------------------------------

[[nodiscard]] std::optional<diag::SieveStageTimings>
parse_sieve_timings(std::string_view message, LogLevel level = LogLevel::Info) {
    return diag::parse_sieve_timings_log(make_log(level, Phase::Sieving, std::string(message)));
}

[[nodiscard]] std::optional<diag::SieveThreadTime>
parse_sieve_thread_time(std::string_view message, LogLevel level = LogLevel::Info) {
    return diag::parse_sieve_thread_time_log(make_log(level, Phase::Sieving, std::string(message)));
}

void test_sieve_timings_log_parsing() {
    using Stage = diag::SieveStageTimings;
    using Thread = diag::SieveThreadTime;
    using Geometry = diag::SieveGeometry;
    // The texts come from src/api/pipeline.cpp, which prints the two lines
    // one after the other at the end of the sieve stage. The seconds have
    // three decimals, and the ladder keeps the adaptive lattice off, so its
    // retries stay zero.
    const std::string stage = "Sieve timings for 1842 special-q: generation=31.407s "
                              "cofactor=5.218s";
    const std::string thread = "Sieve thread-time: basis=7ms lattice_params=12ms init=30ms "
                               "small_primes=9531ms large_primes=18662ms collect=402ms "
                               "retries=0";
    const auto stage_timings = parse_sieve_timings(stage);
    TEST_ASSERT(stage_timings.has_value());
    TEST_ASSERT(*stage_timings == (Stage{1842U, 31.407, 5.218}));
    const auto thread_time = parse_sieve_thread_time(thread);
    TEST_ASSERT(thread_time.has_value());
    TEST_ASSERT(*thread_time == (Thread{7U, 12U, 30U, 9531U, 18662U, 402U, 0U}));
    // A line of the earlier shape ends at retries: the six steps of the two
    // sieves are absent, and it names no geometry.
    TEST_ASSERT(!thread_time->inner_steps_present);
    TEST_ASSERT(thread_time->geometries.empty());
    TEST_ASSERT(thread_time->bucket_entries == 0U);

    // With the adaptive lattice on, the steps of every retry add to the steps
    // of the first pass, and retries counts the retries.
    const auto retried = parse_sieve_thread_time(
        "Sieve thread-time: basis=9ms lattice_params=24ms init=60ms small_primes=19062ms "
        "large_primes=37324ms collect=804ms retries=1");
    TEST_ASSERT(retried.has_value());
    TEST_ASSERT(*retried == (Thread{9U, 24U, 60U, 19062U, 37324U, 804U, 1U}));

    // A stage that recovered a corpus from a checkpoint sieved nothing: every
    // count is zero, and the seconds still carry their three decimals.
    const auto nothing_sieved =
        parse_sieve_timings("Sieve timings for 0 special-q: generation=0.000s cofactor=0.000s");
    TEST_ASSERT(nothing_sieved.has_value());
    TEST_ASSERT(*nothing_sieved == (Stage{0U, 0.0, 0.0}));
    const auto no_thread_time = parse_sieve_thread_time(
        "Sieve thread-time: basis=0ms lattice_params=0ms init=0ms small_primes=0ms "
        "large_primes=0ms collect=0ms retries=0");
    TEST_ASSERT(no_thread_time.has_value());
    TEST_ASSERT(*no_thread_time == (Thread{0U, 0U, 0U, 0U, 0U, 0U, 0U}));

    // A line of the current shape goes on with the six steps of the row sieve
    // and of the bucket sieve, and, when the stage sieved anything, with the
    // geometry of the region and the bucket entries of its special-q. The six
    // are sums over the batch workers like the steps before them, and the
    // three steps of a sieve never add up to more than the time of that
    // sieve.
    const std::string current_head = "Sieve thread-time: basis=7ms lattice_params=12ms init=30ms "
                                     "small_primes=9531ms large_primes=69326ms collect=402ms "
                                     "retries=0 bucket_phase0=0ms bucket_scatter=38271ms "
                                     "bucket_apply=31055ms row_phase0=0ms row_prefill=0ms "
                                     "row_apply=9531ms";
    const std::string geometry = " region_i=2048 region_j=1024 small_primes=614 "
                                 "large_primes=53320 bucket_entries=8123456789";
    const auto split = parse_sieve_thread_time(current_head + geometry);
    TEST_ASSERT(split.has_value());
    TEST_ASSERT(split->inner_steps_present);
    TEST_ASSERT(split->bucket_phase0_ms == 0U);
    TEST_ASSERT(split->bucket_scatter_ms == 38271U);
    TEST_ASSERT(split->bucket_apply_ms == 31055U);
    TEST_ASSERT(split->row_phase0_ms == 0U);
    TEST_ASSERT(split->row_prefill_ms == 0U);
    TEST_ASSERT(split->row_apply_ms == 9531U);
    TEST_ASSERT(split->geometries.size() == 1);
    TEST_ASSERT(split->geometries[0] == (Geometry{2048U, 1024U, 614U, 53320U, 8123456789U}));
    TEST_ASSERT(split->bucket_entries == 8123456789U);
    // The steps before retries read as before.
    TEST_ASSERT(split->basis_ms == 7U && split->lattice_params_ms == 12U);
    TEST_ASSERT(split->init_ms == 30U && split->small_primes_ms == 9531U);
    TEST_ASSERT(split->large_primes_ms == 69326U && split->collect_ms == 402U);
    TEST_ASSERT(split->retries == 0U);

    // A stage whose special-q had more than one geometry names each once, in
    // the order of the line, and the bucket entries split with the geometries;
    // their sum is the total.
    const auto two_geometries =
        parse_sieve_thread_time(current_head + geometry +
                                " region_i=2048 region_j=1024 small_primes=615 "
                                "large_primes=53319 bucket_entries=12");
    TEST_ASSERT(two_geometries.has_value());
    TEST_ASSERT(two_geometries->inner_steps_present);
    TEST_ASSERT(two_geometries->bucket_scatter_ms == 38271U);
    TEST_ASSERT(two_geometries->geometries.size() == 2);
    TEST_ASSERT(two_geometries->geometries[0] ==
                (Geometry{2048U, 1024U, 614U, 53320U, 8123456789U}));
    TEST_ASSERT(two_geometries->geometries[1] == (Geometry{2048U, 1024U, 615U, 53319U, 12U}));
    TEST_ASSERT(two_geometries->bucket_entries == 8123456801U);

    // A stage that sieved nothing writes the six steps as zeros and no
    // geometry after them.
    const auto nothing_sieved_now = parse_sieve_thread_time(
        "Sieve thread-time: basis=0ms lattice_params=0ms init=0ms small_primes=0ms "
        "large_primes=0ms collect=0ms retries=0 bucket_phase0=0ms bucket_scatter=0ms "
        "bucket_apply=0ms row_phase0=0ms row_prefill=0ms row_apply=0ms");
    TEST_ASSERT(nothing_sieved_now.has_value());
    TEST_ASSERT(nothing_sieved_now->inner_steps_present);
    TEST_ASSERT(nothing_sieved_now->bucket_scatter_ms == 0U);
    TEST_ASSERT(nothing_sieved_now->geometries.empty());
    TEST_ASSERT(nothing_sieved_now->bucket_entries == 0U);

    // Leading zeros change nothing, an 18-digit count is still a count, and
    // a time with twelve digits before the point is the widest one read.
    const auto padded = parse_sieve_timings("Sieve timings for 007 special-q: "
                                            "generation=031.407s cofactor=000.500s");
    TEST_ASSERT(padded.has_value());
    TEST_ASSERT(padded->special_q == 7U && padded->generation_s == 31.407);
    TEST_ASSERT(padded->cofactor_s == 0.5);
    const auto widest = parse_sieve_timings("Sieve timings for 999999999999999999 special-q: "
                                            "generation=999999999999.999s cofactor=0.000s");
    TEST_ASSERT(widest.has_value());
    TEST_ASSERT(widest->special_q == 999999999999999999ULL);
    TEST_ASSERT(widest->generation_s == 999999999999.999);

    // A malformed line yields no timings instead of a partial record. For the
    // stage summary: a missing or non-numeric count, a missing time, a unit
    // other than seconds, a time without exactly three decimals, a negative
    // value, a count too wide for the record, a separator other than one
    // space, or text after the last time.
    const std::string prefix = "Sieve timings for ";
    for (const std::string& tail : std::vector<std::string>{
             "special-q: generation=1.000s cofactor=2.000s",
             "x1 special-q: generation=1.000s cofactor=2.000s",
             "12 specialq: generation=1.000s cofactor=2.000s",
             "12 special-q: generation=1.000s",
             "12 special-q: cofactor=2.000s",
             "12 special-q: generation=1.000 cofactor=2.000s",
             "12 special-q: generation=1.000s cofactor=2.000",
             "12 special-q: generation=1.000s cofactor=2.000ms",
             "12 special-q: generation=.5s cofactor=2.000s",
             "12 special-q: generation=1s cofactor=2.000s",
             "12 special-q: generation=1.00s cofactor=2.000s",
             "12 special-q: generation=1.0000s cofactor=2.000s",
             "12 special-q: generation=-1.000s cofactor=2.000s",
             "12 special-q: generation=1,000s cofactor=2.000s",
             "12 special-q: generation=1e+00s cofactor=2.000s",
             "12 special-q: generation=1000000000000.000s cofactor=2.000s",
             "12 special-q: generation=9999999999999999999.000s cofactor=2.000s",
             "12 special-q: generation=1.000s  cofactor=2.000s",
             "12 special-q: generation=1.000scofactor=2.000s",
             "12 special-q: generation=1.000s cofactor=2.000s extra",
             "12 special-q: generation=1.000s cofactor=2.000s ",
             "12 special-q: generation=1.000s cofactor=2.0",
         }) {
        TEST_ASSERT(!parse_sieve_timings(prefix + tail).has_value());
    }
    TEST_ASSERT(!parse_sieve_timings("Sieve timings for 12").has_value());
    TEST_ASSERT(!parse_sieve_timings("Sieve timings for").has_value());
    // For the thread time: a missing field, a missing unit, a negative, empty,
    // or non-numeric value, a count too wide for its type, a separator other
    // than one space, fields out of order, or text after the last field.
    const std::string thread_prefix = "Sieve thread-time: ";
    for (const std::string& tail : std::vector<std::string>{
             "basis=7ms lattice_params=12ms init=30ms small_primes=9531ms "
             "large_primes=18662ms collect=402ms",
             "basis=7ms lattice_params=12ms init=30ms small_primes=9531ms "
             "large_primes=18662ms retries=0",
             "basis=7ms lattice_params=12ms init=30ms small_primes=9531ms collect=402ms "
             "retries=0",
             "basis=7 lattice_params=12ms init=30ms small_primes=9531ms large_primes=18662ms "
             "collect=402ms retries=0",
             "basis=7ms lattice_params=12ms init=30s small_primes=9531ms large_primes=18662ms "
             "collect=402ms retries=0",
             "basis=-7ms lattice_params=12ms init=30ms small_primes=9531ms "
             "large_primes=18662ms collect=402ms retries=0",
             "basis=7ms lattice_params=ms init=30ms small_primes=9531ms large_primes=18662ms "
             "collect=402ms retries=0",
             "basis=7ms lattice_params=12ms init=30ms small_primes=95a1ms "
             "large_primes=18662ms collect=402ms retries=0",
             "basis=7ms lattice_params=12ms init=30ms small_primes=9531ms "
             "large_primes=18662ms collect=99999999999999999999ms retries=0",
             "basis=7ms lattice_params=12ms init=30ms small_primes=9531ms "
             "large_primes=18662ms collect=402ms retries=99999999999999999999",
             "basis=7ms lattice_params=12ms init=30ms small_primes=9531ms "
             "large_primes=18662ms collect=402ms retries=0ms",
             "basis=7ms  lattice_params=12ms init=30ms small_primes=9531ms "
             "large_primes=18662ms collect=402ms retries=0",
             "basis=7mslattice_params=12ms init=30ms small_primes=9531ms large_primes=18662ms "
             "collect=402ms retries=0",
             "basis=7ms init=30ms lattice_params=12ms small_primes=9531ms large_primes=18662ms "
             "collect=402ms retries=0",
             "basis=7ms lattice_params=12ms init=30ms small_primes=9531ms "
             "large_primes=18662ms collect=402ms retries=0 extra",
             "basis=7ms lattice_params=12ms init=30ms small_primes=9531ms "
             "large_primes=18662ms collect=402ms retries=0 ",
             "basis=7ms lattice_params=12ms init=30ms small_primes=9531ms "
             "large_primes=18662ms collect=402ms retr",
             "basis=7ms lattice_params=12ms init=30ms small_primes=9531ms "
             "large_primes=18662ms collect=402ms retries=-1",
         }) {
        TEST_ASSERT(!parse_sieve_thread_time(thread_prefix + tail).has_value());
    }
    TEST_ASSERT(!parse_sieve_thread_time("Sieve thread-time").has_value());
    TEST_ASSERT(!parse_sieve_thread_time("Sieve thread-time: ").has_value());
    // For the six steps and the geometry, after the same seven fields: one of
    // the six missing, the six out of order, a unit other than milliseconds
    // on a step, a step without its unit, a negative, empty, or non-numeric
    // step, a step too wide for its type, a separator other than one space,
    // a geometry without the six steps, one of the five geometry keys missing
    // or out of order, a unit on a count, a negative count or one too wide
    // for its type, a second geometry that stops early, or text after the
    // last field.
    const std::string split_prefix = thread_prefix + "basis=7ms lattice_params=12ms init=30ms "
                                                     "small_primes=9531ms large_primes=69326ms "
                                                     "collect=402ms retries=0";
    const std::string six_steps = " bucket_phase0=0ms bucket_scatter=38271ms "
                                  "bucket_apply=31055ms row_phase0=0ms row_prefill=0ms "
                                  "row_apply=9531ms";
    for (const std::string& tail : std::vector<std::string>{
             " bucket_phase0=0ms bucket_scatter=38271ms bucket_apply=31055ms row_phase0=0ms "
             "row_prefill=0ms",
             " bucket_scatter=38271ms bucket_phase0=0ms bucket_apply=31055ms row_phase0=0ms "
             "row_prefill=0ms row_apply=9531ms",
             " bucket_phase0=0ms bucket_scatter=38271ms bucket_apply=31055ms row_phase0=0ms "
             "row_prefill=0ms row_apply=9531s",
             " bucket_phase0=0 bucket_scatter=38271ms bucket_apply=31055ms row_phase0=0ms "
             "row_prefill=0ms row_apply=9531ms",
             " bucket_phase0=-1ms bucket_scatter=38271ms bucket_apply=31055ms row_phase0=0ms "
             "row_prefill=0ms row_apply=9531ms",
             " bucket_phase0=ms bucket_scatter=38271ms bucket_apply=31055ms row_phase0=0ms "
             "row_prefill=0ms row_apply=9531ms",
             " bucket_phase0=0ms bucket_scatter=38a71ms bucket_apply=31055ms row_phase0=0ms "
             "row_prefill=0ms row_apply=9531ms",
             " bucket_phase0=0ms bucket_scatter=38271ms bucket_apply=31055ms row_phase0=0ms "
             "row_prefill=0ms row_apply=99999999999999999999ms",
             " bucket_phase0=0ms  bucket_scatter=38271ms bucket_apply=31055ms row_phase0=0ms "
             "row_prefill=0ms row_apply=9531ms",
             " bucket_phase0=0msbucket_scatter=38271ms bucket_apply=31055ms row_phase0=0ms "
             "row_prefill=0ms row_apply=9531ms",
             " bucket_phase0=0ms bucket_scatter=38271ms bucket_apply=31055ms row_phase0=0ms "
             "row_prefill=0ms row_apply=9531ms extra",
             " bucket_phase0=0ms bucket_scatter=38271ms bucket_apply=31055ms row_phase0=0ms "
             "row_prefill=0ms row_apply=9531ms ",
             " region_i=2048 region_j=1024 small_primes=614 large_primes=53320 "
             "bucket_entries=8123456789",
             six_steps + " region_i=2048",
             six_steps + " region_i=2048 region_j=1024 small_primes=614 large_primes=53320",
             six_steps + " region_j=1024 region_i=2048 small_primes=614 large_primes=53320 "
                         "bucket_entries=8123456789",
             six_steps + " region_i=2048ms region_j=1024 small_primes=614 large_primes=53320 "
                         "bucket_entries=8123456789",
             six_steps + " region_i=-2048 region_j=1024 small_primes=614 large_primes=53320 "
                         "bucket_entries=8123456789",
             six_steps + " region_i=2048 region_j=1024 small_primes=614 large_primes=53320 "
                         "bucket_entries=9999999999999999999",
             six_steps + " region_i=2048 region_j=1024 small_primes=614 large_primes=53320 "
                         "bucket_entries=8123456789 region_i=2048 region_j=1024 "
                         "small_primes=615",
             six_steps + " region_i=2048 region_j=1024 small_primes=614 large_primes=53320 "
                         "bucket_entries=8123456789 extra",
             six_steps + " region_i=2048 region_j=1024 small_primes=614 large_primes=53320 "
                         "bucket_entries=8123456789 ",
         }) {
        TEST_ASSERT(!parse_sieve_thread_time(split_prefix + tail).has_value());
    }

    // Another text and another level are no summary, and each parser reads
    // its own line only.
    TEST_ASSERT(!parse_sieve_timings("Collecting relations").has_value());
    TEST_ASSERT(!parse_sieve_timings("done: sq=1842 raw=90000 usable=80000").has_value());
    TEST_ASSERT(!parse_sieve_timings(stage, LogLevel::Warn).has_value());
    TEST_ASSERT(!parse_sieve_timings(stage, LogLevel::Error).has_value());
    TEST_ASSERT(!parse_sieve_timings(stage, LogLevel::Debug).has_value());
    TEST_ASSERT(!parse_sieve_thread_time(thread, LogLevel::Warn).has_value());
    TEST_ASSERT(!parse_sieve_thread_time(thread, LogLevel::Error).has_value());
    TEST_ASSERT(!parse_sieve_thread_time(thread, LogLevel::Debug).has_value());
    TEST_ASSERT(!parse_sieve_thread_time(current_head + geometry, LogLevel::Warn).has_value());
    TEST_ASSERT(!parse_sieve_thread_time(stage).has_value());
    TEST_ASSERT(!parse_sieve_timings(thread).has_value());
    // The two summaries are Info entries, so they are no failure of the square
    // root stage, and each reads whatever the phase of the entry is.
    const LogEntry stage_entry = make_log(LogLevel::Info, Phase::FactorExtraction, stage);
    TEST_ASSERT(!diag::classify_sqrt_failure_log(stage_entry, false).any());
    const LogEntry thread_entry = make_log(LogLevel::Info, Phase::SquareRoot, thread);
    TEST_ASSERT(!diag::classify_sqrt_failure_log(thread_entry, false).any());
    TEST_ASSERT(diag::parse_sieve_timings_log(stage_entry)->special_q == 1842U);
    TEST_ASSERT(diag::parse_sieve_thread_time_log(thread_entry)->retries == 0U);
    std::cout << "  Sieve timings log parsing: PASS" << std::endl;
}

[[nodiscard]] std::optional<diag::LinalgTimings>
parse_linalg_timings(std::string_view message, LogLevel level = LogLevel::Info) {
    return diag::parse_linalg_timings_log(
        make_log(level, Phase::LinearAlgebra, std::string(message)));
}

void test_linalg_timings_log_parsing() {
    using Timings = diag::LinalgTimings;
    // The texts come from src/api/pipeline.cpp. A matrix with excess: the
    // build, the trim, SGE, and the dense elimination behind the
    // block_lanczos field ran, and it found the dependencies, so Block
    // Wiedemann stayed at zero.
    const std::string lanczos = "Linear algebra timings: build=1203ms trim=640ms sge=311ms "
                                "block_lanczos=8420ms block_wiedemann=0ms expand=12ms "
                                "rows=96103 cols=76096";
    const auto solved = parse_linalg_timings(lanczos);
    TEST_ASSERT(solved.has_value());
    TEST_ASSERT(*solved == (Timings{1203U, 640U, 311U, 8420U, 0U, 12U, 96103U, 76096U}));
    // A thin SGE-reduced matrix skips the dense elimination, and Block
    // Wiedemann finds the dependencies. A matrix with little excess skips the
    // trim.
    const std::string thin = "Linear algebra timings: build=1500ms trim=0ms sge=280ms "
                             "block_lanczos=0ms block_wiedemann=20500ms expand=9ms "
                             "rows=9000 cols=40000";
    const auto thin_solve = parse_linalg_timings(thin);
    TEST_ASSERT(thin_solve.has_value());
    TEST_ASSERT(*thin_solve == (Timings{1500U, 0U, 280U, 0U, 20500U, 9U, 9000U, 40000U}));
    // The dense elimination ran and found nothing, so Block Wiedemann ran as
    // well.
    const auto both_solvers = parse_linalg_timings(
        "Linear algebra timings: build=88ms trim=0ms sge=15ms block_lanczos=400ms "
        "block_wiedemann=900ms expand=1ms rows=300 cols=200");
    TEST_ASSERT(both_solvers.has_value());
    TEST_ASSERT(*both_solvers == (Timings{88U, 0U, 15U, 400U, 900U, 1U, 300U, 200U}));
    // A fast step rounds down to zero.
    const auto instant =
        parse_linalg_timings("Linear algebra timings: build=0ms trim=0ms sge=0ms block_lanczos=0ms "
                             "block_wiedemann=0ms expand=0ms rows=0 cols=0");
    TEST_ASSERT(instant.has_value());
    TEST_ASSERT(*instant == (Timings{0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U}));
    // An 18-digit count is still a count.
    const auto widest =
        parse_linalg_timings("Linear algebra timings: build=999999999999999999ms trim=0ms sge=0ms "
                             "block_lanczos=0ms block_wiedemann=0ms expand=0ms rows=1 cols=1");
    TEST_ASSERT(widest.has_value());
    TEST_ASSERT(widest->build_ms == 999999999999999999ULL);

    // A malformed line yields no timings instead of a partial record: a
    // missing time, a missing unit, a negative, empty, or non-numeric value, a
    // count too wide for its type, a separator other than one space, fields
    // out of order, text after the last field, or a truncated line.
    const std::string prefix = "Linear algebra timings: ";
    for (const std::string& tail : std::vector<std::string>{
             "trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms expand=12ms "
             "rows=96103 cols=76096",
             "build=1203ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms expand=12ms "
             "rows=96103 cols=76096",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "rows=96103 cols=76096",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms block_lanczos=0ms rows=96103 cols=76096",
             "build=1203 trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=96103 cols=76096",
             "build=1203ms trim=640ms sge=311 block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=96103 cols=76096",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12s rows=96103 cols=76096",
             "build=-1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=96103 cols=76096",
             "build=1203ms trim=ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=96103 cols=76096",
             "build=1203ms trim=640ms sge=3a1ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=96103 cols=76096",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=99999999999999999999ms rows=96103 cols=76096",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms  "
             "expand=12ms rows=96103 cols=76096",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12msrows=96103 cols=76096",
             "build=1203ms sge=311ms trim=640ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=96103 cols=76096",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=96103 cols=76096 extra",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=96103 cols=76096 ",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=96103 col",
         }) {
        TEST_ASSERT(!parse_linalg_timings(prefix + tail).has_value());
    }
    // The dimensions of the SGE-reduced matrix belong to the line: none, one,
    // or a malformed one makes it malformed.
    for (const std::string& tail : std::vector<std::string>{
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=96103",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms cols=76096",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms cols=76096 rows=96103",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows= cols=76096",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=96103 cols=",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=-1 cols=76096",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=96103 cols=76096ms",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=96103ms cols=76096",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=96103  cols=76096",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=96103cols=76096",
             "build=1203ms trim=640ms sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
             "expand=12ms rows=99999999999999999999 cols=76096",
         }) {
        TEST_ASSERT(!parse_linalg_timings(prefix + tail).has_value());
    }
    TEST_ASSERT(!parse_linalg_timings("Linear algebra timings").has_value());
    // Another text and another level are no summary: the line of the matrix
    // dimensions, the summary of the dependency count, a failure log of the
    // square root stage, and a summary of another stage.
    TEST_ASSERT(!parse_linalg_timings("matrix: 96103x76096 excess=20007").has_value());
    TEST_ASSERT(!parse_linalg_timings("deps=64 time=10.586000s").has_value());
    const auto sge_line = parse_linalg_timings("SGE: 99103x75096 -> 96103x76096 (reduce=1.8%)");
    TEST_ASSERT(!sge_line.has_value());
    TEST_ASSERT(!parse_linalg_timings("Sieve thread-time: basis=0ms lattice_params=0ms "
                                      "init=0ms small_primes=0ms large_primes=0ms "
                                      "collect=0ms retries=0")
                     .has_value());
    TEST_ASSERT(!parse_linalg_timings(lanczos, LogLevel::Warn).has_value());
    TEST_ASSERT(!parse_linalg_timings(lanczos, LogLevel::Error).has_value());
    TEST_ASSERT(!parse_linalg_timings(lanczos, LogLevel::Debug).has_value());
    const LogEntry trivial_entry =
        make_log(LogLevel::Warn, Phase::SquareRoot, gcd_trivial_log("dependency 3/5"));
    TEST_ASSERT(!diag::parse_linalg_timings_log(trivial_entry).has_value());
    // The summary is an Info entry, so it is no failure of the square root
    // stage, and it reads whatever the phase of the entry is.
    const LogEntry solve_entry = make_log(LogLevel::Info, Phase::SquareRoot, lanczos);
    TEST_ASSERT(!diag::classify_sqrt_failure_log(solve_entry, false).any());
    const auto other_phase = diag::parse_linalg_timings_log(solve_entry);
    TEST_ASSERT(other_phase.has_value());
    TEST_ASSERT(other_phase->sge_rows == 96103U && other_phase->sge_cols == 76096U);
    std::cout << "  Linear algebra timings log parsing: PASS" << std::endl;
}

[[nodiscard]] std::optional<diag::CofactorTimings>
parse_cofactor_timings(std::string_view message, LogLevel level = LogLevel::Info) {
    return diag::parse_cofactor_timings_log(make_log(level, Phase::Sieving, std::string(message)));
}

void test_cofactor_timings_log_parsing() {
    using Timings = diag::CofactorTimings;
    // The text comes from src/api/pipeline.cpp, which prints the line after
    // the two summaries of the sieve stage. The seven times are the steps of
    // the candidate workers added together. The rejection counts and the
    // accepted count add up to the candidates, because a candidate of the
    // lattice sieve always has a valid (a, b) pair and a matching special-Q
    // root. fb_algebraic is the sieve prefix of the algebraic factor base,
    // and lp_bound is the large-prime bound, here above 32 bits. The last
    // thirteen fields are the steps of the uint64 classification: seven times,
    // then the calls, the failures, and the forward iterations of SQUFOF,
    // the failures of the two rho stages, and the calls of ECM.
    const std::string cofactor =
        "Cofactor timings for 239252 candidates: rational_norm=912ms "
        "rational_division=14803ms rational_classify=6120ms algebraic_norm=2401ms "
        "algebraic_division=3180ms algebraic_classify=980ms build=154ms "
        "rejects=gcd:0,special_q:412,rational_fast:180233,rational_classify:52210,"
        "algebraic:4871 accepted=1526 fb_rational=6014 fb_algebraic=9042 "
        "lp_bound=4294967296 classify_prime_ms=811ms classify_power_ms=1203ms "
        "classify_trial_ms=97ms classify_squfof_ms=5102ms squfof_calls=96210 "
        "squfof_fail=90114 squfof_iters=4956270 classify_brent_ms=0ms brent_fail=0 "
        "classify_rho_ms=1804ms rho_fail=12 classify_ecm_ms=3ms ecm_calls=12";
    const auto timings = parse_cofactor_timings(cofactor);
    TEST_ASSERT(timings.has_value());
    TEST_ASSERT(timings->rational_norm_ms == 912U && timings->rational_division_ms == 14803U);
    TEST_ASSERT(timings->rational_classify_ms == 6120U && timings->algebraic_norm_ms == 2401U);
    TEST_ASSERT(timings->algebraic_division_ms == 3180U && timings->build_ms == 154U);
    TEST_ASSERT(timings->algebraic_classify_ms == 980U && timings->total == 239252U);
    TEST_ASSERT(timings->gcd_rejects == 0U && timings->special_q_rejects == 412U);
    TEST_ASSERT(timings->rational_fast_rejects == 180233U && timings->accepted == 1526U);
    TEST_ASSERT(timings->rational_classify_rejects == 52210U);
    TEST_ASSERT(timings->algebraic_rejects == 4871U && timings->fb_rational == 6014U);
    TEST_ASSERT(timings->fb_algebraic == 9042U && timings->lp_bound == 4294967296ULL);
    TEST_ASSERT(timings->classify_prime_ms == 811U && timings->classify_power_ms == 1203U);
    TEST_ASSERT(timings->classify_trial_ms == 97U && timings->classify_squfof_ms == 5102U);
    TEST_ASSERT(timings->squfof_calls == 96210U && timings->squfof_fail == 90114U);
    TEST_ASSERT(timings->squfof_iters == 4956270U && timings->classify_brent_ms == 0U);
    TEST_ASSERT(timings->brent_fail == 0U && timings->classify_rho_ms == 1804U);
    TEST_ASSERT(timings->rho_fail == 12U && timings->classify_ecm_ms == 3U);
    TEST_ASSERT(timings->ecm_calls == 12U);
    uint64_t rejected = timings->gcd_rejects + timings->special_q_rejects;
    rejected += timings->rational_fast_rejects + timings->rational_classify_rejects;
    rejected += timings->algebraic_rejects;
    TEST_ASSERT(rejected + timings->accepted == timings->total);

    // The classification fields of a well-formed line.
    const std::string steps =
        " classify_prime_ms=17ms classify_power_ms=18ms classify_trial_ms=19ms "
        "classify_squfof_ms=20ms squfof_calls=21 squfof_fail=22 squfof_iters=23 "
        "classify_brent_ms=24ms brent_fail=25 classify_rho_ms=26ms rho_fail=27 "
        "classify_ecm_ms=28ms ecm_calls=29";

    // A stage that recovered a corpus from a checkpoint cofactorized nothing:
    // every count is zero.
    const auto nothing =
        parse_cofactor_timings("Cofactor timings for 0 candidates: rational_norm=0ms "
                               "rational_division=0ms rational_classify=0ms algebraic_norm=0ms "
                               "algebraic_division=0ms algebraic_classify=0ms build=0ms "
                               "rejects=gcd:0,special_q:0,rational_fast:0,rational_classify:0,"
                               "algebraic:0 accepted=0 fb_rational=0 fb_algebraic=0 lp_bound=0 "
                               "classify_prime_ms=0ms classify_power_ms=0ms "
                               "classify_trial_ms=0ms classify_squfof_ms=0ms squfof_calls=0 "
                               "squfof_fail=0 squfof_iters=0 classify_brent_ms=0ms "
                               "brent_fail=0 classify_rho_ms=0ms rho_fail=0 "
                               "classify_ecm_ms=0ms ecm_calls=0");
    TEST_ASSERT(nothing.has_value());
    TEST_ASSERT(*nothing == Timings{});

    // Leading zeros change nothing, and an 18-digit count is the widest one
    // read.
    const auto padded = parse_cofactor_timings(
        "Cofactor timings for 007 candidates: rational_norm=001ms rational_division=2ms "
        "rational_classify=3ms algebraic_norm=4ms algebraic_division=5ms "
        "algebraic_classify=6ms build=7ms rejects=gcd:8,special_q:9,rational_fast:10,"
        "rational_classify:11,algebraic:12 accepted=13 fb_rational=14 fb_algebraic=15 "
        "lp_bound=999999999999999999 classify_prime_ms=001ms classify_power_ms=2ms "
        "classify_trial_ms=3ms classify_squfof_ms=4ms squfof_calls=005 squfof_fail=06 "
        "squfof_iters=999999999999999999 classify_brent_ms=7ms brent_fail=8 "
        "classify_rho_ms=9ms rho_fail=10 classify_ecm_ms=11ms ecm_calls=12");
    TEST_ASSERT(padded.has_value());
    TEST_ASSERT(padded->total == 7U && padded->rational_norm_ms == 1U);
    TEST_ASSERT(padded->accepted == 13U && padded->lp_bound == 999999999999999999ULL);
    TEST_ASSERT(padded->classify_prime_ms == 1U && padded->squfof_calls == 5U);
    TEST_ASSERT(padded->squfof_fail == 6U && padded->squfof_iters == 999999999999999999ULL);
    TEST_ASSERT(padded->rho_fail == 10U && padded->ecm_calls == 12U);

    // A malformed line yields no timings instead of a partial record: a
    // missing or non-numeric candidate count, a missing field, a missing or
    // another unit, a negative, empty, or non-numeric value, a count too wide
    // for its type, a separator other than one space, another separator
    // inside the rejections, fields out of order, text after the last field,
    // or a truncated line. The variants that keep a well-formed lp_bound
    // field get the classification fields too, so that each one fails at its
    // own malformation; the ones that change the end of the line fail there.
    const std::string prefix = "Cofactor timings for ";
    for (const std::string& tail : std::vector<std::string>{
             "candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "x1 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidate: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1ms rational_classify=3ms algebraic_norm=4ms "
             "algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_division=2ms rational_norm=1ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1 rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1s rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=-1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3a5ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7 "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd=8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8 special_q:9 rational_fast:10 rational_classify:11 algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special-q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,algebraic:12 accepted=13 "
             "fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12ms "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_algebraic=15 fb_rational=14 lp_bound=16",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "accepted=13 rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,"
             "algebraic:12 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16 extra",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16 ",
             "12 candidates: rational_norm=1ms  rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1msrational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bou",
             "12 candidates: rational_norm=1ms rational_division=2ms rational_classify=3ms "
             "algebraic_norm=4ms algebraic_division=5ms algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=9999999999999999999",
             "12 candidates: rational_norm=9999999999999999999ms rational_division=2ms "
             "rational_classify=3ms algebraic_norm=4ms algebraic_division=5ms "
             "algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
             "9999999999999999999 candidates: rational_norm=1ms rational_division=2ms "
             "rational_classify=3ms algebraic_norm=4ms algebraic_division=5ms "
             "algebraic_classify=6ms build=7ms "
             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11,algebraic:12 "
             "accepted=13 fb_rational=14 fb_algebraic=15 lp_bound=16",
         }) {
        TEST_ASSERT(!parse_cofactor_timings(prefix + tail + steps).has_value());
    }
    TEST_ASSERT(!parse_cofactor_timings("Cofactor timings for").has_value());
    TEST_ASSERT(!parse_cofactor_timings("Cofactor timings for ").has_value());
    TEST_ASSERT(!parse_cofactor_timings("Cofactor timings").has_value());

    // A line that ends at lp_bound lacks the classification fields, and the
    // fields follow the same rule among themselves: a missing field, a time
    // without its unit, a unit on a count, a negative, a separator other than
    // one space, another order, a count too wide for its type, text after
    // ecm_calls, and a truncated last field each yield no timings. The
    // unchanged line parses, so each failure comes from the one change.
    const std::string line = prefix + "12 candidates: rational_norm=1ms rational_division=2ms " +
                             "rational_classify=3ms algebraic_norm=4ms algebraic_division=5ms " +
                             "algebraic_classify=6ms build=7ms " +
                             "rejects=gcd:8,special_q:9,rational_fast:10,rational_classify:11," +
                             "algebraic:12 accepted=13 fb_rational=14 fb_algebraic=15 " +
                             "lp_bound=16";
    const auto changed = [&](std::string_view from, std::string_view to) {
        std::string text = line + steps;
        const size_t at = text.find(from);
        TEST_ASSERT(at != std::string::npos);
        text.replace(at, from.size(), to);
        return text;
    };
    const auto whole = parse_cofactor_timings(line + steps);
    TEST_ASSERT(whole.has_value() && whole->lp_bound == 16U);
    TEST_ASSERT(whole->classify_prime_ms == 17U && whole->classify_power_ms == 18U);
    TEST_ASSERT(whole->classify_trial_ms == 19U && whole->classify_squfof_ms == 20U);
    TEST_ASSERT(whole->squfof_calls == 21U && whole->squfof_fail == 22U);
    TEST_ASSERT(whole->squfof_iters == 23U && whole->classify_brent_ms == 24U);
    TEST_ASSERT(whole->brent_fail == 25U && whole->classify_rho_ms == 26U);
    TEST_ASSERT(whole->rho_fail == 27U && whole->classify_ecm_ms == 28U);
    TEST_ASSERT(whole->ecm_calls == 29U);
    TEST_ASSERT(!parse_cofactor_timings(line).has_value());
    for (const std::string& malformed : std::vector<std::string>{
             changed(" classify_power_ms=18ms", ""),
             changed(" squfof_iters=23", ""),
             changed(" ecm_calls=29", ""),
             changed("classify_prime_ms=17ms", "classify_prime_ms=17"),
             changed("classify_ecm_ms=28ms", "classify_ecm_ms=28"),
             changed("classify_prime_ms=17ms", "classify_prime_ms=17s"),
             changed("squfof_calls=21", "squfof_calls=21ms"),
             changed("rho_fail=27", "rho_fail=-27"),
             changed("squfof_fail=22", "squfof_fail="),
             changed("squfof_iters=23", "squfof_iters=2a3"),
             changed("classify_prime_ms=17ms classify_power_ms=18ms",
                     "classify_prime_ms=17ms,classify_power_ms=18ms"),
             changed("classify_prime_ms=17ms classify_power_ms=18ms",
                     "classify_prime_ms=17ms  classify_power_ms=18ms"),
             changed("classify_prime_ms=17ms classify_power_ms=18ms",
                     "classify_power_ms=18ms classify_prime_ms=17ms"),
             changed("squfof_calls=21 squfof_fail=22", "squfof_fail=22 squfof_calls=21"),
             changed("classify_brent_ms=24ms brent_fail=25",
                     "brent_fail=25 classify_brent_ms=24ms"),
             changed("classify_rho_ms=26ms rho_fail=27", "rho_fail=27 classify_rho_ms=26ms"),
             changed("classify_ecm_ms=28ms ecm_calls=29", "ecm_calls=29 classify_ecm_ms=28ms"),
             changed("squfof_iters=23", "squfof_iters=9999999999999999999"),
             changed("ecm_calls=29", "ecm_calls=9999999999999999999"),
             changed("classify_ecm_ms=28ms", "classify_ecm_ms=9999999999999999999ms"),
             line + steps + " extra",
             line + steps + " ",
             line + steps.substr(0, steps.size() - 2),
         }) {
        TEST_ASSERT(!parse_cofactor_timings(malformed).has_value());
    }

    // Another text and another level are no summary, and each parser reads
    // its own line only.
    TEST_ASSERT(!parse_cofactor_timings("Collecting relations").has_value());
    TEST_ASSERT(!parse_cofactor_timings("done: sq=1842 raw=90000 usable=80000").has_value());
    TEST_ASSERT(!parse_cofactor_timings(cofactor, LogLevel::Warn).has_value());
    TEST_ASSERT(!parse_cofactor_timings(cofactor, LogLevel::Error).has_value());
    TEST_ASSERT(!parse_cofactor_timings(cofactor, LogLevel::Debug).has_value());
    TEST_ASSERT(!parse_cofactor_timings("Sieve timings for 1842 special-q: generation=31.407s "
                                        "cofactor=5.218s")
                     .has_value());
    TEST_ASSERT(!parse_cofactor_timings("Sieve thread-time: basis=7ms lattice_params=12ms "
                                        "init=30ms small_primes=9531ms large_primes=18662ms "
                                        "collect=402ms retries=0")
                     .has_value());
    TEST_ASSERT(!parse_cofactor_timings("Linear algebra timings: build=1203ms trim=640ms "
                                        "sge=311ms block_lanczos=8420ms block_wiedemann=0ms "
                                        "expand=12ms rows=96103 cols=76096")
                     .has_value());
    TEST_ASSERT(!parse_sieve_timings(cofactor).has_value());
    TEST_ASSERT(!parse_sieve_thread_time(cofactor).has_value());
    TEST_ASSERT(!parse_linalg_timings(cofactor).has_value());
    // The summary is an Info entry, so it is no failure of the square root
    // stage, and it reads whatever the phase of the entry is.
    const LogEntry cofactor_entry = make_log(LogLevel::Info, Phase::FactorExtraction, cofactor);
    TEST_ASSERT(!diag::classify_sqrt_failure_log(cofactor_entry, false).any());
    TEST_ASSERT(diag::parse_cofactor_timings_log(cofactor_entry)->accepted == 1526U);
    std::cout << "  Cofactor timings log parsing: PASS" << std::endl;
}

// ------------------------------------------------------------
// Attempts of the factor extraction
// ------------------------------------------------------------

[[nodiscard]] std::string single_dependency(int index) {
    return "Trying dependency " + std::to_string(index) + "/5";
}

[[nodiscard]] std::string xor_dependency(int number) {
    return "Trying XOR dependency " + std::to_string(number);
}

// The label of the single dependency `index`, as the pipeline names it.
[[nodiscard]] std::string dependency_label(int index) {
    return "dependency " + std::to_string(index) + "/5";
}

void test_attempt_tracker() {
    using Tracker = diag::SqrtAttemptTracker;

    // A silent failure, then a success.
    {
        Tracker tracker;
        tracker.observe_progress("Starting factor extraction");
        tracker.observe_progress(single_dependency(1));
        tracker.observe_progress(single_dependency(2));
        tracker.observe_progress("Factorization succeeded");
        tracker.finish(true);
        TEST_ASSERT(tracker.unlogged_failures() == 1);
        TEST_ASSERT(tracker.single_dependencies_tried() == 2);
        TEST_ASSERT(!tracker.pairwise_xor_attempted());
        TEST_ASSERT(tracker.pairwise_xor_dependencies_tried() == 0);
    }
    // Four dependencies in a row whose square roots succeed but whose GCDs
    // are trivial, then a success on the fifth dependency. Each of the four
    // leaves the Warn of the pipeline, so the evidence counts them under
    // gcd_trivial and none as an unlogged failure.
    {
        Tracker tracker;
        size_t gcd_trivial = 0;
        for (int index = 1; index <= 4; ++index) {
            tracker.observe_progress(single_dependency(index));
            const auto match = classify_warn(gcd_trivial_log(dependency_label(index)));
            if (match.any()) {
                tracker.note_failure_log();
            }
            if (match.has(diag::SqrtFailureCategory::GcdTrivial)) {
                ++gcd_trivial;
            }
        }
        tracker.observe_progress(single_dependency(5));
        tracker.finish(true);
        TEST_ASSERT(tracker.unlogged_failures() == 0);
        TEST_ASSERT(gcd_trivial == 4);
        TEST_ASSERT(tracker.single_dependencies_tried() == 5);
        TEST_ASSERT(!tracker.pairwise_xor_attempted());
    }
    // Four logged failures, then a success on the fifth dependency.
    {
        Tracker tracker;
        for (int index = 1; index <= 4; ++index) {
            tracker.observe_progress(single_dependency(index));
            tracker.note_failure_log();
        }
        tracker.observe_progress(single_dependency(5));
        tracker.finish(true);
        TEST_ASSERT(tracker.unlogged_failures() == 0);
        TEST_ASSERT(tracker.single_dependencies_tried() == 5);
        TEST_ASSERT(!tracker.pairwise_xor_attempted());
    }
    // Dependencies 1 and 3 fail silently, 2 and 4 log, and 5 succeeds.
    {
        Tracker tracker;
        tracker.observe_progress(single_dependency(1));
        tracker.observe_progress(single_dependency(2));
        tracker.note_failure_log();
        tracker.observe_progress(single_dependency(3));
        tracker.observe_progress(single_dependency(4));
        tracker.note_failure_log();
        tracker.observe_progress(single_dependency(5));
        tracker.finish(true);
        TEST_ASSERT(tracker.unlogged_failures() == 2);
    }
    // Every single dependency fails, the XOR fallback runs and fails, and the
    // run ends without factors. Dependency 1, dependency 3, and pair 5 are
    // silent.
    {
        Tracker tracker;
        tracker.observe_progress(single_dependency(1));
        tracker.observe_progress(single_dependency(2));
        tracker.note_failure_log();
        tracker.observe_progress(single_dependency(3));
        tracker.observe_progress("Trying XOR combinations");
        tracker.observe_progress(xor_dependency(4));
        tracker.note_failure_log();
        tracker.observe_progress(xor_dependency(5));
        tracker.observe_progress(xor_dependency(6));
        tracker.note_failure_log();
        tracker.observe_progress("No non-trivial factor found");
        tracker.finish(false);
        TEST_ASSERT(tracker.unlogged_failures() == 3);
        TEST_ASSERT(tracker.single_dependencies_tried() == 3);
        TEST_ASSERT(tracker.pairwise_xor_attempted());
        TEST_ASSERT(tracker.pairwise_xor_dependencies_tried() == 3);
    }
    // The same run, but the seventh pair succeeds. Pair 6 is silent too.
    {
        Tracker tracker;
        tracker.observe_progress(single_dependency(1));
        tracker.observe_progress(single_dependency(2));
        tracker.note_failure_log();
        tracker.observe_progress(single_dependency(3));
        tracker.observe_progress("Trying XOR combinations");
        tracker.observe_progress(xor_dependency(4));
        tracker.note_failure_log();
        tracker.observe_progress(xor_dependency(5));
        tracker.observe_progress(xor_dependency(6));
        tracker.observe_progress(xor_dependency(7));
        tracker.observe_progress("Factorization succeeded");
        tracker.finish(true);
        TEST_ASSERT(tracker.unlogged_failures() == 4);
        TEST_ASSERT(tracker.pairwise_xor_dependencies_tried() == 4);
    }
    // One dependency fails silently, and fewer than two dependencies exist,
    // so the fallback never starts.
    {
        Tracker tracker;
        tracker.observe_progress(single_dependency(1));
        tracker.observe_progress("No non-trivial factor found");
        tracker.finish(false);
        TEST_ASSERT(tracker.unlogged_failures() == 1);
        TEST_ASSERT(tracker.single_dependencies_tried() == 1);
        TEST_ASSERT(!tracker.pairwise_xor_attempted());
    }
    // Unrelated progress messages change nothing, and a run that throws
    // leaves its open attempt unresolved.
    {
        Tracker tracker;
        tracker.observe_progress("SGE preprocessing");
        tracker.observe_progress("Trying SIQS for 30-digit N");
        tracker.finish(false);
        TEST_ASSERT(tracker.unlogged_failures() == 0);
        TEST_ASSERT(tracker.single_dependencies_tried() == 0);
    }
    {
        Tracker tracker;
        tracker.observe_progress(single_dependency(1));
        TEST_ASSERT(tracker.unlogged_failures() == 0);
    }
    std::cout << "  Attempt tracking: PASS" << std::endl;
}

// ------------------------------------------------------------
// Comparison of two polynomial selections, and message samples
// ------------------------------------------------------------

void test_selection_comparison() {
    using Match = diag::PolynomialMatch;
    diag::PolynomialSelection probe;
    probe.m = "123456789";
    probe.degree = size_t{3};
    diag::PolynomialSelection run_selection = probe;
    TEST_ASSERT(diag::compare_selections(probe, run_selection) == Match::Same);

    // A run that threw publishes no degree; the root alone confirms.
    run_selection.degree.reset();
    TEST_ASSERT(diag::compare_selections(probe, run_selection) == Match::Same);

    // Another degree or another root.
    run_selection.degree = size_t{4};
    TEST_ASSERT(diag::compare_selections(probe, run_selection) == Match::Different);
    run_selection = probe;
    run_selection.m = "987654321";
    TEST_ASSERT(diag::compare_selections(probe, run_selection) == Match::Different);

    // run() logged no polynomial, and the probe itself failed.
    run_selection.m.reset();
    TEST_ASSERT(diag::compare_selections(probe, run_selection) == Match::Unconfirmed);
    probe.m.reset();
    TEST_ASSERT(diag::compare_selections(probe, run_selection) == Match::Different);
    std::cout << "  Selection comparison: PASS" << std::endl;
}

void test_truncate_utf8() {
    TEST_ASSERT(diag::truncate_utf8("abcde", 3) == "abc");
    TEST_ASSERT(diag::truncate_utf8("abcde", 5) == "abcde");
    TEST_ASSERT(diag::truncate_utf8("abcde", 9) == "abcde");
    TEST_ASSERT(diag::truncate_utf8("", 3).empty());
    // "a", the two-byte character U+00E9, and "b". A cut inside the
    // character backs off to the last whole one.
    const std::string text = std::string("a") + "\xC3\xA9" + "b";
    TEST_ASSERT(diag::truncate_utf8(text, 1) == "a");
    TEST_ASSERT(diag::truncate_utf8(text, 2) == "a");
    TEST_ASSERT(diag::truncate_utf8(text, 3) == "a\xC3\xA9");
    TEST_ASSERT(diag::truncate_utf8(text, 4) == text);
    std::cout << "  UTF-8 sample cut: PASS" << std::endl;
}

void test_heartbeat_line() {
    TEST_ASSERT(diag::heartbeat_line(60, "matrix", 0.09, "matrix build") ==
                "GNFS_E2E_HEARTBEAT elapsed=60 phase=matrix progress=9% last_log=matrix build");
    // The percent covers both ends of the range.
    const std::string first = diag::heartbeat_line(0, "polynomial_selection", 0.0, "m=");
    TEST_ASSERT(first.starts_with("GNFS_E2E_HEARTBEAT elapsed=0 phase=polynomial_selection "));
    TEST_ASSERT(first.ends_with("phase=polynomial_selection progress=0% last_log=m="));
    const std::string last = diag::heartbeat_line(180, "square_root", 1.0, "done");
    TEST_ASSERT(last.starts_with("GNFS_E2E_HEARTBEAT elapsed=180 "));
    TEST_ASSERT(last.ends_with("phase=square_root progress=100% last_log=done"));
    // The -1.0 of an event that estimated nothing, a value out of range, and
    // NaN all print "-", and so do an empty stage and an empty log summary.
    for (const double progress : {-1.0, 1.5, std::numeric_limits<double>::quiet_NaN()}) {
        const std::string line = diag::heartbeat_line(120, "linear_algebra", progress, "");
        TEST_ASSERT(line.ends_with("phase=linear_algebra progress=- last_log=-"));
        TEST_ASSERT(line.starts_with("GNFS_E2E_HEARTBEAT elapsed=120 "));
    }
    const std::string bare = diag::heartbeat_line(120, "", -1.0, "");
    TEST_ASSERT(bare == "GNFS_E2E_HEARTBEAT elapsed=120 phase=- progress=- last_log=-");
    std::cout << "  Heartbeat line: PASS" << std::endl;
}

void test_heartbeat_log_summary() {
    // A CRLF pair, a lone LF, a lone CR, and a tab each become one space, so
    // the heartbeat stays on one line.
    TEST_ASSERT(diag::heartbeat_log_summary("a\r\nb\tc", 160) == "a b c");
    TEST_ASSERT(diag::heartbeat_log_summary("a\nb\rc", 160) == "a b c");
    TEST_ASSERT(diag::heartbeat_log_summary("", 160).empty());
    // The cut ends at a character boundary, like the sample cut. A cut inside
    // the two-byte character backs off to the last whole one.
    const std::string text = std::string("a") + "\xC3\xA9" + "bcdef";
    TEST_ASSERT(diag::heartbeat_log_summary(text, 4) == text.substr(0, 4));
    TEST_ASSERT(diag::heartbeat_log_summary(text, 3) == text.substr(0, 3));
    TEST_ASSERT(diag::heartbeat_log_summary(text, 2) == text.substr(0, 1));
    TEST_ASSERT(diag::heartbeat_log_summary(text, 160) == text);
    TEST_ASSERT(diag::heartbeat_log_summary(std::string(200, 'x'), 160) == std::string(160, 'x'));
    std::cout << "  Heartbeat log summary: PASS" << std::endl;
}

// Waits until the heartbeat printed `count` lines. A heartbeat that prints
// nothing makes the caller fail its assertion instead of hanging.
void wait_for_heartbeat_lines(const diag::LadderHeartbeat& heartbeat, unsigned long long count) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (heartbeat.lines_printed() < count && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void test_heartbeat_thread() {
    // The state that the line carries after "elapsed=<seconds>", before the
    // first event and after the event of the run.
    constexpr std::string_view kBeforeEvent =
        " phase=sieve_collect progress=50% last_log=round 1: usable=9/10";
    constexpr std::string_view kDuringEvent =
        " phase=linear_algebra progress=- last_log=round 1: usable=9/10";

    // One line every 5 milliseconds, printed on stderr from the state that
    // the callbacks stored. The capture reads stderr back once the thread
    // stopped.
    diag::LadderHeartbeat heartbeat(std::chrono::milliseconds(5));
    std::string text;
    {
        ScopedStderrCapture capture;
        heartbeat.observe_progress("sieve_collect", 0.5);
        heartbeat.observe_log("round 1: usable=9/10");
        heartbeat.start();
        wait_for_heartbeat_lines(heartbeat, 1);
        // An event during the run reaches the later lines. The count is read
        // after the event. Only the line that was in flight at that moment can
        // still carry the old state, so two more lines guarantee the new one.
        heartbeat.observe_progress("linear_algebra", -1.0);
        const unsigned long long counted = heartbeat.lines_printed();
        wait_for_heartbeat_lines(heartbeat, counted + 2);
        heartbeat.stop();
        text = capture.finish();
    }
    // stop() joined the thread, so the count is final and counts the lines.
    const unsigned long long lines = heartbeat.lines_printed();
    const auto newlines =
        static_cast<unsigned long long>(std::count(text.begin(), text.end(), '\n'));
    TEST_ASSERT(lines >= 3);
    TEST_ASSERT(newlines == lines);
    // Every line is complete. The first one carries the state from before
    // start(), and the last one the event from during the run.
    std::string_view remaining(text);
    std::string_view last_state;
    for (unsigned long long index = 0; index < lines; ++index) {
        const size_t end = remaining.find('\n');
        TEST_ASSERT(end != std::string_view::npos);
        const std::string_view line = remaining.substr(0, end);
        const size_t state = line.find(" phase=");
        TEST_ASSERT(line.starts_with("GNFS_E2E_HEARTBEAT elapsed="));
        TEST_ASSERT(state != std::string_view::npos);
        last_state = line.substr(state);
        TEST_ASSERT(last_state == kBeforeEvent || last_state == kDuringEvent);
        if (index == 0) {
            TEST_ASSERT(last_state == kBeforeEvent);
        }
        remaining = remaining.substr(end + 1);
    }
    TEST_ASSERT(remaining.empty());
    TEST_ASSERT(last_state == kDuringEvent);

    // A stop wakes the thread at once and joins it. The interval here
    // outlasts the CTest timeout, so a stop that waited for the next line
    // would fail the test. A second stop, and the destructor of a started
    // heartbeat, behave the same way.
    diag::LadderHeartbeat patient(diag::kLadderHeartbeatInterval);
    patient.start();
    patient.stop();
    patient.stop();
    TEST_ASSERT(patient.lines_printed() == 0);
    {
        diag::LadderHeartbeat scoped(diag::kLadderHeartbeatInterval);
        scoped.start();
    }
    // A heartbeat that never started stops as well.
    diag::LadderHeartbeat idle(diag::kLadderHeartbeatInterval);
    idle.stop();
    std::cout << "  Heartbeat thread: PASS" << std::endl;
}

} // namespace

int main() {
    int failed = 0;

    std::cout << "=== Ladder Diagnostics Tests ===" << std::endl;

    failed += !gnfs::test::run_case(test_sqrt_failure_category_names);
    failed += !gnfs::test::run_case(test_f2_classification_examples);
    failed += !gnfs::test::run_case(test_f2_classification_matches_references);
    failed += !gnfs::test::run_case(test_sqrt_failure_log_classification);
    failed += !gnfs::test::run_case(test_sqrt_timings_log_parsing);
    failed += !gnfs::test::run_case(test_sieve_timings_log_parsing);
    failed += !gnfs::test::run_case(test_linalg_timings_log_parsing);
    failed += !gnfs::test::run_case(test_cofactor_timings_log_parsing);
    failed += !gnfs::test::run_case(test_attempt_tracker);
    failed += !gnfs::test::run_case(test_selection_comparison);
    failed += !gnfs::test::run_case(test_truncate_utf8);
    failed += !gnfs::test::run_case(test_heartbeat_line);
    failed += !gnfs::test::run_case(test_heartbeat_log_summary);
    failed += !gnfs::test::run_case(test_heartbeat_thread);

    if (failed != 0) {
        std::cout << failed << " test case(s) failed" << std::endl;
        return 1;
    }

    std::cout << std::endl << "=== All Ladder Diagnostics Tests PASSED ===" << std::endl;
    return 0;
}
