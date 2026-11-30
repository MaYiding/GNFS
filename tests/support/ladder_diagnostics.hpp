#pragma once

// Pure helpers behind the diagnostics that tests/test_gnfs_e2e_ladder.cpp
// writes into its record: the classification of the selected polynomial over
// F2, the classification of the square-root failure logs, the tracking of the
// attempts that fail without a log, the step timings of every square-root
// attempt, the timings of the sieve stage, of its cofactorization, and of the
// linear algebra phase, the comparison of two polynomial selections, the UTF-8
// cut of a message sample, and the heartbeat line that the ladder prints on
// stderr. The ladder binary runs only nightly and asserts nothing about them,
// so tests/test_ladder_diagnostics.cpp checks them on every pull request.

#include <gnfs/api/progress.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gnfs::tests::support {

// ============================================================
// Polynomials over F2
// ============================================================

// A polynomial over F2. Index i holds the coefficient of x^i, and the vector
// never ends with a zero coefficient. The zero polynomial is therefore empty,
// and every other polynomial is monic.
using F2Polynomial = std::vector<unsigned>;

struct F2Division final {
    F2Polynomial quotient;
    F2Polynomial remainder;
};

// Degree of a polynomial, or -1 for the zero polynomial.
[[nodiscard]] inline int f2_degree(const F2Polynomial& polynomial) noexcept {
    return static_cast<int>(polynomial.size()) - 1;
}

[[nodiscard]] inline F2Polynomial f2_trimmed(F2Polynomial polynomial) {
    while (!polynomial.empty() && polynomial.back() == 0U) {
        polynomial.pop_back();
    }
    return polynomial;
}

// Long division. The divisor must be nonzero.
[[nodiscard]] inline F2Division f2_divide(F2Polynomial dividend, const F2Polynomial& divisor) {
    const int divisor_degree = f2_degree(divisor);
    const int quotient_size = f2_degree(dividend) - divisor_degree + 1;
    F2Division division;
    if (quotient_size > 0) {
        division.quotient.resize(static_cast<size_t>(quotient_size), 0U);
        for (int shift = quotient_size - 1; shift >= 0; --shift) {
            const size_t base = static_cast<size_t>(shift);
            if (dividend[base + static_cast<size_t>(divisor_degree)] == 0U) {
                continue;
            }
            division.quotient[base] = 1U;
            for (size_t index = 0; index < divisor.size(); ++index) {
                dividend[base + index] ^= divisor[index];
            }
        }
    }
    division.remainder = f2_trimmed(std::move(dividend));
    return division;
}

// The gcd of two polynomials. Two zero polynomials give the zero polynomial.
[[nodiscard]] inline F2Polynomial f2_gcd(F2Polynomial a, F2Polynomial b) {
    while (!b.empty()) {
        F2Polynomial remainder = f2_divide(std::move(a), b).remainder;
        a = std::move(b);
        b = std::move(remainder);
    }
    return a;
}

// The formal derivative. Over F2 the term x^i vanishes for even i.
[[nodiscard]] inline F2Polynomial f2_derivative(const F2Polynomial& polynomial) {
    F2Polynomial derivative;
    for (size_t exponent = 1; exponent < polynomial.size(); ++exponent) {
        derivative.push_back(exponent % 2 == 1 ? polynomial[exponent] : 0U);
    }
    return f2_trimmed(std::move(derivative));
}

[[nodiscard]] inline F2Polynomial f2_product(const F2Polynomial& a, const F2Polynomial& b) {
    F2Polynomial product;
    if (a.empty() || b.empty()) {
        return product;
    }
    product.assign(a.size() + b.size(), 0U);
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i] == 0U) {
            continue;
        }
        for (size_t j = 0; j < b.size(); ++j) {
            product[i + j] ^= b[j];
        }
    }
    return f2_trimmed(std::move(product));
}

// The unique square root of a square in F2[x]: squaring maps the coefficient
// of x^i to the coefficient of x^(2i).
[[nodiscard]] inline F2Polynomial f2_square_root(const F2Polynomial& square) {
    F2Polynomial root;
    for (size_t exponent = 0; exponent < square.size(); exponent += 2) {
        root.push_back(square[exponent]);
    }
    return f2_trimmed(std::move(root));
}

// `polynomial` + x.
[[nodiscard]] inline F2Polynomial f2_plus_x(F2Polynomial polynomial) {
    if (polynomial.size() < 2) {
        polynomial.resize(2, 0U);
    }
    polynomial[1] ^= 1U;
    return f2_trimmed(std::move(polynomial));
}

struct F2SquarefreeFactor final {
    // Squarefree, but possibly a product of irreducibles that share a
    // multiplicity.
    F2Polynomial polynomial;
    size_t multiplicity = 0;
};

// Squarefree factorization of a polynomial of degree at least one. The
// factors are squarefree and pairwise coprime, and their powers rebuild the
// input. Each round separates the factors of odd multiplicity, and the rest
// is a square whose root goes through the next round with doubled weights.
inline void f2_collect_squarefree_factors(const F2Polynomial& polynomial, size_t multiplicity_unit,
                                          std::vector<F2SquarefreeFactor>& factors) {
    const F2Polynomial common = f2_gcd(polynomial, f2_derivative(polynomial));
    F2Polynomial odd_part = f2_divide(polynomial, common).quotient;
    F2Polynomial even_part = common;
    size_t multiplicity = 1;
    while (f2_degree(odd_part) > 0) {
        const F2Polynomial shared = f2_gcd(odd_part, even_part);
        const F2Polynomial factor = f2_divide(odd_part, shared).quotient;
        if (f2_degree(factor) > 0) {
            factors.push_back(F2SquarefreeFactor{factor, multiplicity * multiplicity_unit});
        }
        odd_part = shared;
        even_part = f2_divide(even_part, shared).quotient;
        ++multiplicity;
    }
    if (f2_degree(even_part) > 0) {
        f2_collect_squarefree_factors(f2_square_root(even_part), multiplicity_unit * 2, factors);
    }
}

// Multiplicity of `linear` in `polynomial`.
[[nodiscard]] inline size_t f2_multiplicity_of(F2Polynomial polynomial,
                                               const F2Polynomial& linear) {
    size_t multiplicity = 0;
    while (f2_degree(polynomial) >= 1) {
        F2Division division = f2_divide(std::move(polynomial), linear);
        if (!division.remainder.empty()) {
            break;
        }
        polynomial = std::move(division.quotient);
        ++multiplicity;
    }
    return multiplicity;
}

