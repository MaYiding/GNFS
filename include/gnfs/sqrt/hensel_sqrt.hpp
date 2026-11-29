#pragma once

#include "../core/integer.hpp"
#include "../core/polynomial_context.hpp"
#include "../util/bit_intrin.hpp"
#include "../util/joined_worker_group.hpp"
#include "../util/primes.hpp"
#include "hensel_parallel.hpp"
#include "modular_poly.hpp"
#include "number_field.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

// ─── BACKLOG P3 DEBT — Hensel verbose 编译期裁剪 ──────────────────────────
// 大部分诊断 std::cerr 路径运行时已被 config_.verbose 门控,默认 verbose=false
// 时分支不进入。但编译期仍生成代码占用 ~kB binary 体积。定义
// GNFS_HENSEL_NO_VERBOSE 即可在 release 构建中完全裁剪这些块。
// 默认行为不变 (与原 if(config_.verbose) 等价)。
#ifndef GNFS_HENSEL_NO_VERBOSE
#define HENSEL_VERBOSE(stmt)                                                                       \
    do {                                                                                           \
        if (config_.verbose) {                                                                     \
            stmt;                                                                                  \
        }                                                                                          \
    } while (0)
#else
#define HENSEL_VERBOSE(stmt) ((void)0)
#endif

namespace gnfs::sqrt {

using core::Integer;
using core::PolynomialContext;

/// Hensel lifting algebraic square root
///
/// Computes algebraic sqrt by:
/// 1. Finding sqrt mod (f, p) for inert primes p
/// 2. Hensel lifting to mod (f, p^{2^k}) until precision suffices
/// 3. Clearing coefficient denominators and reconstructing by centering or CRT
/// 4. Evaluating at m mod N and removing the scale and derivative factors
class HenselSqrt {
public:
    struct Config {
        uint64_t prime_start = 1000;     // Starting prime search
        size_t extra_precision = 200;    // Extra bits of precision beyond estimate
        uint64_t cached_inert_prime = 0; // Optional hint, validated for the current number field
        bool verbose = false;
    };

    /// Work bound below which a level of the product tree stays on the calling
    /// thread. compute_product_mod_tree states the estimate it applies to.
    ///
    /// The value is an order-of-magnitude choice, not a benchmark. Below the
    /// bound a level has at most 4096 pairs of one-limb coefficients, and a
    /// node with such coefficients costs on the order of a microsecond, so the
    /// level stays within a few milliseconds on one thread. Longer
    /// coefficients admit proportionally fewer pairs; their multiplications
    /// are dearer, but not enough to lift the level above that range at the
    /// sizes a tree meets. Launching and joining a worker group of a few
    /// threads costs on the order of a tenth of a millisecond, so a level
    /// below the bound gains little from workers.
    static constexpr size_t PRODUCT_TREE_SERIAL_WORK_BITS = size_t{1} << 18;
    /// Smallest bit length that sizes a node of the product tree. A node with
    /// short coefficients pays its allocations and calls whatever the values
    /// are, which is the cost of a one-limb coefficient.
    static constexpr size_t PRODUCT_TREE_MIN_NODE_BITS = 64;

    HenselSqrt() = default;
    explicit HenselSqrt(const Config& config) : config_(config) {}

    /// Get the inert prime found/used during the last compute() call
    [[nodiscard]] uint64_t last_inert_prime() const noexcept {
        return last_inert_prime_;
    }

    /// True if CRT exhausted all sign choices with denominator recovery available.
    /// This records a failed bounded search, not a proof that the product is nonsquare.
    [[nodiscard]] bool was_crt_sign_exhausted() const noexcept {
        return crt_sign_exhausted_;
    }

    /// Compute algebraic square root value (mod N)
    ///
    /// Uses multi-prime CRT (Nguyen 2004) for large inputs:
    /// compute sqrt(P·f'(α)²) independently mod many small primes,
    /// then reconstruct via CRT. Falls back to Hensel lifting for small inputs
    /// or if CRT fails.
    [[nodiscard]] std::optional<Integer>
    compute(const std::vector<std::pair<int64_t, uint64_t>>& ab_pairs,
            const NumberField& nf) const {

        crt_sign_exhausted_ = false;
        last_inert_prime_ = 0;
        if (ab_pairs.empty())
            return Integer(1);
        auto t0_compute = std::chrono::steady_clock::now();

        const Integer& n = nf.n();

        // Estimate required precision for the sqrt coefficients
        double target_bits = estimate_target_bits(ab_pairs, nf);

        // Pre-compute verification product P(m) = ∏(a_i - b_i*m) mod N
        Integer product_at_m = compute_product_at_m(ab_pairs, nf);

        // Compute f'(m) mod N and its inverse
        Integer f_prime_m = evaluate_f_derivative_at_m(nf);
        Integer f_prime_m_inv;
        {
            int ok = mpz_invert(f_prime_m_inv.get_mpz(), f_prime_m.get_mpz(), n.get_mpz());
            if (!ok) {
                if (config_.verbose) {
                    std::cerr << "[Hensel] f'(m) not invertible mod N\n";
                }
                return std::nullopt;
            }
        }

        // For non-monic f, S = beta*f'(alpha) can have rational coefficients.
        // Recover D*S instead, where D = |c_d|^q clears those denominators.
        const auto exponent = denominator_exponent(ab_pairs, nf);
        if (!exponent)
            return std::nullopt;
        size_t recovery_exponent = *exponent;
        bool integral_recovery_available = true;
        if (recovery_exponent != 0) {
            const Integer denominator = denominator_mod(nf, recovery_exponent, n);
            Integer denominator_inv;
            if (mpz_invert(denominator_inv.get_mpz(), denominator.get_mpz(), n.get_mpz())) {
                f_prime_m_inv *= denominator_inv;
                f_prime_m_inv %= n;
                target_bits +=
                    static_cast<double>(recovery_exponent) * log2_abs(nf.coeff(nf.degree()));
            } else {
                // Some products already have integral S even when c_d is not
                // a unit modulo N. Preserve that existing recovery path.
                recovery_exponent = 0;
                integral_recovery_available = false;
                HENSEL_VERBOSE(std::cerr << "[Hensel] Denominator not invertible mod N; "
                                            "trying unscaled recovery\n");
            }
        }

        // Nguyen hybrid: K small primes + Hensel lift each + CRT + small sign search
        // For small inputs (<100 factors), single-prime Hensel is fast enough.
        // Retry Nguyen with doubled precision before falling back to slow single-prime.
        if (ab_pairs.size() >= 100) {
            double nguyen_target = target_bits;
            // Time of the three stages of the hybrid, summed over its attempts.
            ComputeBreakdown breakdown;
            for (int nguyen_attempt = 0; nguyen_attempt < 3; ++nguyen_attempt) {
                auto result = compute_nguyen_hybrid(ab_pairs, nf, nguyen_target, product_at_m,
                                                    recovery_exponent, f_prime_m_inv, &breakdown);
                if (result) {
                    if (config_.verbose) {
                        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - t0_compute)
                                      .count();
                        std::cerr << "[Hensel] compute() total: " << ms << "ms\n";
                        // ComputeBreakdown states the boundaries of the three
                        // stages; their sum leaves the rest of the total.
                        std::cerr << "[Hensel] compute() breakdown: product_tree="
                                  << breakdown.product_tree_ms << "ms lifts=" << breakdown.lift_ms
                                  << "ms combine=" << breakdown.combine_ms << "ms\n";
                    }
                    return result;
                }
                if (crt_sign_exhausted_ && integral_recovery_available) {
                    // The 2^(K-1) sign search failed at the estimated precision.
                    // Stop this bounded recovery attempt only when coefficient
                    // denominators are covered by the reconstruction scheme.
                    if (config_.verbose) {
                        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - t0_compute)
                                      .count();
                        std::cerr << "[Nguyen] CRT sign search exhausted (" << ms << "ms)\n";
                    }
                    return std::nullopt;
                }
                // An unscaled fallback can still have rational coefficients.
                // Do not let its CRT failure suppress the remaining methods.
                crt_sign_exhausted_ = false;
                // Double precision for next Nguyen attempt
                nguyen_target *= 2.0;
                if (config_.verbose) {
                    std::cerr << "[Nguyen] Attempt " << nguyen_attempt
                              << " failed, retrying with target="
                              << static_cast<size_t>(nguyen_target) << " bits\n";
                }
            }
            if (config_.verbose) {
                std::cerr << "[Nguyen] All Nguyen attempts exhausted, "
                             "falling back to single-prime Hensel\n";
            }
        }

        // Fallback: classic single-prime Hensel lifting (slow for large inputs)
        return compute_hensel_lifting(ab_pairs, nf, target_bits, product_at_m, recovery_exponent,
                                      f_prime_m_inv);
    }