// Rabin's test: a polynomial of degree n is irreducible when x^(2^n) is x
// modulo the polynomial and x lies in no proper subfield, which the prime
// divisors of n generate.
[[nodiscard]] inline bool f2_is_irreducible(const F2Polynomial& polynomial) {
    const int degree = f2_degree(polynomial);
    if (degree <= 0) {
        return false;
    }
    if (degree == 1) {
        return true;
    }
    // frobenius[k] is x^(2^k) modulo the polynomial.
    std::vector<F2Polynomial> frobenius(static_cast<size_t>(degree) + 1);
    frobenius[0] = {0U, 1U};
    for (int k = 1; k <= degree; ++k) {
        const F2Polynomial& previous = frobenius[static_cast<size_t>(k) - 1];
        frobenius[static_cast<size_t>(k)] =
            f2_divide(f2_product(previous, previous), polynomial).remainder;
    }
    if (!f2_plus_x(frobenius[static_cast<size_t>(degree)]).empty()) {
        return false;
    }
    // The smallest divisor above one of the remaining degree is prime, so
    // every candidate that divides it is one of its prime divisors.
    int remaining = degree;
    for (int candidate = 2; candidate <= remaining; ++candidate) {
        if (remaining % candidate != 0) {
            continue;
        }
        const size_t subfield_degree = static_cast<size_t>(degree / candidate);
        if (f2_degree(f2_gcd(f2_plus_x(frobenius[subfield_degree]), polynomial)) != 0) {
            return false;
        }
        while (remaining % candidate == 0) {
            remaining /= candidate;
        }
    }
    return true;
}

// The properties of a polynomial of degree at least one over F2.
struct F2PolynomialType final {
    // No irreducible factor appears more than once.
    bool squarefree = false;
    // The factors x and x + 1, counted with multiplicity.
    size_t linear_factors = 0;
    // The polynomial is the power of a polynomial of lower degree.
    bool perfect_power = false;
    bool irreducible = false;

    [[nodiscard]] bool operator==(const F2PolynomialType&) const = default;
};

// Classifies a polynomial of degree at least one over F2.
[[nodiscard]] inline F2PolynomialType f2_classify(const F2Polynomial& polynomial) {
    F2PolynomialType type;
    std::vector<F2SquarefreeFactor> factors;
    f2_collect_squarefree_factors(polynomial, 1, factors);
    bool squarefree = true;
    size_t exponent_gcd = 0;
    for (const F2SquarefreeFactor& factor : factors) {
        squarefree = squarefree && factor.multiplicity == 1;
        exponent_gcd = std::gcd(exponent_gcd, factor.multiplicity);
    }
    type.squarefree = squarefree;
    const size_t multiplicity_of_x = f2_multiplicity_of(polynomial, F2Polynomial{0U, 1U});
    const size_t multiplicity_of_x_plus_one = f2_multiplicity_of(polynomial, F2Polynomial{1U, 1U});
    type.linear_factors = multiplicity_of_x + multiplicity_of_x_plus_one;
    // A power h^k of a polynomial of lower degree exists exactly when every
    // multiplicity is divisible by k.
    type.perfect_power = exponent_gcd >= 2;
    type.irreducible = factors.size() == 1 && factors.front().multiplicity == 1 &&
                       f2_is_irreducible(factors.front().polynomial);
    return type;
}

// ============================================================
// Failure logs of the square root stage
// ============================================================

// Message texts of the square root stage. The pipeline logs a failed rational
// or algebraic square root as a Warn whose text starts with the failure name
// and ends with the reason that the square root code returned.
constexpr std::string_view kAlgebraicSqrtFailedPrefix = "Algebraic sqrt failed";
constexpr std::string_view kRationalSqrtFailedPrefix = "Rational sqrt failed";
// Both square roots succeeded, but gcd(X - Y, N) and gcd(X + Y, N) returned
// 1 or N, with X the rational and Y the algebraic square root, so the attempt
// found no factor. The pipeline logs this outcome of a valid dependency as a
// Warn that names the attempt.
constexpr std::string_view kGcdTrivialPrefix = "Square roots succeeded but both gcds are trivial";
// The parity pre-check of the algebraic square root runs before Hensel
// lifting and rejects the dependency without either square root algorithm.
constexpr std::string_view kIdealParityReason = "Algebraic ideal powers parity check failed";
// The rational square root rejects an odd prime exponent for the same reason:
// the selected relations do not multiply to a square.
constexpr std::string_view kRationalFactorBaseParityReason = "Factor base exponent not even";
constexpr std::string_view kRationalLargePrimeParityReason = "Large prime exponent not even";
// The algebraic square root reaches Couveignes only after Hensel lifting
// returned no root, unless GNFS_FORCE_COUVEIGNES=1 skips Hensel.
constexpr std::string_view kCouveignesFailedReason = "Couveignes algorithm failed";
constexpr std::string_view kHenselName = "Hensel";
// Progress messages of the factor extraction. Every attempt opens with one
// event, and the XOR-pair fallback announces itself before its first pair.
constexpr std::string_view kSingleDependencyMessagePrefix = "Trying dependency ";
constexpr std::string_view kXorCombinationsMessage = "Trying XOR combinations";
constexpr std::string_view kXorDependencyMessagePrefix = "Trying XOR dependency ";

// Categories of the Warn and Error messages that the square root stage
// emits, and of the attempts that end without one. One message can fall into
// several categories: an algebraic failure also counts under its reason, and
// a Couveignes failure counts as a Hensel failure as well unless the process
// forces the Couveignes path. The GcdTrivial message matches no other
// category. No log falls into UnloggedFailure; SqrtAttemptTracker derives it
// from the sequence of attempts.
enum class SqrtFailureCategory : uint8_t {
    AlgebraicSqrtFailed,
    RationalSqrtFailed,
    IdealParityPrecheckFailed,
    RationalParityFailed,
    CouveignesFailed,
    HenselRelated,
    GcdTrivial,
    OtherSquareRoot,
    UnloggedFailure,
    Count
};
constexpr size_t kSqrtFailureCategoryCount = static_cast<size_t>(SqrtFailureCategory::Count);

[[nodiscard]] constexpr std::string_view
sqrt_failure_category_name(SqrtFailureCategory category) noexcept {
    switch (category) {
    case SqrtFailureCategory::AlgebraicSqrtFailed:
        return "algebraic_sqrt_failed";
    case SqrtFailureCategory::RationalSqrtFailed:
        return "rational_sqrt_failed";
    case SqrtFailureCategory::IdealParityPrecheckFailed:
        return "ideal_parity_precheck_failed";
    case SqrtFailureCategory::RationalParityFailed:
        return "rational_parity_failed";
    case SqrtFailureCategory::CouveignesFailed:
        return "couveignes_failed";
    case SqrtFailureCategory::HenselRelated:
        return "hensel_related";
    case SqrtFailureCategory::GcdTrivial:
        return "gcd_trivial";
    case SqrtFailureCategory::OtherSquareRoot:
        return "other_square_root";
    case SqrtFailureCategory::UnloggedFailure:
        return "unlogged_failure";
    case SqrtFailureCategory::Count:
        break;
    }
    return "unknown";
}