private:
    Config config_;
    mutable uint64_t last_inert_prime_ = 0;
    mutable bool crt_sign_exhausted_ = false; // true if CRT searched all combos

    /// A sufficient denominator for beta*f'(alpha) is |c_d|^q, where
    /// q = max(0, ceil(k/2) + d - 2) and k counts nonconstant linear factors.
    /// See docs/algorithms/hensel-denominator-recovery.md for the trace-dual proof.
    [[nodiscard]] static std::optional<size_t>
    denominator_exponent(const std::vector<std::pair<int64_t, uint64_t>>& ab_pairs,
                         const NumberField& nf) {
        const uint32_t d = nf.degree();
        if (d == 0 || nf.coeff(d).is_zero())
            return std::nullopt;
        if (mpz_cmpabs_ui(nf.coeff(d).get_mpz(), 1) == 0)
            return 0;
        size_t nonconstant = 0;
        for (const auto& pair : ab_pairs)
            nonconstant += pair.second != 0;
        const size_t half = nonconstant / 2 + nonconstant % 2;
        if (d == 1)
            return half == 0 ? 0 : half - 1;
        if (half > std::numeric_limits<size_t>::max() - (d - 2))
            return std::nullopt;
        return half + d - 2;
    }

    /// Compute the scale only modulo the requested modulus. Keep the exponent
    /// in an Integer so Windows LLP64 does not truncate it to unsigned long.
    [[nodiscard]] static Integer denominator_mod(const NumberField& nf, size_t exponent,
                                                 const Integer& modulus) {
        Integer leading;
        mpz_abs(leading.get_mpz(), nf.coeff(nf.degree()).get_mpz());
        const Integer power(static_cast<unsigned long long>(exponent));
        Integer scale;
        mpz_powm(scale.get_mpz(), leading.get_mpz(), power.get_mpz(), modulus.get_mpz());
        return scale;
    }

    static void scale_recovery_coefficients(std::vector<Integer>& coeffs, const NumberField& nf,
                                            size_t exponent, const Integer& modulus) {
        if (exponent == 0)
            return;
        const Integer scale = denominator_mod(nf, exponent, modulus);
        for (auto& coefficient : coeffs) {
            coefficient *= scale;
            coefficient %= modulus;
        }
    }

    /// Compute log2(|value|) without converting its full magnitude to double.
    [[nodiscard]] static double log2_abs(const Integer& value) {
        if (value.is_zero())
            return -std::numeric_limits<double>::infinity();
        mp_exp_t exponent = 0;
        const double fraction = mpz_get_d_2exp(&exponent, value.get_mpz());
        return static_cast<double>(exponent) + std::log2(std::abs(fraction));
    }

    /// Given log2(x) and log2(y), compute log2(x + y) without forming x or y.
    [[nodiscard]] static double log2_sum(double x, double y) {
        const double zero_log = -std::numeric_limits<double>::infinity();
        if (x == zero_log)
            return y;
        if (y == zero_log)
            return x;
        const double larger = std::max(x, y);
        return larger + std::log2(1.0 + std::exp2(std::min(x, y) - larger));
    }

    /// Estimate target bits for sqrt coefficient recovery.
    ///
    /// If beta^2 is the relation product, interpolation of S = beta*f'(alpha)
    /// gives S(x) = sum_k sigma_k(beta) * f(x)/(x-alpha_k). With |alpha_k| <= R,
    /// each coefficient is bounded by d*|c_d|*(1+R)^(d-1)*max_k|sigma_k(beta)|.
    [[nodiscard]] double
    estimate_target_bits(const std::vector<std::pair<int64_t, uint64_t>>& ab_pairs,
                         const NumberField& nf) const {
        uint32_t d = nf.degree();
        const double log_leading = log2_abs(nf.coeff(d));
        // Cauchy's root bound R >= 1 + |c_i/c_d|, and the evaluation point m.
        // Keeping the bound in log space also handles coefficients and m
        // whose magnitudes exceed the finite range of double.
        double log_max_root = std::max(0.0, log2_abs(nf.m()));
        if (!nf.coeff(d).is_zero()) {
            for (uint32_t i = 0; i < d; ++i) {
                const double log_ratio = log2_abs(nf.coeff(i)) - log_leading;
                log_max_root = std::max(log_max_root, log2_sum(0.0, log_ratio));
            }
        }
        double log_bound = 0;
        for (const auto& [a, b] : ab_pairs) {
            const double zero_log = -std::numeric_limits<double>::infinity();
            const double log_a = a == 0 ? zero_log : std::log2(std::abs(static_cast<double>(a)));
            const double log_b = b == 0 ? zero_log : std::log2(static_cast<double>(b));
            log_bound += std::max(0.0, log2_sum(log_a, log_b + log_max_root));
        }
        // The interpolation bound includes |c_d|. Omitting it can exhaust
        // every CRT sign choice even when the relation product is a square.
        double log_recovery_bound = log_leading + std::log2(static_cast<double>(d));
        if (d > 1)
            log_recovery_bound += static_cast<double>(d - 1) * log2_sum(log_max_root, 0.0);

        // Keep the configured headroom and increase it with the accumulated
        // embedding bound for long dependencies.
        double adaptive_safety =
            std::max(static_cast<double>(config_.extra_precision), log_bound * 0.05);
        // Centered recovery requires a modulus greater than twice the bound.
        return log_bound / 2.0 + log_recovery_bound + 1.0 + adaptive_safety;
    }

    /// Compute ∏(a_i - b_i*m) mod N
    [[nodiscard]] static Integer
    compute_product_at_m(const std::vector<std::pair<int64_t, uint64_t>>& ab_pairs,
                         const NumberField& nf) {
        const Integer& n = nf.n();
        Integer product(1);
        // factor = a - m*b.  Use mpz_submul_ui when b fits its unsigned-long
        // operand and fall back to an Integer for full-width LLP64 values.
        Integer factor;
        Integer b_value;
        for (const auto& [a, b] : ab_pairs) {
            factor = a;
            if (b <= std::numeric_limits<unsigned long>::max()) {
                mpz_submul_ui(factor.get_mpz(), nf.m().get_mpz(), static_cast<unsigned long>(b));
            } else {
                b_value = b;
                mpz_submul(factor.get_mpz(), nf.m().get_mpz(), b_value.get_mpz());
            }
            factor %= n;
            if (factor.is_negative())
                factor += n;
            product *= factor;
            product %= n;
        }
        return product;
    }

    /// Verify Y and return it or -Y if verification passes
    [[nodiscard]] static std::optional<Integer>
    verify_and_return(const Integer& Y, const Integer& product_at_m, const Integer& n) {
        // Y² mod n via mpz_powm_ui (combines mul + mod in one op)
        Integer Y2;
        mpz_powm_ui(Y2.get_mpz(), Y.get_mpz(), 2, n.get_mpz());
        if (Y2.is_negative())
            Y2 += n;

        Integer pm_pos;
        pm_pos = product_at_m;
        if (pm_pos.is_negative())
            pm_pos += n;

        if (Y2.compare(pm_pos) == 0) {
            Integer ret;
            ret = Y;
            return ret;
        }

        // Check -Y
        Integer neg_Y;
        neg_Y = n;
        neg_Y -= Y;
        Integer neg_Y2;
        neg_Y2 = neg_Y;
        neg_Y2 *= neg_Y;
        neg_Y2 %= n;
        if (neg_Y2.is_negative())
            neg_Y2 += n;

        if (neg_Y2.compare(pm_pos) == 0)
            return neg_Y;

        return std::nullopt;
    }

    // ========================================================================
    // Nguyen Hybrid: K small primes + Hensel lift + CRT + small sign search
    // ========================================================================

    /// Find multiple small inert primes for Nguyen hybrid
    [[nodiscard]] std::vector<uint64_t> find_inert_primes(const NumberField& nf,
                                                          size_t count) const {
        std::vector<uint64_t> primes;
        primes.reserve(count);
        uint64_t p = std::max(config_.prime_start, uint64_t(2));
        for (size_t att = 0; primes.size() < count && att < 100000; ++att) {
            p = next_prime(p);
            if (p == 0 || p > std::numeric_limits<uint32_t>::max())
                break;
            auto f_mod = get_f_mod_p(nf, p);
            if (f_mod.back() == 0)
                continue;
            if (ModularPoly::is_irreducible(f_mod, p)) {
                primes.push_back(p);
            }
        }
        return primes;
    }

    /// Core Hensel lift for one prime: given sqrt mod p, lift to mod p^{2^num_lifts}
    /// Returns d Integer coefficients of the lifted sqrt, plus the final modulus.
    struct LiftResult {
        std::vector<Integer> coeffs; // sqrt coefficients mod modulus
        Integer modulus;             // p^{2^num_lifts}
        bool ok = false;
    };

    /// Adds the wall-clock time of the rest of its scope, in whole
    /// milliseconds, to `*milliseconds` when the scope ends. A null pointer
    /// leaves the scope untimed.
    class ScopedMilliseconds final {
    public:
        explicit ScopedMilliseconds(long long* milliseconds) noexcept
            : milliseconds_(milliseconds), start_(std::chrono::steady_clock::now()) {}
        ScopedMilliseconds(const ScopedMilliseconds&) = delete;
        ScopedMilliseconds& operator=(const ScopedMilliseconds&) = delete;
        ~ScopedMilliseconds() {
            if (milliseconds_ != nullptr) {
                *milliseconds_ += std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - start_)
                                      .count();
            }
        }

    private:
        long long* milliseconds_;
        std::chrono::steady_clock::time_point start_;
    };

    /// Wall-clock time of the two halves of one prime's lift, for the verbose
    /// breakdown of compute(). `product_tree_ms` is the balanced product tree
    /// of the relations at the final precision; `lift_ms` is everything in
    /// hensel_lift_single_prime after that tree up to its return: the product
    /// times f'(x)^2, the Newton iterations, and the early invariant checks.
    struct LiftTimings {
        long long product_tree_ms = 0;
        long long lift_ms = 0;
    };

    /// Core Hensel lift for one prime: given sqrt mod p, lift to mod p^{2^num_lifts}
    /// Returns d Integer coefficients of the lifted sqrt, plus the final modulus.
    /// `timings`, when set, receives the time of the two halves; a lift that
    /// returns before its tree reports nothing.
    [[nodiscard]] LiftResult
    hensel_lift_single_prime(uint64_t p, const std::vector<std::pair<int64_t, uint64_t>>& ab_pairs,
                             const NumberField& nf, size_t num_lifts, size_t max_threads = 0,
                             LiftTimings* timings = nullptr) const {

        uint32_t d = nf.degree();
        LiftResult result;

        // Compute sqrt mod (f, p) using fast ModularPoly
        auto f_mod_p = get_f_mod_p(nf, p);
        ModularPoly product_mod_p(1);
        for (const auto& [a, b] : ab_pairs) {
            std::vector<uint64_t> cs(2);
            int64_t am = a % static_cast<int64_t>(p);
            if (am < 0)
                am += static_cast<int64_t>(p);
            cs[0] = static_cast<uint64_t>(am);
            cs[1] = (p - (b % p)) % p;
            product_mod_p = ModularPoly::mul(product_mod_p, ModularPoly(std::move(cs)), f_mod_p, p);
        }
        if (product_mod_p.is_zero()) {
            HENSEL_VERBOSE(std::cerr << "[Hensel-lift] p=" << p << " product is zero\n");
            return result;
        }

        // Multiply by f'(α)² mod (f, p)
        auto f_prime_mod_p_vec = compute_f_derivative_mod_p(nf, p);
        auto f_prime_poly = ModularPoly(f_prime_mod_p_vec);
        auto fp2 = ModularPoly::mul(f_prime_poly, f_prime_poly, f_mod_p, p);
        product_mod_p = ModularPoly::mul(product_mod_p, fp2, f_mod_p, p);

        if (!ModularPoly::is_square(product_mod_p, f_mod_p, p)) {
            HENSEL_VERBOSE(std::cerr << "[Hensel-lift] p=" << p << " product*f'^2 not square\n");
            return result;
        }
        auto sqrt_mp = ModularPoly::sqrt_tonelli_shanks(product_mod_p, f_mod_p, p);
        if (sqrt_mp.is_zero() && !product_mod_p.is_zero()) {
            HENSEL_VERBOSE(std::cerr << "[Hensel-lift] p=" << p
                                     << " Tonelli-Shanks returned zero\n");
            return result;
        }

        // Convert to Integer polynomial S
        std::vector<Integer> S(d);
        for (uint32_t i = 0; i < d; ++i) {
            S[i] = static_cast<uint64_t>(
                (i <= static_cast<uint32_t>(sqrt_mp.degree())) ? sqrt_mp.coeff(i) : 0);
        }

        if (num_lifts == 0) {
            result.coeffs = std::move(S);
            result.modulus = static_cast<int64_t>(p); // mpz_set_si direct
            result.ok = true;
            return result;
        }

        // Get f polynomial
        // v22: 直接 assign (mpz_set on default-init buffer) 替代 clone() (mpz_init_set)
        std::vector<Integer> f_int(d + 1);
        for (uint32_t i = 0; i <= d; ++i)
            f_int[i] = nf.coeff(i);

        Integer modulus(static_cast<int64_t>(p));

        // Compute T₀ = (2·S₀)^{-1} mod (f, p) using Fermat
        std::vector<Integer> T(d);
        {
            std::vector<uint64_t> two_s_mod(d);
            for (uint32_t i = 0; i < d; ++i) {
                uint64_t si = S[i].to_uint64();
                two_s_mod[i] = (2 * si) % p;
            }
            Integer q_minus_2;
            mpz_ui_pow_ui(q_minus_2.get_mpz(), p, d);
            q_minus_2 -= int64_t(2);
            auto inv_mp = ModularPoly::power(ModularPoly(two_s_mod), q_minus_2, f_mod_p, p);
            for (uint32_t i = 0; i < d; ++i) {
                uint64_t cv = (i <= static_cast<uint32_t>(inv_mp.degree())) ? inv_mp.coeff(i) : 0;
                T[i] = uint64_t(cv); // operator=(uint64_t) direct
            }
        }

        // Pre-compute product at final precision (once)
        // v22: temp 复用 across num_lifts iter (mpz_set)
        Integer final_mod(static_cast<int64_t>(p));
        Integer temp_buf;
        for (size_t i = 0; i < num_lifts; ++i) {
            temp_buf = final_mod;
            final_mod *= temp_buf;
        }

        // The product is a balanced tree; under verbose it reports its time and levels.
        bool verbose = false;
        HENSEL_VERBOSE(verbose = true);
        ProductTreeStats tree_stats;
        auto P_final = compute_product_mod_parallel(ab_pairs, f_int, d, final_mod, verbose,
                                                    max_threads, &tree_stats);
        if (timings) {
            timings->product_tree_ms += tree_stats.ms;
        }
        // Everything after the tree up to the return is the lift half: the
        // product times f'(x)^2, the Newton iterations, and their checks.
        ScopedMilliseconds lift_timer(timings ? &timings->lift_ms : nullptr);

        // Multiply P by f'(x)^2
        auto f_prime_int = compute_f_derivative_int(f_int, d);
        auto fli_final = compute_f_lead_inv(f_int, d, final_mod);
        auto f_prime_sq = poly_mul_mod(f_prime_int, f_prime_int, f_int, d, final_mod, fli_final);
        P_final = poly_mul_mod(P_final, f_prime_sq, f_int, d, final_mod, fli_final);

        // Newton iteration: S_{k+1} = S_k + T_k · (P - S_k²), T_{k+1} = T_k · (2 - 2S_{k+1}·T_k)
        // v22: new_modulus 复用 across lift iter
        Integer new_modulus;
        for (size_t lift = 0; lift < num_lifts; ++lift) {
            new_modulus = modulus;
            new_modulus *= modulus;

            auto fli = compute_f_lead_inv(f_int, d, new_modulus);

            std::vector<Integer> P(d);
            for (uint32_t i = 0; i < d; ++i) {
                // v22: 直接 assign (mpz_set on default-init buffer) 替代 clone() (mpz_init_set)
                P[i] = P_final[i];
                P[i] %= new_modulus;
            }

            auto S2 = poly_mul_mod(S, S, f_int, d, new_modulus, fli);
            auto residual = poly_sub_mod(P, S2, new_modulus);
            auto correction = poly_mul_mod(T, residual, f_int, d, new_modulus, fli);

            for (uint32_t i = 0; i < d; ++i) {
                S[i] += correction[i];
                S[i] %= new_modulus;
                if (S[i].is_negative())
                    S[i] += new_modulus;
            }

            // Update T — mpz_mul_2exp = bit shift, fastest power-of-2 multiply
            std::vector<Integer> two_S_prime(d);
            for (uint32_t i = 0; i < d; ++i) {
                mpz_mul_2exp(two_S_prime[i].get_mpz(), S[i].get_mpz(), 1);
                two_S_prime[i] %= new_modulus;
            }
            auto two_S_T = poly_mul_mod(two_S_prime, T, f_int, d, new_modulus, fli);

            std::vector<Integer> factor(d);
            factor[0] = int64_t(2);
            factor[0] -= two_S_T[0];
            factor[0] %= new_modulus;
            if (factor[0].is_negative())
                factor[0] += new_modulus;
            for (uint32_t i = 1; i < d; ++i) {
                factor[i] = two_S_T[i];
                factor[i].negate();
                factor[i] %= new_modulus;
                if (factor[i].is_negative())
                    factor[i] += new_modulus;
            }
            T = poly_mul_mod(T, factor, f_int, d, new_modulus, fli);
            modulus = std::move(new_modulus);

            // Early invariant check at first 2 lifts to bail fast on divergence
            if (lift <= 1) {
                auto S2_early = poly_mul_mod(S, S, f_int, d, modulus, fli);
                bool early_ok = true;
                Integer p_i; // 复用 buffer (d 次 iter 节省 d-1 allocs)
                for (uint32_t i = 0; i < d; ++i) {
                    p_i = P_final[i];
                    p_i %= modulus;
                    if (S2_early[i].compare(p_i) != 0) {
                        early_ok = false;
                        break;
                    }
                }
                if (!early_ok) {
                    if (config_.verbose) {
                        std::cerr << "[Hensel-lift] p=" << p << " early invariant FAILED at lift "
                                  << lift << "\n";
                    }
                    result.ok = false;
                    return result;
                }
            }
        }

        result.coeffs = std::move(S);
        result.modulus = std::move(modulus);
        result.ok = true;
        return result;
    }

    /// Wall-clock time of the three stages of one Nguyen hybrid call, summed
    /// over its primes, for the verbose breakdown of compute():
    /// - product_tree_ms: the product trees of the K primes (LiftTimings);
    /// - lift_ms: the rest of each prime's lift after its tree (LiftTimings);
    /// - combine_ms: the CRT over the primes with the sign search, from the
    ///   scaling of the lifted slots to the return.
    /// The remainder of compute() lies in none of them: its own pre-checks, the
    /// search for inert primes, and the start of each lift before its tree. A
    /// lift that fails before its tree contributes nothing either. With
    /// GNFS_SQRT_HENSEL_THREADS >= 2 the lifts run concurrently, so the sum of
    /// the first two can exceed the wall time of the dispatch.
    struct ComputeBreakdown {
        long long product_tree_ms = 0;
        long long lift_ms = 0;
        long long combine_ms = 0;
    };

    /// Nguyen hybrid: K small primes + Hensel lift each + CRT + 2^(K-1) sign search
    /// `breakdown`, when set, receives the time of the three stages on top of
    /// what earlier calls added to it.
    [[nodiscard]] std::optional<Integer>
    compute_nguyen_hybrid(const std::vector<std::pair<int64_t, uint64_t>>& ab_pairs,
                          const NumberField& nf, double target_bits, const Integer& product_at_m,
                          size_t recovery_exponent, const Integer& recovery_inverse,
                          ComputeBreakdown* breakdown = nullptr) const {

        uint32_t d = nf.degree();
        const Integer& n = nf.n();
        auto t0 = std::chrono::steady_clock::now();

        // Choose K: balance lift speed vs sign combo count.
        // K = number of inert primes for CRT. Sign combos = 2^(K-1).
        //
        // v19 重启 K=3 调研 (BACKLOG P1 DEFERRED):
        // 历史 Session 78 K=3 用 target_bits/K + 100 失败。分析:
        //   总 M 比特 = K · per_prime = target + K·100;K=3 仅 100 bit safety
        //   超过 target,但 target_bits 估算可能差 ~200 bit (大类群、复杂
        //   relation set),且 lift 重试也吃 safety。
        // 修复: per-prime safety 从 +100 提到 +200。总 safety: K·200。
        // 代价: 每 prime 多 lift 一轮 (~30% 单 prime lift 时间)。
        // 收益: K=3 给 4 sign combos vs K=2 的 2,但更重要的是 per-prime
        // bits 减少 (target/3 vs target/2) 让 lift 总开销下降。
        const size_t K = 3;

        // Find extra inert primes for retry on lift failure
        const size_t extra = 5;
        auto all_inert = find_inert_primes(nf, K + extra);
        if (all_inert.size() < K) {
            HENSEL_VERBOSE(std::cerr << "[Nguyen] Insufficient inert primes\n");
            return std::nullopt;
        }
        // Use first K as initial set
        std::vector<uint64_t> inert_primes(all_inert.begin(), all_inert.begin() + K);

        // Compute how many lifts each prime needs
        // After num_lifts doublings: precision = p^{2^num_lifts} ≈ 2^{log2(p) * 2^num_lifts}
        // Target per prime: target_bits/K + per-prime safety (v19: +200,见上方 K=3 注释)
        double per_prime_bits = target_bits / K + 200;
        std::vector<size_t> lifts_per_prime(K);
        for (size_t i = 0; i < K; ++i) {
            double log_p = std::log2(static_cast<double>(inert_primes[i]));
            size_t num_lifts = 0;
            double cur = log_p;
            while (cur < per_prime_bits) {
                cur *= 2;
                ++num_lifts;
            }
            lifts_per_prime[i] = num_lifts;
        }

        if (config_.verbose) {
            auto ms_find = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - t0)
                               .count();
            std::cerr << "[Nguyen] " << K << " primes (";
            for (size_t i = 0; i < K; ++i)
                std::cerr << (i ? "," : "") << inert_primes[i];
            std::cerr << ") target=" << static_cast<size_t>(target_bits)
                      << " bits, per_prime=" << static_cast<size_t>(per_prime_bits)
                      << " bits, lifts=[";
            for (size_t i = 0; i < K; ++i)
                std::cerr << (i ? "," : "") << lifts_per_prime[i];
            std::cerr << "] found in " << ms_find << "ms\n";
        }

        // ---- Step 1: Hensel lift for each prime (env-gated parallelization) ----
        //
        // GNFS_SQRT_HENSEL_THREADS (default 1) controls outer-loop parallelism.
        //   1: sequential per-slot loop, zero ThreadPool overhead (default)
        //   N>=2: K slots dispatched to a pool of min(N, K) workers
        //
        // Inner-thread budget for hensel_lift_single_prime must avoid
        // oversubscription: outer * inner <= hw_cores.  When outer==1 we hand
        // the full hw budget to the inner (parallel product/poly_mul_mod);
        // when outer>=K we cap inner to hw/K.
        unsigned hw = std::thread::hardware_concurrency();
        const size_t outer_threads = gnfs::sqrt::sqrt_hensel_threads();
        const size_t outer_eff = (outer_threads < K) ? outer_threads : K;
        const size_t hw_safe = static_cast<size_t>(hw > 0 ? hw : 4);
        const size_t inner_threads = std::max(size_t(1), hw_safe / std::max(size_t(1), outer_eff));

        std::vector<LiftResult> lifted(K);
        // The timings of slot i are written by the lift of slot i alone.
        std::vector<LiftTimings> lift_timings(K);
        size_t next_spare = K; // index into all_inert for replacement primes
        // Adds the time that the lifts recorded so far to the breakdown.
        const auto accumulate_lift_timings = [&]() {
            if (breakdown == nullptr) {
                return;
            }
            for (const LiftTimings& timings : lift_timings) {
                breakdown->product_tree_ms += timings.product_tree_ms;
                breakdown->lift_ms += timings.lift_ms;
            }
        };

        // Initial lift dispatch — env-gated dispatcher (sequential when N==1).
        gnfs::sqrt::parallel_hensel_lift<LiftResult>(
            std::span<LiftResult>(lifted.data(), K), [&](LiftResult& slot, std::size_t i) {
                slot = hensel_lift_single_prime(inert_primes[i], ab_pairs, nf, lifts_per_prime[i],
                                                inner_threads, &lift_timings[i]);
            });

        // Retry failed primes with replacements (sequential, one at a time)
        for (size_t i = 0; i < K; ++i) {
            while (!lifted[i].ok && next_spare < all_inert.size()) {
                if (config_.verbose) {
                    std::cerr << "[Nguyen] Lift failed for prime " << inert_primes[i]
                              << ", replacing with " << all_inert[next_spare] << "\n";
                }
                inert_primes[i] = all_inert[next_spare++];
                // Recompute lifts for replacement prime
                double log_p = std::log2(static_cast<double>(inert_primes[i]));
                size_t nl = 0;
                double cur = log_p;
                while (cur < per_prime_bits) {
                    cur *= 2;
                    ++nl;
                }
                lifts_per_prime[i] = nl;
                // Use all threads for single retry (no contention)
                lifted[i] = hensel_lift_single_prime(
                    inert_primes[i], ab_pairs, nf, lifts_per_prime[i],
                    static_cast<size_t>(hw > 0 ? hw : 4), &lift_timings[i]);
            }
            if (!lifted[i].ok) {
                if (config_.verbose)
                    std::cerr << "[Nguyen] All replacement primes exhausted for slot " << i << "\n";
                accumulate_lift_timings();
                return std::nullopt;
            }
        }

        if (config_.verbose) {
            auto ms_lift = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - t0)
                               .count();
            std::cerr << "[Nguyen] All " << K << " lifts OK (" << lifted[0].modulus.bit_length()
                      << "-" << lifted.back().modulus.bit_length() << " bit moduli) [" << ms_lift
                      << "ms total]\n";
        }

        accumulate_lift_timings();
        // Scale every completed slot, including replacement primes, before
        // constructing CRT residues, sign deltas, or cached evaluations.
        // From the scaling to the return, the work combines the primes: the
        // CRT and the sign search.
        ScopedMilliseconds combine_timer(breakdown ? &breakdown->combine_ms : nullptr);
        for (auto& slot : lifted)
            scale_recovery_coefficients(slot.coeffs, nf, recovery_exponent, slot.modulus);

        // ---- Step 2: CRT combine + sign search ----
        // M = product of all per-prime moduli
        Integer M(1);
        for (size_t i = 0; i < K; ++i)
            M *= lifted[i].modulus;

        // CRT basis: e_i = (M/m_i) * (M/m_i)^{-1} mod m_i
        std::vector<Integer> basis(K);
        for (size_t i = 0; i < K; ++i) {
            Integer Mi;
            mpz_divexact(Mi.get_mpz(), M.get_mpz(), lifted[i].modulus.get_mpz());
            Integer Mi_inv;
            mpz_invert(Mi_inv.get_mpz(), Mi.get_mpz(), lifted[i].modulus.get_mpz());
            basis[i] = Mi;
            basis[i] *= Mi_inv;
            basis[i] %= M;
        }

        // Initial CRT with all-positive signs (crt_val[j] already 0 from default ctor)
        // mpz_addmul: crt_val[j] += lifted[i].coeffs[j] * basis[i] (fused FMA)
        std::vector<Integer> crt_val(d);
        for (uint32_t j = 0; j < d; ++j) {
            for (size_t i = 0; i < K; ++i) {
                mpz_addmul(crt_val[j].get_mpz(), lifted[i].coeffs[j].get_mpz(), basis[i].get_mpz());
            }
            crt_val[j] %= M;
        }

        // Pre-compute delta[i][j] = (m_i - 2*s_{i,j}) * basis_i mod M
        // Direct GMP: ts = 2 * coeffs[j] (bit shift); v = modulus - ts
        std::vector<std::vector<Integer>> delta(K);
        Integer ts;
        for (size_t i = 0; i < K; ++i) {
            delta[i].reserve(d);
            for (uint32_t j = 0; j < d; ++j) {
                mpz_mul_2exp(ts.get_mpz(), lifted[i].coeffs[j].get_mpz(), 1); // ts = 2*coeffs[j]
                Integer v;
                mpz_sub(v.get_mpz(), lifted[i].modulus.get_mpz(), ts.get_mpz()); // v = m - ts
                v *= basis[i];
                v %= M;
                if (v.is_negative())
                    v += M;
                delta[i].push_back(std::move(v));
            }
        }

        // m^j mod N (v22: mpw[j] = mpow[j-1] mpz_set)
        std::vector<Integer> mpow(d);
        mpow[0] = int64_t(1); // mpz_set_si on default-init slot
        for (uint32_t j = 1; j < d; ++j) {
            mpz_mul(mpow[j].get_mpz(), mpow[j - 1].get_mpz(), nf.m().get_mpz());
            mpow[j] %= n;
        }

        // Mhalf = M/2 via bit shift; M_mod_N = M mod n via direct mpz_mod
        Integer Mhalf;
        mpz_tdiv_q_2exp(Mhalf.get_mpz(), M.get_mpz(), 1);
        Integer M_mod_N;
        mpz_mod(M_mod_N.get_mpz(), M.get_mpz(), n.get_mpz());

        // Incremental mod-N values for fast verification (v22: mpz_set)
        std::vector<Integer> crt_mod_N(d);
        for (uint32_t j = 0; j < d; ++j) {
            crt_mod_N[j] = crt_val[j];
            crt_mod_N[j] %= n;
        }

        std::vector<std::vector<Integer>> delta_mod_N(K);
        for (size_t i = 0; i < K; ++i) {
            delta_mod_N[i].resize(d);
            for (uint32_t j = 0; j < d; ++j) {
                delta_mod_N[i][j] = delta[i][j];
                delta_mod_N[i][j] %= n;
            }
        }

        // Verification lambda
        // v22: val/c 复用 enclosing scope buffer (try_verify 在 Hensel 路径
        // 调用 2^(K-1)=4 次, 但每次 d 个 inner iter, 节省 d allocs per call)
        Integer val_buf;
        Integer c_buf;
        auto try_verify = [&]() -> std::optional<Integer> {
            val_buf = int64_t(0); // mpz_set_si direct
            for (uint32_t j = 0; j < d; ++j) {
                c_buf = crt_mod_N[j];
                if (crt_val[j].compare(Mhalf) > 0)
                    c_buf -= M_mod_N;
                c_buf %= n;
                if (c_buf.is_negative())
                    c_buf += n;
                // val_buf += c_buf * mpow[j] via fused FMA
                mpz_addmul(val_buf.get_mpz(), c_buf.get_mpz(), mpow[j].get_mpz());
                val_buf %= n; // intermediate reduction — avoid d·N² growth
            }
            if (val_buf.is_negative())
                val_buf += n;
            val_buf *= recovery_inverse;
            val_buf %= n;
            if (val_buf.is_negative())
                val_buf += n;
            return verify_and_return(val_buf, product_at_m, n);
        };

        // Try all-positive
        auto result = try_verify();
        if (result) {
            HENSEL_VERBOSE(std::cerr << "[Nguyen] Verified at combo 0\n");
            return result;
        }

        // Gray code over K-1 primes (fix prime 0 as +)
        std::vector<bool> sgn(K, true);
        uint32_t total = 1u << (K - 1);

        for (uint32_t step = 1; step < total; ++step) {
            uint32_t flip = static_cast<uint32_t>(gnfs::util::ctz32(step)) + 1;

            if (sgn[flip]) {
                for (uint32_t j = 0; j < d; ++j) {
                    crt_val[j] += delta[flip][j];
                    bool overflow = (crt_val[j].compare(M) >= 0);
                    if (overflow)
                        crt_val[j] -= M;
                    crt_mod_N[j] += delta_mod_N[flip][j];
                    if (overflow)
                        crt_mod_N[j] -= M_mod_N;
                    crt_mod_N[j] %= n;
                    if (crt_mod_N[j].is_negative())
                        crt_mod_N[j] += n;
                }
                sgn[flip] = false;
            } else {
                for (uint32_t j = 0; j < d; ++j) {
                    crt_val[j] -= delta[flip][j];
                    bool underflow = crt_val[j].is_negative();
                    if (underflow)
                        crt_val[j] += M;
                    crt_mod_N[j] -= delta_mod_N[flip][j];
                    if (underflow)
                        crt_mod_N[j] += M_mod_N;
                    crt_mod_N[j] %= n;
                    if (crt_mod_N[j].is_negative())
                        crt_mod_N[j] += n;
                }
                sgn[flip] = true;
            }

            result = try_verify();
            if (result) {
                if (config_.verbose) {
                    std::cerr << "[Nguyen] Verified at combo " << step << "/" << total << "\n";
                }
                return result;
            }
        }

        if (config_.verbose) {
            std::cerr << "[Nguyen] No valid sign combo in " << total << " tried\n";
        }
        crt_sign_exhausted_ = true;
        return std::nullopt;
    }

    // ========================================================================
    // Classic Hensel lifting fallback
    // ========================================================================

    /// Classic Hensel lifting approach (fallback for small inputs or CRT failure)
    [[nodiscard]] std::optional<Integer>
    compute_hensel_lifting(const std::vector<std::pair<int64_t, uint64_t>>& ab_pairs,
                           const NumberField& nf, double target_bits, const Integer& product_at_m,
                           size_t recovery_exponent, const Integer& recovery_inverse) const {

        uint32_t d = nf.degree();
        const Integer& n = nf.n();

        // Newton lifting needs an odd field characteristic and a nonzero product.
        // Treat a stale or malformed cache entry as a hint that missed.
        last_inert_prime_ = 0;
        uint64_t p = config_.cached_inert_prime;
        if (!is_usable_inert_prime(nf, p))
            p = 0;
        uint64_t search_after = config_.prime_start;
        std::vector<uint64_t> f_mod_p;
        ModularPoly product_mod_p;
        constexpr size_t max_prime_attempts = 8;
        bool have_nonzero_product = false;
        for (size_t prime_attempt = 0; prime_attempt < max_prime_attempts; ++prime_attempt) {
            if (p == 0)
                p = find_inert_prime(nf, search_after);
            if (p == 0)
                return std::nullopt;

            f_mod_p = get_f_mod_p(nf, p);
            product_mod_p = ModularPoly(1);
            for (const auto& [a, b] : ab_pairs) {
                std::vector<uint64_t> cs(2);
                int64_t am = a % static_cast<int64_t>(p);
                if (am < 0)
                    am += static_cast<int64_t>(p);
                cs[0] = static_cast<uint64_t>(am);
                cs[1] = (p - (b % p)) % p;
                product_mod_p =
                    ModularPoly::mul(product_mod_p, ModularPoly(std::move(cs)), f_mod_p, p);
            }
            if (!product_mod_p.is_zero()) {
                have_nonzero_product = true;
                break;
            }
            HENSEL_VERBOSE(std::cerr << "[Hensel] Product vanishes at prime " << p
                                     << "; trying another prime\n");
            search_after = std::max(search_after, p);
            p = 0;
        }
        if (!have_nonzero_product)
            return std::nullopt;
        last_inert_prime_ = p;

        if (!ModularPoly::is_square(product_mod_p, f_mod_p, p))
            return std::nullopt;
        auto sqrt_mod_p = ModularPoly::sqrt_tonelli_shanks(product_mod_p, f_mod_p, p);

        // Verify initial sqrt: sqrt^2 ≡ product mod (f, p)
        if (config_.verbose) {
            auto check = ModularPoly::mul(sqrt_mod_p, sqrt_mod_p, f_mod_p, p);
            bool init_ok = true;
            for (int i = 0; i <= std::max(check.degree(), product_mod_p.degree()); ++i) {
                const size_t coeff_idx = static_cast<size_t>(i);
                if (check.coeff(coeff_idx) != product_mod_p.coeff(coeff_idx)) {
                    init_ok = false;
                    std::cerr << "[Hensel] INITIAL sqrt verification FAILED at coeff " << i
                              << ": got " << check.coeff(coeff_idx) << " expected "
                              << product_mod_p.coeff(coeff_idx) << " (p=" << p << ")\n";
                    break;
                }
            }
            if (init_ok) {
                std::cerr << "[Hensel] Initial sqrt verified OK (p=" << p << ")\n";
            }
        }

        // Multiply by f'(α)
        auto f_prime_mod_p = compute_f_derivative_mod_p(nf, p);
        sqrt_mod_p = ModularPoly::mul(sqrt_mod_p, ModularPoly(f_prime_mod_p), f_mod_p, p);

        // Compute lifts needed
        double log_p = std::log2(static_cast<double>(p));
        size_t base_lifts = 0;
        {
            double cur = log_p;
            while (cur < target_bits) {
                cur *= 2;
                ++base_lifts;
            }
        }

        for (int attempt = 0; attempt < 4; ++attempt) {
            size_t num_lifts = base_lifts + static_cast<size_t>(attempt);

            if (config_.verbose) {
                double mod_bits = log_p;
                for (size_t l = 0; l < num_lifts; ++l)
                    mod_bits *= 2;
                std::cerr << "[Hensel-lift] attempt=" << attempt << " p=" << p
                          << " lifts=" << num_lifts
                          << " modulus_bits~=" << static_cast<size_t>(mod_bits) << "\n";
            }

            auto result_elem = hensel_lift_and_extract(sqrt_mod_p, ab_pairs, nf, p, num_lifts, d,
                                                       recovery_exponent);
            if (!result_elem)
                continue;

            Integer Y = nf.evaluate_at_m_mod_n(*result_elem);
            Y *= recovery_inverse;
            Y %= n;
            if (Y.is_negative())
                Y += n;

            auto verified = verify_and_return(Y, product_at_m, n);
            if (verified)
                return verified;

            if (config_.verbose) {
                std::cerr << "[Hensel-lift] Verification FAILED (attempt " << attempt << ")\n";
            }
        }

        return std::nullopt;
    }

    /// Core Hensel lifting: given sqrt mod p, lift to target precision and extract result
    [[nodiscard]] std::optional<NumberFieldElement>
    hensel_lift_and_extract(const ModularPoly& sqrt_mod_p,
                            const std::vector<std::pair<int64_t, uint64_t>>& ab_pairs,
                            const NumberField& nf, uint64_t p, size_t num_lifts, uint32_t d,
                            size_t recovery_exponent) const {

        const Integer& n = nf.n();

        // Convert to Integer polynomial
        std::vector<Integer> S(d);
        for (uint32_t i = 0; i < d; ++i) {
            S[i] = static_cast<uint64_t>(
                (i <= static_cast<uint32_t>(sqrt_mod_p.degree())) ? sqrt_mod_p.coeff(i) : 0);
        }

        // Get f polynomial as Integer vector (mpz_set into resized slot)
        std::vector<Integer> f_int(d + 1);
        for (uint32_t i = 0; i <= d; ++i) {
            f_int[i] = nf.coeff(i);
        }

        Integer modulus(static_cast<int64_t>(p));

        // Compute T₀ = (2·S₀)^{-1} mod (f, p) using Fermat
        // In F_{p^d}: a^{-1} = a^{p^d - 2}
        std::vector<Integer> T(d);
        {
            std::vector<uint64_t> two_s_mod(d), f_mod_p_vec(d + 1);
            for (uint32_t i = 0; i < d; ++i) {
                uint64_t si = S[i].to_uint64();
                two_s_mod[i] = (2 * si) % p;
            }
            // v22: c buffer 复用 (d+1 iters)
            Integer c;
            const Integer p_int(p);
            for (uint32_t i = 0; i <= d; ++i) {
                c = nf.coeff(i);
                c %= p_int;
                if (c.is_negative())
                    c += p_int;
                f_mod_p_vec[i] = c.to_uint64();
            }
            // Compute p^d - 2 using mpz_ui_pow_ui (single GMP call)
            Integer q_minus_2;
            mpz_ui_pow_ui(q_minus_2.get_mpz(), p, d);
            q_minus_2 -= int64_t(2);
            auto inv_mp = ModularPoly::power(ModularPoly(two_s_mod), q_minus_2, f_mod_p_vec, p);
            for (uint32_t i = 0; i < d; ++i) {
                uint64_t coeff_val =
                    (i <= static_cast<uint32_t>(inv_mp.degree())) ? inv_mp.coeff(i) : 0;
                T[i] = uint64_t(coeff_val); // operator=(uint64_t) direct
            }
        }

        // Pre-compute product at final precision ONCE.
        std::vector<Integer> P_final;
        if (num_lifts > 0) {
            Integer final_mod(static_cast<int64_t>(p));
            // hoist temp buffer — reused across num_lifts iter
            Integer fm_temp;
            for (size_t i = 0; i < num_lifts; ++i) {
                fm_temp = final_mod; // mpz_set into reused buffer
                final_mod *= fm_temp;
            }

            if (config_.verbose) {
                std::cerr << "[Hensel] Pre-computing product (" << ab_pairs.size() << " factors, "
                          << final_mod.bit_length() << "-bit modulus)...\n";
            }

            P_final = compute_product_mod_parallel(ab_pairs, f_int, d, final_mod, config_.verbose);

            // Lift S = beta*f'(alpha); clear any remaining denominators
            // only when extracting the completed lift.
            auto f_prime_int = compute_f_derivative_int(f_int, d);
            auto fli_final = compute_f_lead_inv(f_int, d, final_mod);
            auto f_prime_sq =
                poly_mul_mod(f_prime_int, f_prime_int, f_int, d, final_mod, fli_final);
            P_final = poly_mul_mod(P_final, f_prime_sq, f_int, d, final_mod, fli_final);

            if (config_.verbose) {
                std::cerr << "[Hensel] Product pre-computed (with f'(α)^2 factor)\n";

                // Verify consistency: P_final mod p should match S^2 mod (f, p)
                // where S = sqrt_mod_p (which includes f'(α) factor)
                auto f_mod_p_check = get_f_mod_p(nf, p);
                ModularPoly S_check = sqrt_mod_p;
                auto S2_check_mp = ModularPoly::mul(S_check, S_check, f_mod_p_check, p);
                bool product_consistent = true;
                for (uint32_t i = 0; i < d; ++i) {
                    // mpz_fdiv_ui: floor-div remainder ∈ [0, p-1] regardless of sign
                    uint64_t pfi_u64 = static_cast<uint64_t>(mpz_fdiv_ui(P_final[i].get_mpz(), p));
                    uint64_t s2i = (i <= static_cast<uint32_t>(S2_check_mp.degree()))
                                       ? S2_check_mp.coeff(i)
                                       : 0;
                    if (pfi_u64 != s2i) {
                        product_consistent = false;
                        std::cerr << "[Hensel] PRODUCT MISMATCH at coeff " << i << ": P_final%" << p
                                  << "=" << pfi_u64 << " S^2%" << p << "=" << s2i << "\n";
                        break;
                    }
                }
                if (product_consistent) {
                    std::cerr << "[Hensel] Product consistent with S^2 mod p ✓\n";
                }
            }
        }

        // Hensel lifting: maintain S and T = (2S)^{-1} in parallel
        // v22: 复用 new_modulus / P / two_S_prime / factor / p_i_buf 跨 lift 迭代
        const Integer two_const(2);
        Integer new_modulus;
        std::vector<Integer> P(d);
        std::vector<Integer> two_S_prime(d);
        std::vector<Integer> factor_vec(d);
        Integer p_i_buf;
        for (size_t lift = 0; lift < num_lifts; ++lift) {
            new_modulus = modulus;
            new_modulus *= modulus; // modulus²

            // Pre-compute f_lead_inv for this round (all 5 poly_mul_mod share it)
            auto fli = compute_f_lead_inv(f_int, d, new_modulus);

            // Reduce pre-computed product to current precision
            for (uint32_t i = 0; i < d; ++i) {
                P[i] = P_final[i];
                P[i] %= new_modulus;
            }

            // S² mod (f, new_modulus)
            auto S2 = poly_mul_mod(S, S, f_int, d, new_modulus, fli);

            // residual = P - S²
            auto residual = poly_sub_mod(P, S2, new_modulus);

            // correction = T · residual mod (f, new_modulus)
            auto correction = poly_mul_mod(T, residual, f_int, d, new_modulus, fli);

            // S' = S + correction
            for (uint32_t i = 0; i < d; ++i) {
                S[i] += correction[i];
                S[i] %= new_modulus;
                if (S[i].is_negative())
                    S[i] += new_modulus;
            }

            // Update T: T' = T · (2 - 2S'·T) mod (f, new_modulus)
            for (uint32_t i = 0; i < d; ++i) {
                two_S_prime[i] = S[i];
                two_S_prime[i] *= two_const;
                two_S_prime[i] %= new_modulus;
            }
            auto two_S_T = poly_mul_mod(two_S_prime, T, f_int, d, new_modulus, fli);

            // 2 - 2S'·T
            factor_vec[0] = two_const;
            factor_vec[0] -= two_S_T[0];
            factor_vec[0] %= new_modulus;
            if (factor_vec[0].is_negative())
                factor_vec[0] += new_modulus;
            for (uint32_t i = 1; i < d; ++i) {
                factor_vec[i] = two_S_T[i];
                factor_vec[i].negate();
                factor_vec[i] %= new_modulus;
                if (factor_vec[i].is_negative())
                    factor_vec[i] += new_modulus;
            }

            // T' = T · factor
            T = poly_mul_mod(T, factor_vec, f_int, d, new_modulus, fli);

            modulus = new_modulus;

            if (config_.verbose && (lift == 0 || lift == num_lifts - 1 ||
                                    (num_lifts > 10 && lift % (num_lifts / 4) == 0))) {
                std::cerr << "[Hensel] lift " << lift << "/" << num_lifts
                          << " modulus_bits=" << modulus.bit_length() << "\n";
            }

            // Early invariant check at first 2 lifts to bail fast on divergence
            if (lift <= 1) {
                auto S2_early = poly_mul_mod(S, S, f_int, d, modulus, fli);
                bool early_ok = true;
                for (uint32_t i = 0; i < d; ++i) {
                    p_i_buf = P_final[i];
                    p_i_buf %= modulus;
                    if (S2_early[i].compare(p_i_buf) != 0) {
                        early_ok = false;
                        if (config_.verbose) {
                            std::cerr << "[Hensel] Early invariant FAIL at lift " << lift
                                      << ": S^2[" << i << "] != P[" << i << "] mod p^k\n";
                        }
                        break;
                    }
                }
                if (!early_ok)
                    return std::nullopt; // Bail immediately
            }
        }

        // Verify Hensel invariant: S^2 ≡ P mod (f, modulus)
        if (config_.verbose && num_lifts > 0) {
            auto S2_check = poly_mul_mod(S, S, f_int, d, modulus);
            bool lift_ok = true;
            for (uint32_t i = 0; i < d; ++i) {
                Integer p_i;
                mpz_mod(p_i.get_mpz(), P_final[i].get_mpz(), modulus.get_mpz()); // skip clone+%=
                if (S2_check[i].compare(p_i) != 0) {
                    lift_ok = false;
                    std::cerr << "[Hensel] INVARIANT VIOLATION: S^2[" << i << "] != P[" << i
                              << "] mod p^k\n";
                    std::cerr << "  S^2[" << i << "] bits=" << S2_check[i].bit_length() << " P["
                              << i << "] bits=" << p_i.bit_length() << "\n";
                    break;
                }
            }
            if (lift_ok) {
                std::cerr << "[Hensel] Lift invariant OK: S^2 ≡ P mod (f, p^k)\n";
            }
        }

        // Center coefficients and reduce mod N — half_mod = modulus/2 via bit shift
        Integer half_mod;
        mpz_tdiv_q_2exp(half_mod.get_mpz(), modulus.get_mpz(), 1);

        // Diagnostic: unscaled S before denominator recovery and reduction mod N.
        if (config_.verbose) {
            size_t max_pre_center = 0, max_post_center = 0;
            bool any_centered = false;
            for (uint32_t i = 0; i < d; ++i) {
                max_pre_center = std::max(max_pre_center, S[i].bit_length());
                Integer centered = S[i]; // Integer copy ctor
                if (centered.compare(half_mod) > 0) {
                    centered -= modulus;
                    any_centered = true;
                }
                max_post_center = std::max(max_post_center, centered.bit_length());
            }
            std::cerr << "[Hensel] unscaled pre-center max bits=" << max_pre_center
                      << " post-center max bits=" << max_post_center
                      << " (centered=" << (any_centered ? "yes" : "no") << ")\n";

            // Evaluate S(m) mod N using Hensel coefficients (before centering)
            const Integer& nn = nf.n();
            const Integer& mm = nf.m();
            Integer s_at_m; // default ctor = 0
            for (int i = static_cast<int>(d) - 1; i >= 0; --i) {
                s_at_m *= mm;
                s_at_m += S[static_cast<size_t>(i)];
                s_at_m %= nn;
            }
            if (s_at_m.is_negative())
                s_at_m += nn;
            Integer s2_at_m;
            mpz_powm_ui(s2_at_m.get_mpz(), s_at_m.get_mpz(), 2, nn.get_mpz());

            // Evaluate P_final(m) mod N
            Integer p_at_m; // default ctor = 0
            for (int i = static_cast<int>(d) - 1; i >= 0; --i) {
                p_at_m *= mm;
                p_at_m += P_final[static_cast<size_t>(i)];
                p_at_m %= nn;
            }
            if (p_at_m.is_negative())
                p_at_m += nn;

            std::cerr << "[Hensel] φ(S)^2 mod N == φ(P_final) mod N ? "
                      << (s2_at_m.compare(p_at_m) == 0 ? "YES" : "NO") << "\n";
        }

        // Keep Newton and its diagnostics in S, then recover integral D*S.
        scale_recovery_coefficients(S, nf, recovery_exponent, modulus);

        // v22: result_coeffs[i] = S[i] (mpz_set into default-init slot)
        std::vector<Integer> result_coeffs(d);
        for (uint32_t i = 0; i < d; ++i) {
            result_coeffs[i] = S[i];
            if (result_coeffs[i].compare(half_mod) > 0) {
                result_coeffs[i] -= modulus;
            }
            result_coeffs[i] %= n;
            if (result_coeffs[i].is_negative())
                result_coeffs[i] += n;
        }

        return NumberFieldElement(std::move(result_coeffs));
    }

    /// Compute f'(x) mod p (derivative of the defining polynomial)
    [[nodiscard]] static std::vector<uint64_t> compute_f_derivative_mod_p(const NumberField& nf,
                                                                          uint64_t p) {
        uint32_t d = nf.degree();
        std::vector<uint64_t> f_prime(d);
        // v22: c 复用 + p_int 提取
        Integer c;
        const Integer p_int(p);
        for (uint32_t i = 0; i < d; ++i) {
            c = nf.coeff(i + 1);
            c *= static_cast<int64_t>(i + 1); // mpz_mul_si direct
            c %= p_int;
            if (c.is_negative())
                c += p_int;
            f_prime[i] = c.to_uint64();
        }
        return f_prime;
    }

    /// Compute f'(x) as Integer polynomial (d coefficients, degree d-1)
    [[nodiscard]] static std::vector<Integer>
    compute_f_derivative_int(const std::vector<Integer>& f, uint32_t d) {
        // v22: f_prime[i] = f[i+1] (mpz_set into default-init)
        std::vector<Integer> f_prime(d);
        for (uint32_t i = 0; i < d; ++i) {
            f_prime[i] = f[i + 1];
            f_prime[i] *= static_cast<int64_t>(i + 1); // mpz_mul_si direct
        }
        return f_prime;
    }

    /// Evaluate f'(m) mod N via Horner's method
    [[nodiscard]] static Integer evaluate_f_derivative_at_m(const NumberField& nf) {
        uint32_t d = nf.degree();
        const Integer& m = nf.m();
        const Integer& n = nf.n();

        // f'(x) = d·c_d·x^{d-1} + (d-1)·c_{d-1}·x^{d-2} + ... + c_1
        // v22: result/term 直接 assign, 复用
        Integer result;
        result = nf.coeff(d);
        result *= static_cast<int64_t>(d); // mpz_mul_si direct
        result %= n;

        for (int i = static_cast<int>(d) - 1; i >= 1; --i) {
            result *= m;
            // mpz_addmul_ui: result += nf.coeff(i) * i (i ≥ 1, fused FMA)
            mpz_addmul_ui(result.get_mpz(), nf.coeff(static_cast<uint32_t>(i)).get_mpz(),
                          static_cast<unsigned long>(i));
            result %= n;
        }
        if (result.is_negative())
            result += n;
        return result;
    }

    /// Validate a cached prime against the field used by this computation.
    [[nodiscard]] static bool is_usable_inert_prime(const NumberField& nf, uint64_t p) {
        if (p <= 2 || p > std::numeric_limits<uint32_t>::max() ||
            !gnfs::util::is_prime_u32(static_cast<uint32_t>(p)))
            return false;
        const auto f_mod = get_f_mod_p(nf, p);
        return f_mod.back() != 0 && ModularPoly::is_irreducible(f_mod, p);
    }

    /// Find an odd prime p where f(x) is irreducible mod p.
    [[nodiscard]] uint64_t find_inert_prime(const NumberField& nf, uint64_t search_after) const {
        uint64_t p = std::max(search_after, uint64_t(2));

        for (size_t attempts = 0; attempts < 100000; ++attempts) {
            p = next_prime(p);
            if (p == 0 || p > std::numeric_limits<uint32_t>::max())
                break;

            // Check f irreducible mod p (full Rabin test)
            auto f_mod = get_f_mod_p(nf, p);
            if (f_mod.back() == 0)
                continue;

            if (ModularPoly::is_irreducible(f_mod, p)) {
                return p;
            }
        }
        return 0;
    }

    /// Get f(x) coefficients mod p
    [[nodiscard]] static std::vector<uint64_t> get_f_mod_p(const NumberField& nf, uint64_t p) {
        uint32_t d = nf.degree();
        std::vector<uint64_t> f(d + 1);
        // v22: c 复用 + p_int 提取
        Integer c;
        const Integer p_int(p);
        for (uint32_t i = 0; i <= d; ++i) {
            c = nf.coeff(i);
            c %= p_int;
            if (c.is_negative())
                c += p_int;
            f[i] = c.to_uint64();
        }
        return f;
    }

    /// Statistics of one product tree, reported under verbose.
    struct ProductTreeStats {
        /// One pairwise-multiplication level of the tree.
        struct Level {
            size_t nodes = 0;       // nodes of the level that this level consumes
            size_t small_nodes = 0; // consumed nodes still on the small-coefficient path
            size_t full_nodes = 0;  // consumed nodes that are canonical full-size residues
            size_t workers = 1;     // threads that multiplied the pairs of the level
            long long ms = 0;       // wall-clock time of the level
        };
        size_t levels = 0; // number of pairwise-multiplication levels
        long long ms = 0;  // wall-clock time of the whole tree
        // One entry per level, from the leaves upwards. Building the leaves
        // and canonicalizing the root lie outside every level, so the level
        // times add up to less than `ms`.
        std::vector<Level> per_level;
    };

    /// One node of the product tree: a representative of the element that the
    /// node stands for, with the bookkeeping the tree needs.
    struct ProductNode {
        std::vector<Integer> coefficients;
        // Reduction steps of poly_mul_small since the leaves. The node stands
        // for f[d]^scale_steps times the product of its factors.
        size_t scale_steps = 0;
        // Bit length that sizes the arithmetic of the node: its longest
        // coefficient while it is small, the bit length of the modulus once it
        // is a canonical residue.
        size_t bits = 0;
        // Every coefficient is shorter than the small-coefficient bound, so
        // the tree multiplies this node with poly_mul_small.
        bool small = false;
    };

    /// Default bound of the small-coefficient path of the product tree: half
    /// the bit length of the modulus.
    [[nodiscard]] static size_t default_small_coefficient_bits(const Integer& modulus) {
        return modulus.bit_length() / 2;
    }

    /// True when f[d] has an inverse modulo the modulus, which the product
    /// tree needs to divide out the scale of poly_mul_small.
    [[nodiscard]] static bool has_invertible_lead(const std::vector<Integer>& f, uint32_t d,
                                                  const Integer& modulus) {
        Integer f_lead(f[d]);
        canonicalize_mod(f_lead, modulus);
        if (f_lead.is_one())
            return true;
        Integer common_divisor;
        mpz_gcd(common_divisor.get_mpz(), f_lead.get_mpz(), modulus.get_mpz());
        return common_divisor.is_one();
    }

    /// Reduce one value into [0, modulus).
    static void canonicalize_mod(Integer& value, const Integer& modulus) {
        value %= modulus;
        if (value.is_negative())
            value += modulus;
    }

    /// Reduce every coefficient into [0, modulus).
    static void canonicalize_mod(std::vector<Integer>& coefficients, const Integer& modulus) {
        for (Integer& coefficient : coefficients)
            canonicalize_mod(coefficient, modulus);
    }

    /// Bit length of the longest coefficient of a polynomial.
    [[nodiscard]] static size_t longest_coefficient_bits(const std::vector<Integer>& coefficients) {
        size_t bits = 0;
        for (const Integer& coefficient : coefficients)
            bits = std::max(bits, coefficient.bit_length());
        return bits;
    }

    /// Size a node that was just built and choose its path. A node whose
    /// coefficients are all shorter than `small_bits` bits stays small and
    /// keeps its signed exact representative. Every other node is reduced into
    /// [0, modulus) here, so the modular multiplications and the caller of the
    /// root receive canonical residues.
    static void settle_product_node(ProductNode& node, const Integer& modulus, size_t modulus_bits,
                                    size_t small_bits) {
        const size_t bits = longest_coefficient_bits(node.coefficients);
        node.small = bits < small_bits;
        node.bits = bits;
        if (!node.small) {
            canonicalize_mod(node.coefficients, modulus);
            node.bits = modulus_bits;
        }
    }

    /// Compute ∏(a_i - b_i·x) mod (f, modulus) with a bottom-up balanced product tree
    ///
    /// Leaf i is the factor (a_i, -b_i) as a ring element of Z[x]/(f, modulus).
    /// Pair i reads nodes 2i and 2i+1 of the current level and writes node i of
    /// a fresh level, so the workers of one level never read what another
    /// worker writes. An odd node count carries the last node up unchanged. The
    /// node count halves per level, and only the consumed level and the level
    /// being built exist at the same time.
    ///
    /// For d > 1 the leaves keep their small signed coefficients. A node is
    /// small while every coefficient is shorter than `small_coefficient_bits`
    /// bits, and two small nodes are multiplied with poly_mul_small: exact
    /// integer arithmetic reduced by f, with no division by the modulus. A
    /// node of level j is the product of 2^j linear factors, so its
    /// coefficients grow by the size of one factor per level and the lower
    /// levels of a dependency stay far below the modulus. Once a node
    /// outgrows the bound it is reduced into [0, modulus), and from there the
    /// level multiplies with poly_mul_mod, whose reduction returns full-size
    /// residues. The former tree reduced every level that way, so from the
    /// first level on it multiplied full-size numbers.
    ///
    /// poly_mul_small multiplies the element by f[d] in every reduction step,
    /// and each node counts the steps applied since the leaves. The root then
    /// stands for f[d]^E times the product with E the counted steps, and the
    /// tree multiplies it by the inverse of f[d]^E. The ring is commutative
    /// and f[d] is invertible modulo the modulus because the lift primes do
    /// not divide f[d], so the returned coefficients are the canonical
    /// representative that the sequential accumulation of canonical factors
    /// returns, bit for bit. A `small_coefficient_bits` of zero forbids small
    /// nodes and gives the all-modular tree; the tree also stays all-modular
    /// when f[d] has no inverse.
    ///
    /// A level with more than one pair runs on workers only when its work
    /// estimate reaches PRODUCT_TREE_SERIAL_WORK_BITS: the number of its pairs
    /// times the longest coefficient of its nodes, never less than
    /// PRODUCT_TREE_MIN_NODE_BITS. The estimate depends on the data alone, so
    /// every host and every run makes the same choice. Workers change only
    /// which thread multiplies a pair, so the coefficients are the same with
    /// and without them.
    ///
    /// @param num_threads upper bound on the workers of one level; the
    ///        independent pairwise products are spread over them
    /// @param small_coefficient_bits bound that keeps a node on
    ///        poly_mul_small; default_small_coefficient_bits(modulus) in production
    [[nodiscard]] static std::vector<Integer>
    compute_product_mod_tree(const std::vector<std::pair<int64_t, uint64_t>>& ab_pairs,
                             const std::vector<Integer>& f, uint32_t d, const Integer& modulus,
                             size_t num_threads, ProductTreeStats* stats,
                             size_t small_coefficient_bits) {
        const auto t0 = std::chrono::steady_clock::now();
        const size_t n = ab_pairs.size();

        if (n == 0) {
            std::vector<Integer> identity(d);
            identity[0] = int64_t(1); // mpz_set_si direct
            return identity;
        }

        // Pre-compute f_lead_inv once (shared by every full-size multiplication)
        auto fli = compute_f_lead_inv(f, d, modulus);
        const size_t modulus_bits = modulus.bit_length();
        // The d == 1 leaves are already canonical scalars of the quotient, so
        // that path keeps its modular multiplications. The small-coefficient
        // path also needs an inverse of f[d] to undo its scale at the root;
        // without one the tree stays all-modular and returns what it returned
        // before that path existed.
        const size_t small_bits =
            (d > 1 && has_invertible_lead(f, d, modulus)) ? small_coefficient_bits : 0;
        Integer linear_constant;
        if (d == 1) {
            // x = -f[0]/f[1], so a-b*x is a scalar in the quotient.
            linear_constant = f[0] * fli;
            linear_constant %= modulus;
        }
        Integer b_value;

        // Leaf i = a_i - b_i·x with d coefficients.
        std::vector<ProductNode> current(n);
        for (size_t i = 0; i < n; ++i) {
            const auto& [a, b] = ab_pairs[i];
            std::vector<Integer>& leaf = current[i].coefficients;
            leaf.resize(d);
            leaf[0] = a; // mpz_set_si direct
            if (d == 1) {
                b_value = b;
                mpz_addmul(leaf[0].get_mpz(), b_value.get_mpz(), linear_constant.get_mpz());
                leaf[0] %= modulus;
                if (leaf[0].is_negative())
                    leaf[0] += modulus;
            } else {
                // Keep the small signed coefficients; leaf[i] for i>=2 stays 0.
                leaf[1] = b;
                leaf[1].negate();
            }
            settle_product_node(current[i], modulus, modulus_bits, small_bits);
        }

        size_t levels = 0;
        while (current.size() > 1) {
            const size_t count = current.size();
            const size_t pairs = count / 2;
            const size_t carried = count % 2;
            ++levels;
            // Per-level timing only; the clock stays outside the workers.
            const auto level_start = std::chrono::steady_clock::now();

            // The estimate of the level comes from its inputs, so every run
            // makes the same choice. Below the bound the level stays on the
            // calling thread: launching workers costs about as much as the
            // level itself.
            size_t level_bits = 0;
            size_t small_nodes = 0;
            for (const ProductNode& node : current) {
                level_bits = std::max(level_bits, node.bits);
                if (node.small)
                    ++small_nodes;
            }
            const size_t node_bits = std::max(level_bits, PRODUCT_TREE_MIN_NODE_BITS);
            // The smallest pair count whose pairs × node_bits reaches the bound.
            const size_t min_pairs_for_workers =
                (PRODUCT_TREE_SERIAL_WORK_BITS + node_bits - 1) / node_bits;
            size_t workers = 1;
            if (num_threads > 1 && pairs > 1 && pairs >= min_pairs_for_workers) {
                workers = std::min(num_threads, pairs);
            }

            // Pair i reads slots 2i and 2i+1 of the current level and writes
            // slot i of the next level. No worker reads what another worker
            // writes. Overwriting in place would race: slot i is also an
            // operand of pair i / 2.
            std::vector<ProductNode> next(pairs + carried);
            const auto multiply_pair = [&](size_t i) {
                const ProductNode& left = current[2 * i];
                const ProductNode& right = current[2 * i + 1];
                ProductNode& out = next[i];
                const std::vector<Integer>& x = left.coefficients;
                const std::vector<Integer>& y = right.coefficients;
                // Each input stands for f[d]^scale_steps times its factors, so
                // the counts of the product add up.
                out.scale_steps = left.scale_steps + right.scale_steps;
                if (left.small && right.small) {
                    out.coefficients = poly_mul_small(x, y, f, d, out.scale_steps);
                } else {
                    // Both inputs are canonical residues: a node that is not
                    // small was reduced when it was built.
                    out.coefficients = poly_mul_mod(x, y, f, d, modulus, fli);
                }
                settle_product_node(out, modulus, modulus_bits, small_bits);
            };
            if (workers > 1) {
                // Join every worker before the level is replaced; a failed
                // worker propagates after all workers join.
                gnfs::util::run_joined_worker_group(workers, [&](size_t t) {
                    for (size_t i = t; i < pairs; i += workers) {
                        multiply_pair(i);
                    }
                });
            } else {
                for (size_t i = 0; i < pairs; ++i) {
                    multiply_pair(i);
                }
            }
            // An odd count carries the last node up unchanged. Replacing the
            // consumed level releases it.
            if (carried != 0) {
                next[pairs] = std::move(current[count - 1]);
            }
            current = std::move(next);
            if (stats) {
                ProductTreeStats::Level level;
                level.nodes = count;
                level.small_nodes = small_nodes;
                level.full_nodes = count - small_nodes;
                level.workers = workers;
                level.ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - level_start)
                               .count();
                stats->per_level.push_back(level);
            }
        }

        // The root stands for f[d]^scale_steps times the product, in a signed
        // or in a canonical representative. The caller expects coefficients in
        // [0, modulus), as the sequential accumulation of canonical factors
        // returned them.
        ProductNode& root = current.front();
        std::vector<Integer> product = std::move(root.coefficients);
        canonicalize_mod(product, modulus);
        if (root.scale_steps != 0) {
            // Divide out f[d]^scale_steps. The exponent stays an Integer so
            // Windows LLP64 does not truncate it to unsigned long. The tree
            // checked f[d] before it used poly_mul_small, so the scale has an
            // inverse.
            Integer f_lead(f[d]);
            canonicalize_mod(f_lead, modulus);
            const Integer exponent(static_cast<unsigned long long>(root.scale_steps));
            Integer scale;
            mpz_powm(scale.get_mpz(), f_lead.get_mpz(), exponent.get_mpz(), modulus.get_mpz());
            const Integer scale_inverse = core::mod_inverse(scale, modulus);
            for (Integer& coefficient : product) {
                coefficient *= scale_inverse;
                canonicalize_mod(coefficient, modulus);
            }
        }

        if (stats) {
            stats->levels = levels;
            stats->ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
        }
        return product;
    }

    /// The same tree with the default bound of the small-coefficient path.
    [[nodiscard]] static std::vector<Integer>
    compute_product_mod_tree(const std::vector<std::pair<int64_t, uint64_t>>& ab_pairs,
                             const std::vector<Integer>& f, uint32_t d, const Integer& modulus,
                             size_t num_threads, ProductTreeStats* stats = nullptr) {
        return compute_product_mod_tree(ab_pairs, f, d, modulus, num_threads, stats,
                                        default_small_coefficient_bits(modulus));
    }

    /// Compute ∏(a_i - b_i·x) mod (f, modulus) using Integer polynomial arithmetic
    [[nodiscard]] static std::vector<Integer>
    compute_product_mod(const std::vector<std::pair<int64_t, uint64_t>>& ab_pairs,
                        const std::vector<Integer>& f, uint32_t d, const Integer& modulus) {
        return compute_product_mod_tree(ab_pairs, f, d, modulus, 1);
    }

    /// Parallel product computation over the same balanced product tree: the
    /// independent pairwise products of each level are spread over the workers.
    /// Falls back to a single thread for small n.
    /// @param max_threads_hint: 0 = auto (hw_concurrency), >0 = limit threads
    /// @param stats_out: when set, receives the statistics of the tree, whether
    ///        or not `verbose` prints them
    [[nodiscard]] static std::vector<Integer>
    compute_product_mod_parallel(const std::vector<std::pair<int64_t, uint64_t>>& ab_pairs,
                                 const std::vector<Integer>& f, uint32_t d, const Integer& modulus,
                                 bool verbose = false, size_t max_threads_hint = 0,
                                 ProductTreeStats* stats_out = nullptr) {

        size_t n = ab_pairs.size();

        // Determine thread count (respect max_threads_hint for Nguyen shared-core)
        unsigned hw = std::thread::hardware_concurrency();
        size_t num_threads = (hw > 0) ? static_cast<size_t>(hw) : 4;
        if (max_threads_hint > 0)
            num_threads = std::min(num_threads, max_threads_hint);
        if (n < num_threads * 50)
            num_threads = 1; // lower threshold for better utilization

        if (verbose && num_threads > 1) {
            std::cerr << "[Hensel] Parallel product: " << n << " factors, " << num_threads
                      << " threads\n";
        }

        ProductTreeStats stats;
        auto result = compute_product_mod_tree(ab_pairs, f, d, modulus, num_threads, &stats);
        if (verbose) {
            std::cerr << "[Hensel] Product tree: " << n << " factors, " << stats.levels
                      << " levels, " << num_threads << " threads, " << stats.ms << "ms\n";
            // One entry per level: its node count before the halving, its
            // wall-clock time, how many of the nodes were still small, and the
            // threads that multiplied it, so the time of a tree can be located
            // by level and by kind of arithmetic.
            std::cerr << "[Hensel] Product tree levels:";
            for (size_t level = 0; level < stats.per_level.size(); ++level) {
                const ProductTreeStats::Level& entry = stats.per_level[level];
                std::cerr << " L" << level << '=' << entry.nodes << 'x' << entry.ms
                          << "ms(small=" << entry.small_nodes << ",full=" << entry.full_nodes
                          << ",workers=" << entry.workers << ')';
            }
            std::cerr << '\n';
        }
        if (stats_out) {
            *stats_out = std::move(stats);
        }

        return result;
    }

    // Test-executable-only bridge to the product helpers (tests/test_hensel_product_tree.cpp).
    friend struct HenselProductTestPeer;

    /// Compute f_lead_inv = f[d]^{-1} mod modulus (for poly_mul_mod)
    [[nodiscard]] static Integer compute_f_lead_inv(const std::vector<Integer>& f, uint32_t d,
                                                    const Integer& modulus) {
        // v22: f_d 直接 assign
        Integer f_lead_inv(1);
        Integer f_d;
        f_d = f[d];
        f_d %= modulus;
        if (f_d.is_negative())
            f_d += modulus;
        if (!f_d.is_one()) {
            int ok = mpz_invert(f_lead_inv.get_mpz(), f_d.get_mpz(), modulus.get_mpz());
            if (!ok) {
                // f[d] not invertible mod modulus — can happen in verbose
                // verification when modulus = p^k and p | f[d].
                // Return 1 as fallback (caller should check).
                return Integer(1);
            }
        }
        return f_lead_inv;
    }

    /// Product of two polynomials of degree < d in Z[x]/(f), reduced by f with
    /// exact integer arithmetic and no division by the modulus.
    ///
    /// With F = f[d] and c·x^k the top term of the product (k >= d), one step
    /// replaces p by
    ///     F·(p - c·x^k) - c·(f[0]·x^(k-d) + ... + f[d-1]·x^(k-1)),
    /// which has no x^k term because F·x^d ≡ -(f[0] + ... + f[d-1]·x^(d-1))
    /// modulo f, and which equals F·p in the ring. Every step multiplies the
    /// element by F, and `scale_steps` counts the steps, so the result stands
    /// for F^steps·(a·b) on top of what the inputs stood for. For F = 1 the
    /// step is the plain subtraction and `scale_steps` does not move.
    ///
    /// The coefficients stay exact and signed, and one step can grow them by a
    /// factor of |F| + Σ|f[i]|. Callers use it only while the coefficients of
    /// a node are small, and divide out F^steps once, at the root of the tree.
    [[nodiscard]] static std::vector<Integer> poly_mul_small(const std::vector<Integer>& a,
                                                             const std::vector<Integer>& b,
                                                             const std::vector<Integer>& f,
                                                             uint32_t d, size_t& scale_steps) {
        // Accumulate the d² products exactly (Integers default-init to 0);
        // GMP grows the coefficients. mpz_addmul: result[i+j] += a[i] * b[j]
        std::vector<Integer> result(2 * d - 1);
        for (uint32_t i = 0; i < d; ++i) {
            if (a[i].is_zero())
                continue;
            for (uint32_t j = 0; j < d; ++j) {
                if (b[j].is_zero())
                    continue;
                mpz_addmul(result[i + j].get_mpz(), a[i].get_mpz(), b[j].get_mpz());
            }
        }

        // Remove the terms of degree >= d, highest first. Only f[d] = 1 lets
        // a step leave the element unscaled.
        const Integer& f_lead = f[d];
        const bool scale_by_lead = !f_lead.is_one();
        for (int k = static_cast<int>(2 * d - 2); k >= static_cast<int>(d); --k) {
            const size_t k_idx = static_cast<size_t>(k);
            Integer lead = std::move(result[k_idx]);
            result[k_idx] = int64_t(0); // mpz_set_si direct
            if (lead.is_zero())
                continue;
            if (scale_by_lead) {
                // Scale the remaining coefficients by F (big × small)
                for (size_t idx = 0; idx < k_idx; ++idx) {
                    if (!result[idx].is_zero())
                        result[idx] *= f_lead;
                }
                ++scale_steps;
            }
            // Subtract c·f[i] (big × small) from coefficient k-d+i
            for (uint32_t i = 0; i < d; ++i) {
                if (!f[i].is_zero())
                    mpz_submul(result[k_idx - d + i].get_mpz(), lead.get_mpz(), f[i].get_mpz());
            }
        }

        // Trim to d coefficients
        result.resize(d);
        return result;
    }

    /// Polynomial multiplication mod (f, modulus) — convenience overload
    [[nodiscard]] static std::vector<Integer> poly_mul_mod(const std::vector<Integer>& a,
                                                           const std::vector<Integer>& b,
                                                           const std::vector<Integer>& f,
                                                           uint32_t d, const Integer& modulus) {
        auto fli = compute_f_lead_inv(f, d, modulus);
        return poly_mul_mod(a, b, f, d, modulus, fli);
    }

    /// Polynomial multiplication mod (f, modulus) with pre-computed f_lead_inv
    /// Both inputs have degree < d, result has degree < d
    ///
    /// The reduction leaves every coefficient in [0, modulus) and turns a
    /// negative difference into modulus minus its magnitude, so a product of
    /// two nodes with small signed coefficients comes out with full-size
    /// coefficients. The Newton lift and the sign search need these canonical
    /// residues. The product tree multiplies its small nodes with
    /// poly_mul_small instead and calls this only once the nodes are full-size.
    [[nodiscard]] static std::vector<Integer> poly_mul_mod(const std::vector<Integer>& a,
                                                           const std::vector<Integer>& b,
                                                           const std::vector<Integer>& f,
                                                           uint32_t d, const Integer& modulus,
                                                           const Integer& f_lead_inv) {

        // Multiply: result has degree up to 2d-2 (Integers default-init to 0)
        std::vector<Integer> result(2 * d - 1);

        // 累加 d² 个 a[i]*b[j] 不做 mod(每个 < modulus²,d ≤ 8 时 result
        // 单系数 ≤ d·modulus²,GMP 自动扩存),最后对 2d-1 个系数一次性 mod。
        // 原代码每 inner iter 双 mod (term%=mod + result%=mod) = d²·2 = 50 次 mod
        // (d=5),新代码仅 2d-1 = 9 次 mod。Hensel lift 大循环 hot path。
        // mpz_addmul: result[i+j] += a[i] * b[j] (fused FMA, skip term temp)
        for (uint32_t i = 0; i < d; ++i) {
            if (a[i].is_zero())
                continue;
            for (uint32_t j = 0; j < d; ++j) {
                if (b[j].is_zero())
                    continue;
                mpz_addmul(result[i + j].get_mpz(), a[i].get_mpz(), b[j].get_mpz());
            }
        }
        for (size_t i = 0; i < result.size(); ++i) {
            result[i] %= modulus;
        }

        // Reduce mod f using pre-computed f_lead_inv
        // v22: lead_scaled / sub buffer 复用
        Integer lead_scaled;
        Integer sub;
        for (int k = static_cast<int>(2 * d - 2); k >= static_cast<int>(d); --k) {
            const size_t k_idx = static_cast<size_t>(k);
            Integer lead = std::move(result[k_idx]);
            result[k_idx] = int64_t(0); // mpz_set_si direct
            if (lead.is_zero())
                continue;

            // Scale by inverse of leading coefficient
            lead_scaled = lead;
            if (!f_lead_inv.is_one()) {
                lead_scaled *= f_lead_inv;
                lead_scaled %= modulus;
            }

            // Subtract lead_scaled * f[0..d-1] from result[k-d..k-1]
            for (uint32_t i = 0; i < d; ++i) {
                sub = lead_scaled;
                sub *= f[i];
                sub %= modulus;
                const size_t result_idx =
                    static_cast<size_t>(k - static_cast<int>(d) + static_cast<int>(i));
                result[result_idx] -= sub;
                result[result_idx] %= modulus;
                if (result[result_idx].is_negative())
                    result[result_idx] += modulus;
            }
        }

        // Trim to d coefficients
        result.resize(d);
        return result;
    }

    /// Polynomial subtraction mod modulus
    [[nodiscard]] static std::vector<Integer> poly_sub_mod(const std::vector<Integer>& a,
                                                           const std::vector<Integer>& b,
                                                           const Integer& modulus) {

        size_t n = std::max(a.size(), b.size());
        std::vector<Integer> result(n); // default-init 0
        for (size_t i = 0; i < n; ++i) {
            // v22: result[i] = a[i] (mpz_set on default-init slot)
            if (i < a.size())
                result[i] = a[i];
            if (i < b.size()) {
                result[i] -= b[i];
                result[i] %= modulus;
                if (result[i].is_negative())
                    result[i] += modulus;
            }
        }
        return result;
    }

    // poly_inverse_mod / poly_inverse_mod_direct removed (dead code).
    // Hensel sqrt maintains T explicitly throughout the lift so the
    // ring-inverse helpers were never reached from any caller.

    /// Find next prime (with overflow guard)
    [[nodiscard]] static uint64_t next_prime(uint64_t n) {
        return gnfs::util::next_prime_u64(n);
    }
};

} // namespace gnfs::sqrt