// The categories that one log entry falls into. An empty match means that
// the entry is not a failure of the square root stage.
struct SqrtFailureMatch final {
    // Indexed by SqrtFailureCategory.
    std::array<bool, kSqrtFailureCategoryCount> categories{};

    [[nodiscard]] constexpr bool any() const noexcept {
        for (bool matched : categories) {
            if (matched) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] constexpr bool has(SqrtFailureCategory category) const noexcept {
        return categories[static_cast<size_t>(category)];
    }

    [[nodiscard]] bool operator==(const SqrtFailureMatch&) const = default;
};

// Classifies one log entry of the pipeline. Only a Warn or an Error of the
// square root stage counts, and so does a Warn or an Error that starts with
// one of the three message texts of Pipeline::extract_factors, whatever its
// phase. `force_couveignes` is set when GNFS_FORCE_COUVEIGNES=1 makes the
// algebraic square root skip Hensel lifting, because a Couveignes failure
// then no longer implies that Hensel returned no root.
[[nodiscard]] inline SqrtFailureMatch classify_sqrt_failure_log(const gnfs::api::LogEntry& entry,
                                                                bool force_couveignes) {
    SqrtFailureMatch match;
    if (entry.level != gnfs::api::LogLevel::Warn && entry.level != gnfs::api::LogLevel::Error) {
        return match;
    }
    const std::string_view message = entry.message;
    const bool algebraic = message.starts_with(kAlgebraicSqrtFailedPrefix);
    const bool rational = message.starts_with(kRationalSqrtFailedPrefix);
    const bool gcd_trivial = message.starts_with(kGcdTrivialPrefix);
    if (entry.phase != gnfs::api::Phase::SquareRoot && !algebraic && !rational && !gcd_trivial) {
        return match;
    }

    const auto count = [&match](SqrtFailureCategory category) {
        match.categories[static_cast<size_t>(category)] = true;
    };
    const bool couveignes = message.find(kCouveignesFailedReason) != std::string_view::npos;
    if (algebraic) {
        count(SqrtFailureCategory::AlgebraicSqrtFailed);
    }
    if (rational) {
        count(SqrtFailureCategory::RationalSqrtFailed);
    }
    if (gcd_trivial) {
        count(SqrtFailureCategory::GcdTrivial);
    }
    if (message.find(kIdealParityReason) != std::string_view::npos) {
        count(SqrtFailureCategory::IdealParityPrecheckFailed);
    }
    if (rational && (message.find(kRationalFactorBaseParityReason) != std::string_view::npos ||
                     message.find(kRationalLargePrimeParityReason) != std::string_view::npos)) {
        count(SqrtFailureCategory::RationalParityFailed);
    }
    if (couveignes) {
        count(SqrtFailureCategory::CouveignesFailed);
    }
    if (message.find(kHenselName) != std::string_view::npos || (couveignes && !force_couveignes)) {
        count(SqrtFailureCategory::HenselRelated);
    }
    if (!match.any()) {
        count(SqrtFailureCategory::OtherSquareRoot);
    }
    return match;
}

// Tracks the attempts of the factor extraction and counts the failures among
// them that leave no log. Pipeline::extract_factors logs a failed square
// root, and it logs a dependency whose square roots both succeed but whose
// GCDs are all trivial. It logs nothing when a dependency fails its
// verification first. Such an attempt is known only because the next
// attempt, or the end of a run without factors, follows it without a failure
// log in between.
class SqrtAttemptTracker final {
public:
    // Feeds one progress message of the pipeline.
    void observe_progress(std::string_view message) {
        if (message.starts_with(kXorCombinationsMessage)) {
            close_attempt();
            pairwise_xor_attempted_ = true;
            return;
        }
        if (message.starts_with(kXorDependencyMessagePrefix)) {
            close_attempt();
            ++pairwise_xor_dependencies_tried_;
            open_attempt();
            return;
        }
        if (message.starts_with(kSingleDependencyMessagePrefix)) {
            close_attempt();
            ++single_dependencies_tried_;
            open_attempt();
        }
    }

    // Feeds a log entry that classify_sqrt_failure_log matched.
    void note_failure_log() noexcept {
        attempt_logged_ = true;
    }

    // Ends a run that returned. The last attempt produced the factors when
    // `succeeded` is set and failed when it is not. A run that throws calls
    // nothing, and its open attempt stays unresolved.
    void finish(bool succeeded) noexcept {
        if (!succeeded) {
            close_attempt();
        }
        attempt_open_ = false;
    }

    [[nodiscard]] size_t single_dependencies_tried() const noexcept {
        return single_dependencies_tried_;
    }

    [[nodiscard]] bool pairwise_xor_attempted() const noexcept {
        return pairwise_xor_attempted_;
    }

    [[nodiscard]] size_t pairwise_xor_dependencies_tried() const noexcept {
        return pairwise_xor_dependencies_tried_;
    }

    [[nodiscard]] size_t unlogged_failures() const noexcept {
        return unlogged_failures_;
    }

private:
    void open_attempt() noexcept {
        attempt_open_ = true;
        attempt_logged_ = false;
    }

    // Closes the open attempt. The next attempt, or the end of a run without
    // factors, means that it failed, and without a failure log it failed
    // silently.
    void close_attempt() noexcept {
        if (attempt_open_ && !attempt_logged_) {
            ++unlogged_failures_;
        }
        attempt_open_ = false;
    }

    bool attempt_open_ = false;
    bool attempt_logged_ = false;
    size_t unlogged_failures_ = 0;
    size_t single_dependencies_tried_ = 0;
    bool pairwise_xor_attempted_ = false;
    size_t pairwise_xor_dependencies_tried_ = 0;
};

// ============================================================
// Timings of the square root attempts
// ============================================================

// The pipeline ends every dependency attempt of the square root stage with
// one Info log, whether or not the attempt yielded factors:
//
//   Square root timings for <label>: verify=<ms>ms materialize=<ms>ms
//   rational=<ms>ms algebraic=<ms>ms gcd=<ms>ms
//
// `label` names the attempt as the pipeline does, such as "dependency 3/5"
// or "XOR dependency 7", and every time is a whole number of milliseconds.
constexpr std::string_view kSqrtTimingsPrefix = "Square root timings for ";
// The label ends at the first field, so the rest of the line is fixed.
constexpr std::string_view kSqrtTimingsFirstField = ": verify=";
// Each later field follows the previous one after exactly one space.
constexpr std::string_view kMaterializeField = " materialize=";
constexpr std::string_view kRationalField = " rational=";
constexpr std::string_view kAlgebraicField = " algebraic=";
constexpr std::string_view kGcdField = " gcd=";

// The wall-clock times of the steps of one dependency attempt, in
// milliseconds. The structured route materializes the relations that the
// dependency selects before either square root; the legacy vector route
// materializes nothing, so its materialize time is zero.
struct SqrtAttemptTimings final {
    // The label of the attempt, as the log line carries it.
    std::string label;
    // The verification of the dependency against the matrix.
    uint64_t verify_ms = 0;
    uint64_t materialize_ms = 0;
    // The rational square root.
    uint64_t rational_ms = 0;
    // The whole algebraic square root call, its parity pre-check and Hensel
    // lifting included.
    uint64_t algebraic_ms = 0;
    // The two GCD attempts, with the algebraic value and with its negative.
    uint64_t gcd_ms = 0;

    [[nodiscard]] bool operator==(const SqrtAttemptTimings&) const = default;
};

// Removes `prefix` from the start of `text` when it is there, and tells
// whether it was.
[[nodiscard]] inline bool take_prefix(std::string_view& text, std::string_view prefix) noexcept {
    if (!text.starts_with(prefix)) {
        return false;
    }
    text.remove_prefix(prefix.size());
    return true;
}

// Reads a nonnegative decimal count followed by "ms" from the start of
// `text`, stores the count in `milliseconds`, and removes both. A count with
// no digit or with more than 18 digits, which no millisecond total of a run
// reaches, is malformed.
[[nodiscard]] inline bool take_milliseconds(std::string_view& text,
                                            uint64_t& milliseconds) noexcept {
    size_t digits = 0;
    while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9') {
        ++digits;
    }
    if (digits == 0 || digits > 18) {
        return false;
    }
    uint64_t value = 0;
    for (size_t index = 0; index < digits; ++index) {
        value = value * 10U + static_cast<uint64_t>(text[index] - '0');
    }
    text.remove_prefix(digits);
    if (!take_prefix(text, "ms")) {
        return false;
    }
    milliseconds = value;
    return true;
}

// Parses the timing log of one dependency attempt. Only an Info entry whose
// message has the shape above counts, whatever its phase. A message without
// a label, without one of the five fields, with a value that is not a
// nonnegative count of milliseconds, or with text after the last field is
// malformed: it yields no timings rather than a partial record.
[[nodiscard]] inline std::optional<SqrtAttemptTimings>
parse_sqrt_timings_log(const gnfs::api::LogEntry& entry) {
    if (entry.level != gnfs::api::LogLevel::Info) {
        return std::nullopt;
    }
    std::string_view message = entry.message;
    if (!take_prefix(message, kSqrtTimingsPrefix)) {
        return std::nullopt;
    }
    const size_t label_end = message.find(kSqrtTimingsFirstField);
    if (label_end == std::string_view::npos || label_end == 0) {
        return std::nullopt;
    }
    SqrtAttemptTimings timings;
    timings.label = std::string(message.substr(0, label_end));
    message.remove_prefix(label_end + kSqrtTimingsFirstField.size());
    // The first field follows the label directly; each later one after the
    // space that its name carries.
    const auto take_field = [&](std::string_view name, uint64_t& milliseconds) {
        return take_prefix(message, name) && take_milliseconds(message, milliseconds);
    };
    if (!take_milliseconds(message, timings.verify_ms) ||
        !take_field(kMaterializeField, timings.materialize_ms) ||
        !take_field(kRationalField, timings.rational_ms) ||
        !take_field(kAlgebraicField, timings.algebraic_ms) ||
        !take_field(kGcdField, timings.gcd_ms)) {
        return std::nullopt;
    }
    // Nothing may follow the last field.
    if (!message.empty()) {
        return std::nullopt;
    }
    return timings;
}

// ============================================================
// Timings of the sieve stage and of the linear algebra
// ============================================================

// The local sieve route ends with two Info logs. The first carries the
// wall-clock time of the two halves of every batch, in seconds with three
// decimals, as Pipeline::sieve_and_collect_impl writes them. The second
// carries the lattice sieve steps of every batch worker added together, in
// whole milliseconds, which is no wall-clock time of the stage:
//
//   Sieve timings for <sq_count> special-q: generation=<s>s cofactor=<s>s
//   Sieve thread-time: basis=<ms>ms lattice_params=<ms>ms init=<ms>ms
//   small_primes=<ms>ms large_primes=<ms>ms collect=<ms>ms retries=<n>
//   bucket_phase0=<ms>ms bucket_scatter=<ms>ms bucket_apply=<ms>ms
//   row_phase0=<ms>ms row_prefill=<ms>ms row_apply=<ms>ms
//   region_i=<n> region_j=<n> small_primes=<n> large_primes=<n> bucket_entries=<n>
//
// The six times after retries split the row sieve and the bucket sieve into
// three steps each, added over the batch workers like the steps before them.
// The last five keys describe the sieve region: its width and height, the
// primes of the special-q below the width and at or above it, and the bucket
// entries of the special-q with that geometry. The pipeline prints the five
// once for every geometry that the special-q of the stage had, and none when
// the stage sieved nothing. A line of the earlier shape ends at retries; it
// is read as well, with the six steps absent and no geometry.
constexpr std::string_view kSieveTimingsPrefix = "Sieve timings for ";
constexpr std::string_view kSpecialQField = " special-q: generation=";
constexpr std::string_view kCofactorField = " cofactor=";
constexpr std::string_view kSieveThreadTimePrefix = "Sieve thread-time: basis=";
constexpr std::string_view kLatticeParamsField = " lattice_params=";
constexpr std::string_view kInitField = " init=";
constexpr std::string_view kSmallPrimesField = " small_primes=";
constexpr std::string_view kLargePrimesField = " large_primes=";
constexpr std::string_view kCollectField = " collect=";
constexpr std::string_view kRetriesField = " retries=";
constexpr std::string_view kBucketPhase0Field = " bucket_phase0=";
constexpr std::string_view kBucketScatterField = " bucket_scatter=";
constexpr std::string_view kBucketApplyField = " bucket_apply=";
constexpr std::string_view kRowPhase0Field = " row_phase0=";
constexpr std::string_view kRowPrefillField = " row_prefill=";
constexpr std::string_view kRowApplyField = " row_apply=";
constexpr std::string_view kRegionIField = " region_i=";
constexpr std::string_view kRegionJField = " region_j=";
// The geometry repeats the names of the two sieve steps, small_primes and
// large_primes, with a count in place of a time, so their constants serve the
// geometry as well.
constexpr std::string_view kBucketEntriesField = " bucket_entries=";

// Reads a nonnegative decimal count from the start of `text`, stores it in
// `value`, and removes the digits. A count with no digit or with more than 18
// digits, which no run reaches, is malformed.
[[nodiscard]] inline bool take_decimal_count(std::string_view& text, uint64_t& value) noexcept {
    size_t digits = 0;
    while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9') {
        ++digits;
    }
    if (digits == 0 || digits > 18) {
        return false;
    }
    uint64_t parsed = 0;
    for (size_t index = 0; index < digits; ++index) {
        parsed = parsed * 10U + static_cast<uint64_t>(text[index] - '0');
    }
    text.remove_prefix(digits);
    value = parsed;
    return true;
}

// Reads a count of seconds from the start of `text`: whole seconds, a decimal
// point, exactly three digits, and "s". Stores the value in `seconds` and
// removes the text. The pipeline prints the time that way, in the classic
// locale. More than 12 digits before the point, which no run reaches, is
// malformed, so the count in milliseconds still fits its type.
[[nodiscard]] inline bool take_seconds(std::string_view& text, double& seconds) noexcept {
    uint64_t whole = 0;
    if (!take_decimal_count(text, whole) || whole > 999999999999ULL || !take_prefix(text, ".")) {
        return false;
    }
    uint64_t fraction = 0;
    for (size_t index = 0; index < 3; ++index) {
        if (text.empty() || text[0] < '0' || text[0] > '9') {
            return false;
        }
        fraction = fraction * 10U + static_cast<uint64_t>(text[0] - '0');
        text.remove_prefix(1);
    }
    if (!take_prefix(text, "s")) {
        return false;
    }
    // One division of the count in milliseconds rounds once, so the value is
    // the double nearest to the printed decimal.
    seconds = static_cast<double>(whole * 1000U + fraction) / 1000.0;
    return true;
}

// The timings of the sieve stage: the number of special-q that it processed
// and the wall-clock time of its two halves over every batch, in seconds.
struct SieveStageTimings final {
    uint64_t special_q = 0;
    // Candidate generation: the lattice sieve of every batch, on the pipeline
    // thread's clock.
    double generation_s = 0.0;
    // The cofactorization of the candidates of every batch.
    double cofactor_s = 0.0;

    [[nodiscard]] bool operator==(const SieveStageTimings&) const = default;
};

// Parses the first summary log of the sieve stage. Only an Info entry whose
// message has the shape above counts, whatever its phase. A message without
// the count, without one of the two times, with a time in another shape, or
// with text after the last time yields no timings rather than a partial
// record.
[[nodiscard]] inline std::optional<SieveStageTimings>
parse_sieve_timings_log(const gnfs::api::LogEntry& entry) {
    if (entry.level != gnfs::api::LogLevel::Info) {
        return std::nullopt;
    }
    std::string_view message = entry.message;
    if (!take_prefix(message, kSieveTimingsPrefix)) {
        return std::nullopt;
    }
    SieveStageTimings timings;
    if (!take_decimal_count(message, timings.special_q) || !take_prefix(message, kSpecialQField) ||
        !take_seconds(message, timings.generation_s) || !take_prefix(message, kCofactorField) ||
        !take_seconds(message, timings.cofactor_s)) {
        return std::nullopt;
    }
    // Nothing may follow the last time.
    if (!message.empty()) {
        return std::nullopt;
    }
    return timings;
}

// The geometry of the sieve region as the thread-time line names it: its
// width and height, the primes of the special-q below the width and at or
// above it, and the bucket entries of every special-q with this geometry.
struct SieveGeometry final {
    uint64_t region_i = 0;
    uint64_t region_j = 0;
    uint64_t small_primes = 0;
    uint64_t large_primes = 0;
    uint64_t bucket_entries = 0;

    [[nodiscard]] bool operator==(const SieveGeometry&) const = default;
};

// The lattice sieve steps of every batch worker of the sieve stage added
// together, in whole milliseconds. Each worker measures a step on its own
// clock, so the sum can exceed the wall-clock time of the stage. An adaptive
// retry adds the steps of its pass and counts in retries.
struct SieveThreadTime final {
    // The initial lattice basis of every special-q and the basis of every
    // adaptive retry.
    uint64_t basis_ms = 0;
    // The lattice parameters of the factor-base primes.
    uint64_t lattice_params_ms = 0;
    // The zeroing of the sieve array.
    uint64_t init_ms = 0;
    // The row sieve of the small primes.
    uint64_t small_primes_ms = 0;
    // The bucket sieve of the large primes, or their row sieve.
    uint64_t large_primes_ms = 0;
    // The collection of the candidates.
    uint64_t collect_ms = 0;
    uint64_t retries = 0;
    // The three steps of every bucket sieve pass: the global hits of Phase 0,
    // the scatter of the hits into per-region vectors of Phase 1, and the
    // apply of the vectors of Phase 2.
    uint64_t bucket_phase0_ms = 0;
    uint64_t bucket_scatter_ms = 0;
    uint64_t bucket_apply_ms = 0;
    // The three steps of every row sieve pass: the global hits of Phase 0,
    // the prefill of the per-row buckets of Phase 1, and the row processing
    // of Phase 2.
    uint64_t row_phase0_ms = 0;
    uint64_t row_prefill_ms = 0;
    uint64_t row_apply_ms = 0;
    // Whether the line carried the six steps. A line of the earlier shape
    // leaves them zero with this flag false.
    bool inner_steps_present = false;
    // One entry per geometry that the line names, in the order of the line.
    // Empty for a line of the earlier shape and for a stage that sieved
    // nothing.
    std::vector<SieveGeometry> geometries;
    // The bucket entries of every geometry added together.
    uint64_t bucket_entries = 0;

    [[nodiscard]] bool operator==(const SieveThreadTime&) const = default;
};

// Parses the second summary log of the sieve stage. Only an Info entry whose
// message has the shape above counts, whatever its phase. A message that
// lacks a field, holds a value that is not a nonnegative count, or carries
// text after the last field yields no timings rather than a partial record.
[[nodiscard]] inline std::optional<SieveThreadTime>
parse_sieve_thread_time_log(const gnfs::api::LogEntry& entry) {
    if (entry.level != gnfs::api::LogLevel::Info) {
        return std::nullopt;
    }
    std::string_view message = entry.message;
    if (!take_prefix(message, kSieveThreadTimePrefix)) {
        return std::nullopt;
    }
    SieveThreadTime timings;
    // The first field follows the prefix; each later one after the unit of
    // the previous time.
    const auto take_field = [&](std::string_view name, uint64_t& milliseconds) {
        return take_prefix(message, name) && take_milliseconds(message, milliseconds);
    };
    if (!take_milliseconds(message, timings.basis_ms) ||
        !take_field(kLatticeParamsField, timings.lattice_params_ms) ||
        !take_field(kInitField, timings.init_ms) ||
        !take_field(kSmallPrimesField, timings.small_primes_ms) ||
        !take_field(kLargePrimesField, timings.large_primes_ms) ||
        !take_field(kCollectField, timings.collect_ms) || !take_prefix(message, kRetriesField) ||
        !take_decimal_count(message, timings.retries)) {
        return std::nullopt;
    }
    // The six steps of the two sieves open a line of the current shape. A
    // line of the earlier shape ends at retries.
    if (message.starts_with(kBucketPhase0Field)) {
        if (!take_field(kBucketPhase0Field, timings.bucket_phase0_ms) ||
            !take_field(kBucketScatterField, timings.bucket_scatter_ms) ||
            !take_field(kBucketApplyField, timings.bucket_apply_ms) ||
            !take_field(kRowPhase0Field, timings.row_phase0_ms) ||
            !take_field(kRowPrefillField, timings.row_prefill_ms) ||
            !take_field(kRowApplyField, timings.row_apply_ms)) {
            return std::nullopt;
        }
        timings.inner_steps_present = true;
        // Then one group of five keys per geometry, from none upwards.
        while (!message.empty()) {
            SieveGeometry geometry;
            if (!take_prefix(message, kRegionIField) ||
                !take_decimal_count(message, geometry.region_i) ||
                !take_prefix(message, kRegionJField) ||
                !take_decimal_count(message, geometry.region_j) ||
                !take_prefix(message, kSmallPrimesField) ||
                !take_decimal_count(message, geometry.small_primes) ||
                !take_prefix(message, kLargePrimesField) ||
                !take_decimal_count(message, geometry.large_primes) ||
                !take_prefix(message, kBucketEntriesField) ||
                !take_decimal_count(message, geometry.bucket_entries)) {
                return std::nullopt;
            }
            timings.bucket_entries += geometry.bucket_entries;
            timings.geometries.push_back(geometry);
        }
    }
    // Nothing may follow the last field.
    if (!message.empty()) {
        return std::nullopt;
    }
    return timings;
}

// Every solve of the linear algebra phase ends with one Info log of the
// wall-clock time of its steps, in whole milliseconds, and of the dimensions
// of the matrix that the structured Gaussian elimination (SGE) left:
//
//   Linear algebra timings: build=<ms>ms trim=<ms>ms sge=<ms>ms
//   block_lanczos=<ms>ms block_wiedemann=<ms>ms expand=<ms>ms rows=<n> cols=<n>
constexpr std::string_view kLinalgTimingsPrefix = "Linear algebra timings: build=";
constexpr std::string_view kTrimField = " trim=";
constexpr std::string_view kSgeField = " sge=";
constexpr std::string_view kBlockLanczosField = " block_lanczos=";
constexpr std::string_view kBlockWiedemannField = " block_wiedemann=";
constexpr std::string_view kExpandField = " expand=";
constexpr std::string_view kRowsField = " rows=";
constexpr std::string_view kColsField = " cols=";

// The timings of the linear algebra phase, in whole milliseconds. A step that
// the phase skipped reports zero.
struct LinalgTimings final {
    // The matrix build with its diagnostics.
    uint64_t build_ms = 0;
    // The rebuild from the rows that survive the trim of the excess.
    uint64_t trim_ms = 0;
    // The SGE with its diagnostics.
    uint64_t sge_ms = 0;
    // BlockLanczos::find_dependencies(): the dense Gaussian elimination under
    // the historical class name, or the Block Wiedemann that it calls for an
    // augmented matrix above 4 GiB. It is tried first on a matrix with excess
    // unless GNFS_LINALG_SOLVER=wiedemann asks for Block Wiedemann first.
    uint64_t block_lanczos_ms = 0;
    // The block Wiedemann call of the phase, which runs when the first entry
    // point found no dependency, when the matrix is thin, or when
    // GNFS_LINALG_SOLVER=wiedemann puts it first.
    uint64_t block_wiedemann_ms = 0;
    // The validation of the dependencies and their expansion to the rows of
    // the built matrix.
    uint64_t expand_ms = 0;
    // The dimensions of the SGE-reduced matrix that the solvers received.
    uint64_t sge_rows = 0;
    uint64_t sge_cols = 0;

    [[nodiscard]] bool operator==(const LinalgTimings&) const = default;
};

// Parses the summary log of the linear algebra phase. Only an Info entry
// whose message has the shape above counts, whatever its phase. A message
// that lacks a field, holds a value that is not a nonnegative count, or
// carries text after the last field yields no timings rather than a partial
// record.
[[nodiscard]] inline std::optional<LinalgTimings>
parse_linalg_timings_log(const gnfs::api::LogEntry& entry) {
    if (entry.level != gnfs::api::LogLevel::Info) {
        return std::nullopt;
    }
    std::string_view message = entry.message;
    if (!take_prefix(message, kLinalgTimingsPrefix)) {
        return std::nullopt;
    }
    LinalgTimings timings;
    const auto take_field = [&](std::string_view name, uint64_t& milliseconds) {
        return take_prefix(message, name) && take_milliseconds(message, milliseconds);
    };
    if (!take_milliseconds(message, timings.build_ms) || !take_field(kTrimField, timings.trim_ms) ||
        !take_field(kSgeField, timings.sge_ms) ||
        !take_field(kBlockLanczosField, timings.block_lanczos_ms) ||
        !take_field(kBlockWiedemannField, timings.block_wiedemann_ms) ||
        !take_field(kExpandField, timings.expand_ms) || !take_prefix(message, kRowsField) ||
        !take_decimal_count(message, timings.sge_rows) || !take_prefix(message, kColsField) ||
        !take_decimal_count(message, timings.sge_cols)) {
        return std::nullopt;
    }
    // Nothing may follow the last field.
    if (!message.empty()) {
        return std::nullopt;
    }
    return timings;
}

// The local sieve route ends with a third Info log, after the two above. It
// carries the steps of Cofactorizer::verify() added over every candidate
// worker of every batch, in whole milliseconds, the candidates that each step
// rejected, the factor base and the large-prime bound that the workers
// verified against, and the steps of the uint64 classification:
//
//   Cofactor timings for <total> candidates: rational_norm=<ms>ms
//   rational_division=<ms>ms rational_classify=<ms>ms algebraic_norm=<ms>ms
//   algebraic_division=<ms>ms algebraic_classify=<ms>ms build=<ms>ms
//   rejects=gcd:<n>,special_q:<n>,rational_fast:<n>,rational_classify:<n>,algebraic:<n>
//   accepted=<n> fb_rational=<n> fb_algebraic=<n> lp_bound=<n>
//   classify_prime_ms=<ms>ms classify_power_ms=<ms>ms classify_trial_ms=<ms>ms
//   classify_squfof_ms=<ms>ms squfof_calls=<n> squfof_fail=<n> squfof_iters=<n>
//   classify_brent_ms=<ms>ms brent_fail=<n> classify_rho_ms=<ms>ms rho_fail=<n>
//   classify_ecm_ms=<ms>ms ecm_calls=<n>
constexpr std::string_view kCofactorTimingsPrefix = "Cofactor timings for ";
constexpr std::string_view kCandidatesField = " candidates: rational_norm=";
constexpr std::string_view kRationalDivisionField = " rational_division=";
constexpr std::string_view kRationalClassifyField = " rational_classify=";
constexpr std::string_view kAlgebraicNormField = " algebraic_norm=";
constexpr std::string_view kAlgebraicDivisionField = " algebraic_division=";
constexpr std::string_view kAlgebraicClassifyField = " algebraic_classify=";
constexpr std::string_view kBuildField = " build=";
constexpr std::string_view kRejectsField = " rejects=gcd:";
constexpr std::string_view kSpecialQRejectField = ",special_q:";
constexpr std::string_view kRationalFastRejectField = ",rational_fast:";
constexpr std::string_view kRationalClassifyRejectField = ",rational_classify:";
constexpr std::string_view kAlgebraicRejectField = ",algebraic:";
constexpr std::string_view kAcceptedField = " accepted=";
constexpr std::string_view kFbRationalField = " fb_rational=";
constexpr std::string_view kFbAlgebraicField = " fb_algebraic=";
constexpr std::string_view kLpBoundField = " lp_bound=";
constexpr std::string_view kClassifyPrimeField = " classify_prime_ms=";
constexpr std::string_view kClassifyPowerField = " classify_power_ms=";
constexpr std::string_view kClassifyTrialField = " classify_trial_ms=";
constexpr std::string_view kClassifySqufofField = " classify_squfof_ms=";
constexpr std::string_view kSqufofCallsField = " squfof_calls=";
constexpr std::string_view kSqufofFailField = " squfof_fail=";
constexpr std::string_view kSqufofItersField = " squfof_iters=";
constexpr std::string_view kClassifyBrentField = " classify_brent_ms=";
constexpr std::string_view kBrentFailField = " brent_fail=";
constexpr std::string_view kClassifyRhoField = " classify_rho_ms=";
constexpr std::string_view kRhoFailField = " rho_fail=";
constexpr std::string_view kClassifyEcmField = " classify_ecm_ms=";
constexpr std::string_view kEcmCallsField = " ecm_calls=";

// The cofactorization of every batch of the local sieve route: the steps of
// Cofactorizer::verify() added over every candidate worker, in whole
// milliseconds, the candidates that each step rejected, the factor base
// and the large-prime bound that the workers verified against, and the steps
// of the uint64 classification. A stage that cofactorized nothing reports
// zeros.
struct CofactorTimings final {
    // The rational norm, with the gcd of it and N.
    uint64_t rational_norm_ms = 0;
    // The rational trial division.
    uint64_t rational_division_ms = 0;
    // The size-based fast rejection of the rational cofactor and its
    // classification, added together.
    uint64_t rational_classify_ms = 0;
    // The algebraic norm, with the pre-division by the special-q prime.
    uint64_t algebraic_norm_ms = 0;
    // The algebraic trial division.
    uint64_t algebraic_division_ms = 0;
    // The size-based fast rejection of the algebraic cofactor and its
    // classification, added together.
    uint64_t algebraic_classify_ms = 0;
    // The construction of the relations.
    uint64_t build_ms = 0;
    // Every candidate that the stage verified, rejected or not.
    uint64_t total = 0;
    // The candidates whose rational norm shares a factor with N, whose
    // algebraic norm the special-q prime does not divide, that the size-based
    // fast rejection or the classification of the rational cofactor turned
    // down, and that were turned down on the algebraic side after the
    // special-q division.
    uint64_t gcd_rejects = 0;
    uint64_t special_q_rejects = 0;
    uint64_t rational_fast_rejects = 0;
    uint64_t rational_classify_rejects = 0;
    uint64_t algebraic_rejects = 0;
    // The candidates that returned a relation.
    uint64_t accepted = 0;
    // The rational and the algebraic factor base that the workers verified
    // against, and their large-prime bound.
    uint64_t fb_rational = 0;
    uint64_t fb_algebraic = 0;
    uint64_t lp_bound = 0;
    // The steps of the uint64 classification of both sides, added over every
    // candidate worker: the thread time of the primality test, of the
    // perfect-power test, of the trial division, of SQUFOF, of the seeded
    // Brent stage, of the legacy Pollard rho, and of the ECM fallback, in
    // whole milliseconds, with the calls and the failures of the factoring
    // steps and the forward iterations that SQUFOF attempted.
    uint64_t classify_prime_ms = 0;
    uint64_t classify_power_ms = 0;
    uint64_t classify_trial_ms = 0;
    uint64_t classify_squfof_ms = 0;
    uint64_t squfof_calls = 0;
    uint64_t squfof_fail = 0;
    uint64_t squfof_iters = 0;
    uint64_t classify_brent_ms = 0;
    uint64_t brent_fail = 0;
    uint64_t classify_rho_ms = 0;
    uint64_t rho_fail = 0;
    uint64_t classify_ecm_ms = 0;
    uint64_t ecm_calls = 0;

    [[nodiscard]] bool operator==(const CofactorTimings&) const = default;
};

// Parses the cofactorization summary log of the sieve stage. Only an Info
// entry whose message has the shape above counts, whatever its phase. A
// message that lacks a field, holds a value that is not a nonnegative count,
// or carries text after the last field yields no timings rather than a
// partial record.
[[nodiscard]] inline std::optional<CofactorTimings>
parse_cofactor_timings_log(const gnfs::api::LogEntry& entry) {
    if (entry.level != gnfs::api::LogLevel::Info) {
        return std::nullopt;
    }
    std::string_view message = entry.message;
    if (!take_prefix(message, kCofactorTimingsPrefix)) {
        return std::nullopt;
    }
    CofactorTimings timings;
    const auto take_field = [&](std::string_view name, uint64_t& milliseconds) {
        return take_prefix(message, name) && take_milliseconds(message, milliseconds);
    };
    const auto take_count = [&](std::string_view name, uint64_t& count) {
        return take_prefix(message, name) && take_decimal_count(message, count);
    };
    if (!take_decimal_count(message, timings.total) || !take_prefix(message, kCandidatesField) ||
        !take_milliseconds(message, timings.rational_norm_ms) ||
        !take_field(kRationalDivisionField, timings.rational_division_ms) ||
        !take_field(kRationalClassifyField, timings.rational_classify_ms) ||
        !take_field(kAlgebraicNormField, timings.algebraic_norm_ms) ||
        !take_field(kAlgebraicDivisionField, timings.algebraic_division_ms) ||
        !take_field(kAlgebraicClassifyField, timings.algebraic_classify_ms) ||
        !take_field(kBuildField, timings.build_ms) ||
        !take_count(kRejectsField, timings.gcd_rejects) ||
        !take_count(kSpecialQRejectField, timings.special_q_rejects) ||
        !take_count(kRationalFastRejectField, timings.rational_fast_rejects) ||
        !take_count(kRationalClassifyRejectField, timings.rational_classify_rejects) ||
        !take_count(kAlgebraicRejectField, timings.algebraic_rejects) ||
        !take_count(kAcceptedField, timings.accepted) ||
        !take_count(kFbRationalField, timings.fb_rational) ||
        !take_count(kFbAlgebraicField, timings.fb_algebraic) ||
        !take_count(kLpBoundField, timings.lp_bound) ||
        !take_field(kClassifyPrimeField, timings.classify_prime_ms) ||
        !take_field(kClassifyPowerField, timings.classify_power_ms) ||
        !take_field(kClassifyTrialField, timings.classify_trial_ms) ||
        !take_field(kClassifySqufofField, timings.classify_squfof_ms) ||
        !take_count(kSqufofCallsField, timings.squfof_calls) ||
        !take_count(kSqufofFailField, timings.squfof_fail) ||
        !take_count(kSqufofItersField, timings.squfof_iters) ||
        !take_field(kClassifyBrentField, timings.classify_brent_ms) ||
        !take_count(kBrentFailField, timings.brent_fail) ||
        !take_field(kClassifyRhoField, timings.classify_rho_ms) ||
        !take_count(kRhoFailField, timings.rho_fail) ||
        !take_field(kClassifyEcmField, timings.classify_ecm_ms) ||
        !take_count(kEcmCallsField, timings.ecm_calls)) {
        return std::nullopt;
    }
    // Nothing may follow the last field.
    if (!message.empty()) {
        return std::nullopt;
    }
    return timings;
}

// ============================================================
// Comparison of two polynomial selections
// ============================================================

// The identity of one polynomial selection, as far as the record knows it.
struct PolynomialSelection final {
    // The root m, as decimal text. Disengaged when no selection produced a
    // polynomial or Pipeline::run() logged none.
    std::optional<std::string> m;
    // The degree of the integer polynomial.
    std::optional<size_t> degree;
};

// The outcome of comparing a probe polynomial with the polynomial that
// Pipeline::run() selected.
enum class PolynomialMatch : uint8_t {
    // run() logged no polynomial, so nothing confirms or contradicts the
    // probe.
    Unconfirmed,
    // Both roots and both degrees agree.
    Same,
    // run() logged another root or another degree, or the probe itself
    // selected no polynomial.
    Different
};

// run() logs only the root of its polynomial, so agreement rests on that
// root and on the degree that the published statistics name. A disengaged
// run degree, which belongs to a run that threw, skips the degree test.
[[nodiscard]] inline PolynomialMatch compare_selections(const PolynomialSelection& probe,
                                                        const PolynomialSelection& run) {
    if (!probe.m.has_value()) {
        return PolynomialMatch::Different;
    }
    if (!run.m.has_value()) {
        return PolynomialMatch::Unconfirmed;
    }
    if (*run.m != *probe.m || (run.degree.has_value() && run.degree != probe.degree)) {
        return PolynomialMatch::Different;
    }
    return PolynomialMatch::Same;
}

// ============================================================
// Message samples
// ============================================================

// Cuts a UTF-8 text to at most `max_bytes` bytes without splitting a
// multi-byte sequence.
[[nodiscard]] inline std::string_view truncate_utf8(std::string_view text,
                                                    size_t max_bytes) noexcept {
    if (text.size() <= max_bytes) {
        return text;
    }
    size_t end = max_bytes;
    // A continuation byte at `end` belongs to a sequence that starts before it.
    while (end > 0) {
        const unsigned byte = static_cast<unsigned char>(text[end]);
        if ((byte & 0xc0U) != 0x80U) {
            break;
        }
        --end;
    }
    return text.substr(0, end);
}

// ============================================================
// Heartbeat line
// ============================================================

// The summary of a log message that the heartbeat line carries: the text on
// one line, with a CRLF pair, a lone CR, a lone LF, and a tab each replaced by
// one space, and cut to `max_bytes` at a character boundary. The timestamp of
// the log entry is left to the caller, because the elapsed time of the
// heartbeat already dates the line.
[[nodiscard]] inline std::string heartbeat_log_summary(std::string_view text, size_t max_bytes) {
    std::string summary;
    summary.reserve(text.size());
    for (size_t index = 0; index < text.size(); ++index) {
        const char character = text[index];
        // The LF of a CRLF pair belongs to the line break that the CR started.
        if (character == '\r' && index + 1 < text.size() && text[index + 1] == '\n') {
            ++index;
        }
        const bool whitespace = character == '\r' || character == '\n' || character == '\t';
        summary += whitespace ? ' ' : character;
    }
    return std::string(truncate_utf8(summary, max_bytes));
}

// One heartbeat line of the ladder, without its line break:
//
//   GNFS_E2E_HEARTBEAT elapsed=<seconds> phase=<stage> progress=<percent>% last_log=<summary>
//
// `progress` is the phase_progress value of the latest progress event. A value
// outside 0.0 through 1.0, which includes the -1.0 of an event that estimated
// nothing, prints `-`, and so do an empty `stage` and an empty `last_log`.
[[nodiscard]] inline std::string heartbeat_line(long long elapsed_seconds, std::string_view stage,
                                                double progress, std::string_view last_log) {
    std::string line = "GNFS_E2E_HEARTBEAT elapsed=";
    line += std::to_string(elapsed_seconds);
    line += " phase=";
    if (stage.empty()) {
        line += '-';
    } else {
        line.append(stage);
    }
    line += " progress=";
    if (progress >= 0.0 && progress <= 1.0) {
        line += std::to_string(static_cast<long long>(100.0 * progress));
        line += '%';
    } else {
        line += '-';
    }
    line += " last_log=";
    if (last_log.empty()) {
        line += '-';
    } else {
        line.append(last_log);
    }
    return line;
}

} // namespace gnfs::tests::support
