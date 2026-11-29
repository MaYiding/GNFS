#pragma once

#include "../core/polynomial_context.hpp"
#include "../core/relation.hpp"
#include "../factor_base/factor_base.hpp"
#include "../relation/large_prime_key.hpp"
#include "../sieve/lattice_sieve.hpp"
#include "../util/primes.hpp"
#include "../util/safe_math.hpp"
#include "smooth_check.hpp"
#include "trial_division.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>

namespace gnfs::cofactor {

using core::Integer;
using core::PolynomialContext;
using core::PrimePower;
using core::Relation;
using factor_base::FactorBase;
using sieve::SieveCandidate;

/// 验证结果
enum class VerifyResult : uint8_t {
    Success = 0,        // 成功构建完整关系
    PartialSuccess = 1, // 部分关系（有大素数）
    RationalFail = 2,   // 有理侧不光滑
    AlgebraicFail = 3,  // 代数侧不光滑
    BothFail = 4,       // 两侧都不光滑
    InvalidPair = 5     // 无效的 (a, b) 对
};

/// Cofactorizer 配置
struct CofactorizerConfig {
    uint64_t large_prime_bound = 0; // 大素数上界 (0 = 使用因子基设置)
    bool allow_1lp = true;          // 允许 1 个大素数
    bool allow_2lp = true;          // 允许 2 个大素数
    // 3LP (3 个 large primes) opt-in via ENV GNFS_3LP=1 in Pipeline. 默认 false 保留
    // 旧行为. 启用时:
    //   (1) cofactorizer 接受 CofactorClass::ThreeLP 分类
    //   (2) RelationFilter / CliqueRelationMerger 已能 BFS spanning tree 处理 3LP+
    //   chain (clique_merger.hpp 算法本身 generic, 只需 pool prefilter 放开)
    // CADO-NFS / Bai-Filbois 2015 路线: 50d β plateau ~121% 主因是 lp_bits=23 时
    // weight≥3 LP key 占比 30%, 3LP 接受拓宽 LP 空间能有效改善.
    //
    // PERF 注意: 启用 3LP 时 sieve 显著变慢 (50d 实测 ~50x). 每个 cofactor 在
    // (B², B³] 区间都触发 try_classify_three_lp 调用 (SQUFOF + Pollard rho ~2-4ms).
    // sieve 中 ~10K cofactor candidates per SQ → 40s overhead per SQ. 这是已知
    // trade-off: 拓宽 LP 空间 vs sieve 吞吐. CADO-NFS 用更复杂的 two-cofactor
    // strategy + ECM gating 改善 ratio, 但本实现采用直接路径 + 推荐仅在小批量
    // 50d/60d 实验性运行使用. 默认 OFF 保留 sieve 吞吐.
    bool allow_3lp = false; // 允许 3 个大素数 (opt-in)
    // Explicit seeded Brent-Pollard-rho f(x) evaluation budget per residual
    // and side. Zero is zero work here; distributed adapters must resolve
    // identity-level default sentinels before constructing this config.
    std::uint64_t max_factorization_attempts = 10000;
    // Explicit deterministic-seed path only. Zero selects standard stage-2
    // continuation; nonzero values must be supported Brent-Suyama degrees.
    std::uint32_t seeded_ecm_brent_suyama_degree = 0;
    // Explicit deterministic-seed path only. The legacy verify overload keeps
    // the cached GNFS_COFACTOR_BRENT gate and fixed integer-seed schedule.
    bool seeded_brent_pollard_enabled = false;
};

/// Cofactorizer 统计（原子操作，线程安全）
struct CofactorizerStats {
    std::atomic<size_t> total_candidates{0};
    std::atomic<size_t> full_relations{0};
    std::atomic<size_t> partial_1lp{0};
    std::atomic<size_t> partial_2lp{0};
    std::atomic<size_t> partial_3lp{0}; // 3LP relations (allow_3lp=true 时使用)
    std::atomic<size_t> rational_rejects{0};
    std::atomic<size_t> algebraic_rejects{0};
    std::atomic<size_t> both_rejects{0};
    // gcd(rat_value, N) ∈ (1, N) 命中:这本身就是 N 的非平凡因子。Pipeline 可读
    // 此计数判断是否发生"侥幸命中"。具体因子尚未暴露在 stats(线程多份难放),
    // 但计数 > 0 时 Pipeline 可重启 sieve 用更小的 N 节省工作。
    std::atomic<size_t> lucky_factor_hits{0};

    CofactorizerStats() = default;

    // Non-atomic snapshot for reading
    struct Snapshot {
        size_t total_candidates;
        size_t full_relations;
        size_t partial_1lp;
        size_t partial_2lp;
        size_t partial_3lp;
        size_t rational_rejects;
        size_t algebraic_rejects;
        size_t both_rejects;
        size_t lucky_factor_hits;
    };

    [[nodiscard]] Snapshot snapshot() const noexcept {
        return {total_candidates.load(std::memory_order_relaxed),
                full_relations.load(std::memory_order_relaxed),
                partial_1lp.load(std::memory_order_relaxed),
                partial_2lp.load(std::memory_order_relaxed),
                partial_3lp.load(std::memory_order_relaxed),
                rational_rejects.load(std::memory_order_relaxed),
                algebraic_rejects.load(std::memory_order_relaxed),
                both_rejects.load(std::memory_order_relaxed),
                lucky_factor_hits.load(std::memory_order_relaxed)};
    }

    void reset() noexcept {
        total_candidates.store(0, std::memory_order_relaxed);
        full_relations.store(0, std::memory_order_relaxed);
        partial_1lp.store(0, std::memory_order_relaxed);
        partial_2lp.store(0, std::memory_order_relaxed);
        partial_3lp.store(0, std::memory_order_relaxed);
        rational_rejects.store(0, std::memory_order_relaxed);
        algebraic_rejects.store(0, std::memory_order_relaxed);
        both_rejects.store(0, std::memory_order_relaxed);
        lucky_factor_hits.store(0, std::memory_order_relaxed);
    }
};

/// Wall-clock time of the steps of Cofactorizer::verify() on one instance, in
/// whole milliseconds, with the number of candidates that each step rejected.
///
/// Cofactorizer measures every step on the thread that calls verify(), with
/// std::chrono::steady_clock, and accumulates nanoseconds, because one
/// candidate spends microseconds in a step. The times therefore add up over
/// the candidates that the instance verified. The candidate workers of the
/// pipeline each own a Cofactorizer, and accumulate() adds the counters of
/// the workers of a batch, so a sum over a batch is the sum of per-worker
/// wall-clock times, which can exceed the wall-clock time of the stage. The
/// counters never enter any verify() decision.
///
/// Every candidate counts once in total and once in accepted or in one of
/// the five rejection counts, except a candidate whose (a, b) pair is invalid
/// or whose special-Q root does not match: those return before the first
/// step, so total alone counts them. A rejection while the relation is built
/// counts under the side of the list that it would have extended, as in
/// CofactorizerStats.
struct CofactorStepTimings final {
    /// The rational norm, with the gcd of it and N.
    uint64_t rational_norm_ms = 0;
    /// The rational trial division.
    uint64_t rational_division_ms = 0;
    /// The size-based fast rejection of the rational cofactor and its
    /// classification, added together.
    uint64_t rational_classify_ms = 0;
    /// The algebraic norm, with the pre-division by the special-q prime.
    uint64_t algebraic_norm_ms = 0;
    /// The algebraic trial division.
    uint64_t algebraic_division_ms = 0;
    /// The size-based fast rejection of the algebraic cofactor and its
    /// classification, added together.
    uint64_t algebraic_classify_ms = 0;
    /// The construction of the relation.
    uint64_t build_ms = 0;
    /// Every candidate that the instance received, rejected or not.
    uint64_t total = 0;
    /// Candidates whose rational norm shares a factor with N.
    uint64_t gcd_rejects = 0;
    /// Candidates whose algebraic norm the special-q prime does not divide,
    /// or divides more often than a relation can store.
    uint64_t special_q_rejects = 0;
    /// Candidates that the size-based fast rejection of the rational
    /// cofactor turned down.
    uint64_t rational_fast_rejects = 0;
    /// Candidates whose rational cofactor classification is not acceptable,
    /// or whose rational factor columns do not fit a relation.
    uint64_t rational_classify_rejects = 0;
    /// Candidates turned down on the algebraic side after the special-q
    /// division: by the size-based fast rejection, by the classification, or
    /// while the relation was built.
    uint64_t algebraic_rejects = 0;
    /// Candidates that returned a relation.
    uint64_t accepted = 0;

    [[nodiscard]] bool operator==(const CofactorStepTimings&) const = default;

    /// Adds the counters of `other` to these, so that one value can hold the
    /// time of every candidate worker of a batch.
    void accumulate(const CofactorStepTimings& other) noexcept {
        rational_norm_ms += other.rational_norm_ms;
        rational_division_ms += other.rational_division_ms;
        rational_classify_ms += other.rational_classify_ms;
        algebraic_norm_ms += other.algebraic_norm_ms;
        algebraic_division_ms += other.algebraic_division_ms;
        algebraic_classify_ms += other.algebraic_classify_ms;
        build_ms += other.build_ms;
        total += other.total;
        gcd_rejects += other.gcd_rejects;
        special_q_rejects += other.special_q_rejects;
        rational_fast_rejects += other.rational_fast_rejects;
        rational_classify_rejects += other.rational_classify_rejects;
        algebraic_rejects += other.algebraic_rejects;
        accepted += other.accepted;
    }
};

/// Cofactorizer - 主要的分解验证类
/// 验证筛法候选并构建完整关系
class Cofactorizer {
public:
    /// 构造函数
    /// @param ctx 多项式上下文
    /// @param fb 因子基
    /// @param config 配置
    Cofactorizer(const PolynomialContext& ctx, const FactorBase& fb,
                 const CofactorizerConfig& config = CofactorizerConfig{})
        : ctx_(ctx), fb_(fb), config_(config), divider_(fb) {

        // 设置大素数上界
        if (config_.large_prime_bound == 0) {
            large_prime_bound_ = fb_.params().large_prime_bound;
        } else {
            large_prime_bound_ = config_.large_prime_bound;
        }
        detail::validate_seeded_cofactor_randomness_v1(CofactorSide::rational,
                                                       config_.seeded_ecm_brent_suyama_degree);

        // 构建系数向量
        coeffs_.reserve(ctx_.degree() + 1);
        for (uint32_t i = 0; i <= ctx_.degree(); ++i) {
            coeffs_.emplace_back(ctx_.coeff(i)); // Integer copy ctor
        }
    }

    /// 验证单个候选
    /// @param cand 筛法候选
    /// @param sq_q, sq_r Special-Q 素数和根 (0 = 无 SQ 优化)
    /// @return 如果成功，返回完整关系；否则返回空
    [[nodiscard]] std::optional<Relation> verify(const SieveCandidate& cand, uint32_t sq_q = 0,
                                                 uint32_t sq_r = 0) {
        return verify(cand.a, cand.b, sq_q, sq_r);
    }

    /// Verify one sieve candidate with stable, algorithm-bound randomness.
    ///
    /// The provider is consulted lazily only if a residual reaches an enabled
    /// Brent stage or the ECM fallback. Provider exceptions propagate without
    /// ambient fallback.
    [[nodiscard]] std::optional<Relation> verify(const SieveCandidate& cand, uint32_t sq_q,
                                                 uint32_t sq_r,
                                                 CofactorAttemptCoordinates coordinates,
                                                 const CofactorSeedProvider& provider) {
        return verify(cand.a, cand.b, sq_q, sq_r, coordinates, provider);
    }

    /// 验证 (a, b) 对
    /// @param a, b 候选对
    /// @param sq_q, sq_r Special-Q 素数和根 (0 = 无 SQ 优化)
    /// @return 如果成功，返回完整关系；否则返回空
    [[nodiscard]] std::optional<Relation> verify(int64_t a, uint64_t b, uint32_t sq_q = 0,
                                                 uint32_t sq_r = 0) {
        return verify_impl(a, b, sq_q, sq_r, CofactorAttemptCoordinates{}, nullptr);
    }

    /// Verify an (a, b) pair with stable, algorithm-bound randomness.
    [[nodiscard]] std::optional<Relation> verify(int64_t a, uint64_t b, uint32_t sq_q,
                                                 uint32_t sq_r,
                                                 CofactorAttemptCoordinates coordinates,
                                                 const CofactorSeedProvider& provider) {
        return verify_impl(a, b, sq_q, sq_r, coordinates, &provider);
    }

private:
    // The clock of the step timings.
    using StepClock = std::chrono::steady_clock;

    // The step timings of this instance, before the conversion to
    // milliseconds. One worker thread owns the instance and verify_impl() is
    // the only writer, so every counter is a plain integer and the hot path
    // has no atomic operation; the owner reads them once that thread ended.
    // The times accumulate in nanoseconds because one candidate spends
    // microseconds in a step, which a whole millisecond would round away.
    struct StepAccount final {
        std::uint64_t rational_norm_ns = 0;
        std::uint64_t rational_division_ns = 0;
        std::uint64_t rational_classify_ns = 0;
        std::uint64_t algebraic_norm_ns = 0;
        std::uint64_t algebraic_division_ns = 0;
        std::uint64_t algebraic_classify_ns = 0;
        std::uint64_t build_ns = 0;
        std::uint64_t total = 0;
        std::uint64_t gcd_rejects = 0;
        std::uint64_t special_q_rejects = 0;
        std::uint64_t rational_fast_rejects = 0;
        std::uint64_t rational_classify_rejects = 0;
        std::uint64_t algebraic_rejects = 0;
        std::uint64_t accepted = 0;

        /// The counters in whole milliseconds, rounded down.
        [[nodiscard]] CofactorStepTimings timings() const noexcept {
            CofactorStepTimings result;
            result.rational_norm_ms = milliseconds(rational_norm_ns);
            result.rational_division_ms = milliseconds(rational_division_ns);
            result.rational_classify_ms = milliseconds(rational_classify_ns);
            result.algebraic_norm_ms = milliseconds(algebraic_norm_ns);
            result.algebraic_division_ms = milliseconds(algebraic_division_ns);
            result.algebraic_classify_ms = milliseconds(algebraic_classify_ns);
            result.build_ms = milliseconds(build_ns);
            result.total = total;
            result.gcd_rejects = gcd_rejects;
            result.special_q_rejects = special_q_rejects;
            result.rational_fast_rejects = rational_fast_rejects;
            result.rational_classify_rejects = rational_classify_rejects;
            result.algebraic_rejects = algebraic_rejects;
            result.accepted = accepted;
            return result;
        }

        [[nodiscard]] static std::uint64_t milliseconds(std::uint64_t nanoseconds) noexcept {
            return nanoseconds / 1000000U;
        }
    };

    /// Nanoseconds from `start` to `end`.
    [[nodiscard]] static std::uint64_t elapsed_nanoseconds(StepClock::time_point start,
                                                           StepClock::time_point end) noexcept {
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count();
        return elapsed > 0 ? static_cast<std::uint64_t>(elapsed) : 0;
    }

    /// Ends a step: adds its time since `start` to `time_ns`, and returns the
    /// time of the clock read, which is the start of the next step.
    [[nodiscard]] static StepClock::time_point end_step(std::uint64_t& time_ns,
                                                        StepClock::time_point start) noexcept {
        const StepClock::time_point end = StepClock::now();
        time_ns += elapsed_nanoseconds(start, end);
        return end;
    }

    /// Ends a step that rejected its candidate: adds its time since `start`
    /// to `time_ns`, counts the rejection, and returns the empty result.
    [[nodiscard]] static std::optional<Relation>
    reject_step(std::uint64_t& time_ns, std::uint64_t& rejects, StepClock::time_point start) {
        static_cast<void>(end_step(time_ns, start));
        ++rejects;
        return std::nullopt;
    }

    [[nodiscard]] std::optional<Relation> verify_impl(int64_t a, uint64_t b, uint32_t sq_q,
                                                      uint32_t sq_r,
                                                      CofactorAttemptCoordinates coordinates,
                                                      const CofactorSeedProvider* provider) {
        stats_.total_candidates.fetch_add(1, std::memory_order_relaxed);
        ++step_.total;

        // 基本验证
        if (b == 0 || std::gcd(util::safe_abs(a), b) != 1) {
            return std::nullopt;
        }

        // Special-Q metadata identifies the algebraic prime ideal above q.
        // Fail closed if it does not match this candidate's canonical root,
        // including the projective-root sentinel used when q divides b.
        if (sq_q > 0 && !special_q_root_matches(a, b, sq_q, sq_r)) {
            return std::nullopt;
        }

        // The step timings. The clock is read once at the boundary of two
        // steps, so a candidate that reaches its relation costs eight reads
        // and a rejected one fewer. A read costs tens of nanoseconds, which
        // is negligible against the tens of microseconds that a candidate
        // costs, and no counter enters a decision below.
        StepClock::time_point step_started = StepClock::now();

        // ── 有理侧: 计算值 + N-divisible 检查 + 试除 + 分类 ──
        // Rational-first 短路: 如果有理侧不可接受，立即返回，跳过代数试除
        //
        // uint64 全路径: rational_value_abs_u64 → gcd_u64 → divide_rational_u64
        // 避免所有 GMP Integer 构造（对 ≤25 digit 100% 走此路径）
        TrialDivisionResult rat_result;
        {
            auto [rat_abs, rat_ok] = ctx_.rational_value_abs_u64(a, b);
            if (rat_ok) {
                // 纯 uint64 路径: 零 GMP 分配
                if (ctx_.n().fits_uint64()) {
                    uint64_t g = std::gcd(rat_abs, ctx_.n().to_uint64());
                    if (g != 1) {
                        // gcd > 1 且 < N 是 N 的非平凡因子 — 记录 lucky strike。
                        if (g != ctx_.n().to_uint64()) {
                            stats_.lucky_factor_hits.fetch_add(1, std::memory_order_relaxed);
                        }
                        return reject_step(step_.rational_norm_ns, step_.gcd_rejects, step_started);
                    }
                } else {
                    Integer rv_int(rat_abs);
                    Integer gcd_with_n = core::gcd(std::move(rv_int), ctx_.n());
                    if (!gcd_with_n.is_one()) {
                        if (gcd_with_n.compare(ctx_.n()) < 0) {
                            stats_.lucky_factor_hits.fetch_add(1, std::memory_order_relaxed);
                        }
                        return reject_step(step_.rational_norm_ns, step_.gcd_rejects, step_started);
                    }
                }
                step_started = end_step(step_.rational_norm_ns, step_started);
                rat_result = divider_.divide_rational_u64(rat_abs);
                step_started = end_step(step_.rational_division_ns, step_started);
            } else {
                // GMP fallback
                Integer rat_value = ctx_.rational_value(a, b);
                if (rat_value.is_negative())
                    rat_value.negate();
                {
                    // v22: gcd 只读 rat_value, 无需 clone (节省 mpz_init_set/clear per candidate)
                    Integer gcd_with_n = core::gcd(rat_value, ctx_.n());
                    if (!gcd_with_n.is_one()) {
                        if (gcd_with_n.compare(ctx_.n()) < 0) {
                            stats_.lucky_factor_hits.fetch_add(1, std::memory_order_relaxed);
                        }
                        return reject_step(step_.rational_norm_ns, step_.gcd_rejects, step_started);
                    }
                }
                step_started = end_step(step_.rational_norm_ns, step_started);
                rat_result = divider_.divide_rational(std::move(rat_value));
                step_started = end_step(step_.rational_division_ns, step_started);
            }
        }
        // Fast reject: if 2LP disabled and cofactor > LP_bound, skip expensive classify.
        // 当 allow_3lp=true 时 reject 阈值上升到 B² (3LP 接受 [B², B³] cofactors).
        if (!config_.allow_2lp && !config_.allow_3lp && rat_result.cofactor.fits_uint64()) {
            uint64_t rc = rat_result.cofactor.to_uint64();
            if (rc > 1 && rc > large_prime_bound_) {
                stats_.rational_rejects.fetch_add(1, std::memory_order_relaxed);
                return reject_step(step_.rational_classify_ns, step_.rational_fast_rejects,
                                   step_started);
            }
        } else if (config_.allow_2lp && !config_.allow_3lp && rat_result.cofactor.fits_uint64()) {
            uint64_t rc = rat_result.cofactor.to_uint64();
            if (rc > 1 && gnfs::util::u64_gt_square(rc, large_prime_bound_)) {
                stats_.rational_rejects.fetch_add(1, std::memory_order_relaxed);
                return reject_step(step_.rational_classify_ns, step_.rational_fast_rejects,
                                   step_started);
            }
        } else if (config_.allow_3lp && rat_result.cofactor.fits_uint64()) {
            uint64_t rc = rat_result.cofactor.to_uint64();
            if (rc > 1 && gnfs::util::u64_gt_cube(rc, large_prime_bound_)) {
                stats_.rational_rejects.fetch_add(1, std::memory_order_relaxed);
                return reject_step(step_.rational_classify_ns, step_.rational_fast_rejects,
                                   step_started);
            }
        }
        CofactorClassification rat_class =
            provider == nullptr
                ? classify_cofactor(rat_result.cofactor, large_prime_bound_, config_.allow_3lp)
                : classify_cofactor_seeded_with_brent_v1(
                      rat_result.cofactor, large_prime_bound_, config_.allow_3lp,
                      /*smoothness_bound=*/0, coordinates, CofactorSide::rational, *provider,
                      config_.seeded_ecm_brent_suyama_degree, config_.seeded_brent_pollard_enabled,
                      config_.max_factorization_attempts);

        // Rational-first 短路: 有理侧不可接受 → 跳过代数试除
        if (!is_acceptable_cofactor(rat_class) ||
            !factor_columns_fit(rat_result, fb_.rational_count())) {
            stats_.rational_rejects.fetch_add(1, std::memory_order_relaxed);
            return reject_step(step_.rational_classify_ns, step_.rational_classify_rejects,
                               step_started);
        }
        step_started = end_step(step_.rational_classify_ns, step_started);

        // ── 代数侧: 计算范数 + 试除 + 分类 ──
        // __int128 快路径: 避免 degree+1 次 GMP 堆分配（小系数 + 小 a,b 时）
        Integer alg_norm;
        {
#if defined(__SIZEOF_INT128__)
            auto [norm_i128, ok] = ctx_.algebraic_norm_i128(a, b);
            if (ok) {
                auto magnitude = static_cast<__uint128_t>(norm_i128);
                if (norm_i128 < 0)
                    magnitude = -magnitude;
                if (magnitude <= UINT64_MAX)
                    alg_norm = static_cast<uint64_t>(magnitude);
                else
                    detail::trial_integer_from_u128(alg_norm, magnitude);
            } else {
                alg_norm = ctx_.algebraic_norm(a, b);
                if (alg_norm.is_negative())
                    alg_norm.negate();
            }
#else
            alg_norm = ctx_.algebraic_norm(a, b);
            if (alg_norm.is_negative())
                alg_norm.negate();
#endif
        }

        // Zero has no finite prime factorization on the algebraic side.
        if (alg_norm.is_zero()) {
            stats_.algebraic_rejects.fetch_add(1, std::memory_order_relaxed);
            return reject_step(step_.algebraic_norm_ns, step_.algebraic_rejects, step_started);
        }

        // Pre-divide by the Special-Q prime if provided.
        // The SQ prime always divides the algebraic norm (by lattice construction).
        // This allows using sieve-only trial division (skipping ~10K SQ-range entries).
        constexpr uint8_t max_chunk = std::numeric_limits<uint8_t>::max();
        constexpr size_t max_sq_exponent = Relation::MAX_SERIALIZED_LARGE_PRIMES * max_chunk;
        size_t sq_exp = 0;
        if (sq_q > 0) {
            if (alg_norm.fits_uint64()) {
                uint64_t nv = alg_norm.to_uint64();
                while (nv % sq_q == 0) {
                    nv /= sq_q;
                    ++sq_exp;
                }
                alg_norm = nv; // 直接 mpz_set_ui, 省 tmp Integer + move
            } else {
                while (mpz_divisible_ui_p(alg_norm.get_mpz(), sq_q)) {
                    if (sq_exp == max_sq_exponent) {
                        stats_.algebraic_rejects.fetch_add(1, std::memory_order_relaxed);
                        return reject_step(step_.algebraic_norm_ns, step_.special_q_rejects,
                                           step_started);
                    }
                    mpz_divexact_ui(alg_norm.get_mpz(), alg_norm.get_mpz(), sq_q);
                    ++sq_exp;
                }
            }
            if (sq_exp == 0) {
                stats_.algebraic_rejects.fetch_add(1, std::memory_order_relaxed);
                return reject_step(step_.algebraic_norm_ns, step_.special_q_rejects, step_started);
            }
        }
        step_started = end_step(step_.algebraic_norm_ns, step_started);

        auto alg_result = divider_.divide_algebraic_prefix(std::move(alg_norm), a, b,
                                                           fb_.sieve_algebraic_count());
        step_started = end_step(step_.algebraic_division_ns, step_started);

        // Fast reject: if 2LP disabled and cofactor > LP_bound, skip expensive classify.
        // allow_3lp 时阈值升到 B³.
        if (!config_.allow_2lp && !config_.allow_3lp && alg_result.cofactor.fits_uint64()) {
            uint64_t ac = alg_result.cofactor.to_uint64();
            if (ac > 1 && ac > large_prime_bound_) {
                stats_.algebraic_rejects.fetch_add(1, std::memory_order_relaxed);
                return reject_step(step_.algebraic_classify_ns, step_.algebraic_rejects,
                                   step_started);
            }
        } else if (config_.allow_2lp && !config_.allow_3lp && alg_result.cofactor.fits_uint64()) {
            uint64_t ac = alg_result.cofactor.to_uint64();
            if (ac > 1 && gnfs::util::u64_gt_square(ac, large_prime_bound_)) {
                stats_.algebraic_rejects.fetch_add(1, std::memory_order_relaxed);
                return reject_step(step_.algebraic_classify_ns, step_.algebraic_rejects,
                                   step_started);
            }
        } else if (config_.allow_3lp && alg_result.cofactor.fits_uint64()) {
            uint64_t ac = alg_result.cofactor.to_uint64();
            if (ac > 1 && gnfs::util::u64_gt_cube(ac, large_prime_bound_)) {
                stats_.algebraic_rejects.fetch_add(1, std::memory_order_relaxed);
                return reject_step(step_.algebraic_classify_ns, step_.algebraic_rejects,
                                   step_started);
            }
        }
        CofactorClassification alg_class =
            provider == nullptr
                ? classify_cofactor(alg_result.cofactor, large_prime_bound_, config_.allow_3lp)
                : classify_cofactor_seeded_with_brent_v1(
                      alg_result.cofactor, large_prime_bound_, config_.allow_3lp,
                      /*smoothness_bound=*/0, coordinates, CofactorSide::algebraic, *provider,
                      config_.seeded_ecm_brent_suyama_degree, config_.seeded_brent_pollard_enabled,
                      config_.max_factorization_attempts);

        if (!is_acceptable_cofactor(alg_class) ||
            !factor_columns_fit(alg_result, fb_.sieve_algebraic_count())) {
            stats_.algebraic_rejects.fetch_add(1, std::memory_order_relaxed);
            return reject_step(step_.algebraic_classify_ns, step_.algebraic_rejects, step_started);
        }
        step_started = end_step(step_.algebraic_classify_ns, step_started);

        // 构建关系
        Relation rel(a, b);

        // 添加有理侧因子
        for (size_t i = 0; i < rat_result.factor_indices.size(); ++i) {
            // 每个因子添加 exponent 次
            for (uint8_t e = 0; e < rat_result.exponents[i]; ++e) {
                rel.rational_factors.push_back(rat_result.factor_indices[i]);
            }
        }

        // 添加有理侧大素数
        if (!add_large_primes(rel.rational_large_prime, rat_class)) {
            stats_.rational_rejects.fetch_add(1, std::memory_order_relaxed);
            return reject_step(step_.build_ns, step_.rational_classify_rejects, step_started);
        }

        // 添加代数侧因子
        // IMPORTANT: Factor base indices >= sieve_algebraic_count() are in the
        // special-Q range. These primes are included in the FB for sieving but
        // do NOT have matrix columns. Route them to algebraic_large_prime instead,
        // so the matrix builder tracks them via large prime columns.
        {
            size_t sieve_alg_count = fb_.sieve_algebraic_count();
            const auto& alg_primes = fb_.algebraic();
            for (size_t i = 0; i < alg_result.factor_indices.size(); ++i) {
                uint32_t idx = alg_result.factor_indices[i];
                uint8_t exp = alg_result.exponents[i];
                if (idx < sieve_alg_count) {
                    // Standard factor base prime — add to algebraic_factors
                    for (uint8_t e = 0; e < exp; ++e) {
                        rel.algebraic_factors.push_back(idx);
                    }
                } else {
                    // Special-Q range prime — route to large primes
                    // Leave room for the designated SQ chunks in the same persisted list.
                    const size_t sq_chunks = (sq_exp + max_chunk - 1) / max_chunk;
                    if (rel.algebraic_large_prime.size() + sq_chunks >=
                        Relation::MAX_SERIALIZED_LARGE_PRIMES) {
                        stats_.algebraic_rejects.fetch_add(1, std::memory_order_relaxed);
                        return reject_step(step_.build_ns, step_.algebraic_rejects, step_started);
                    }
                    uint32_t p = alg_primes[idx].p;
                    uint32_t r = alg_primes[idx].r;
                    rel.algebraic_large_prime.push_back(PrimePower{p, r, exp});
                }
            }
        }

        // 添加 SQ 素数为代数侧大素数（SQ 被预除，不在 trial div 结果中）
        while (sq_exp > max_chunk) {
            rel.algebraic_large_prime.emplace_back(sq_q, sq_r, max_chunk);
            sq_exp -= max_chunk;
        }
        if (sq_exp > 0) {
            rel.algebraic_large_prime.emplace_back(sq_q, sq_r, static_cast<uint8_t>(sq_exp));
        }

        // 添加代数侧大素数（含正确的根 r = a·b⁻¹ mod p）。
        // Invalid classifications (for example, an arbitrary-precision
        // semiprime whose factors cannot be represented in the uint64 fields)
        // must not leak a zero prime or an invalid root into a relation.
        if (!add_algebraic_large_primes(rel.algebraic_large_prime, alg_class, a, b)) {
            stats_.algebraic_rejects.fetch_add(1, std::memory_order_relaxed);
            return reject_step(step_.build_ns, step_.algebraic_rejects, step_started);
        }

        // 更新统计
        update_stats(rel);
        static_cast<void>(end_step(step_.build_ns, step_started));
        ++step_.accepted;

        return rel;
    }

public:
    /// Sentinel returned when the inputs do not identify a finite algebraic
    /// root. This is distinct from PROJECTIVE_ROOT because every valid prime
    /// modulus is below UINT64_MAX and a finite root is strictly less than p.
    static constexpr uint64_t INVALID_ROOT = std::numeric_limits<uint64_t>::max();

    /// 批量验证
    /// @param candidates 候选列表
    /// @return 成功验证的关系列表
    [[nodiscard]] std::vector<Relation>
    verify_batch(const std::vector<SieveCandidate>& candidates) {

        std::vector<Relation> relations;
        relations.reserve(candidates.size() / 10); // 估计约 10% 成功率

        for (const auto& cand : candidates) {
            auto rel = verify(cand);
            if (rel) {
                relations.push_back(std::move(*rel));
            }
        }

        return relations;
    }

    /// 获取统计快照
    [[nodiscard]] CofactorizerStats::Snapshot stats() const noexcept {
        return stats_.snapshot();
    }

    /// The step timings of this instance, in whole milliseconds. The counters
    /// are plain integers, so the caller reads them after the thread that
    /// called verify() ended.
    [[nodiscard]] CofactorStepTimings step_timings() const noexcept {
        return step_.timings();
    }

    /// 重置统计
    void reset_stats() noexcept {
        stats_.reset();
    }

private:
    const PolynomialContext& ctx_;
    const FactorBase& fb_;
    CofactorizerConfig config_;
    TrialDivider divider_;
    uint64_t large_prime_bound_;
    std::vector<Integer> coeffs_;
    CofactorizerStats stats_;
    // The step timings, separate from the atomic stats_ above.
    StepAccount step_;

    // The relation stores one column per occurrence. The usual short trial
    // result fits even if every exponent is the largest possible byte.
    static bool factor_columns_fit(const TrialDivisionResult& trial, size_t column_count) noexcept {
        constexpr size_t limit = Relation::MAX_SERIALIZED_FACTORS;
        if (trial.exponents.size() <= limit / UINT8_MAX) {
            return true;
        }
        size_t expanded = 0;
        for (size_t i = 0; i < trial.exponents.size(); ++i) {
            if (trial.factor_indices[i] < column_count) {
                expanded += trial.exponents[i];
                if (expanded > limit) {
                    return false;
                }
            }
        }
        return true;
    }

    /// 检查 cofactor 分类是否可接受
    [[nodiscard]] bool is_acceptable_cofactor(const CofactorClassification& cls) const noexcept {
        switch (cls.type) {
        case CofactorClass::Smooth:
            return true;

        case CofactorClass::Prime:
        case CofactorClass::PrimePower:
            return config_.allow_1lp;

        case CofactorClass::Semiprime:
            return config_.allow_2lp;

        case CofactorClass::ThreeLP:
            return config_.allow_3lp;

        case CofactorClass::Composite:
            // 3LP 分解尝试失败 (合数但 ECM 找不到 3 个 prime ≤ B) → 拒绝
            return false;

        case CofactorClass::TooLarge:
        case CofactorClass::Unknown:
            return false;

        default:
            return false;
        }
    }

    /// 添加大素数到关系（有理侧，无需根）
    [[nodiscard]] bool add_large_primes(Relation::LargePrimeList& list,
                                        const CofactorClassification& cls) const {
        const auto append = [&](uint64_t p, uint64_t exponent) {
            if (p < 2 || exponent > std::numeric_limits<uint8_t>::max()) {
                return false;
            }
            list.push_back(PrimePower{p, static_cast<uint8_t>(exponent)});
            return true;
        };

        switch (cls.type) {
        case CofactorClass::Prime:
            return append(cls.factor1, 1);

        case CofactorClass::PrimePower:
            return append(cls.factor1, cls.power);

        case CofactorClass::Semiprime:
            return append(cls.factor1, 1) && append(cls.factor2, 1);

        case CofactorClass::ThreeLP:
            return append(cls.factor1, 1) && append(cls.factor2, 1) && append(cls.factor3, 1);

        default:
            return true;
        }
    }

public:
    /// Check the Special-Q ideal identity without computing b^{-1} mod q.
    /// For a finite root, a == b*r (mod q); q | b identifies the projective
    /// root. Primality is reused for consecutive candidates with the same q.
    [[nodiscard]] static bool special_q_root_matches(int64_t a, uint64_t b, uint32_t q,
                                                     uint32_t root) noexcept {
        if (q < 2) {
            return false;
        }
        // Candidates from one lattice use the same q. Check each new modulus
        // before treating its residue as a prime ideal.
        static thread_local uint32_t last_prime = 0;
        if (q != last_prime) {
            if (!util::is_prime_u32(q))
                return false;
            last_prime = q;
        }

        const uint64_t b_mod = b % q;
        if (b_mod == 0) {
            return root == core::AlgebraicPrime::PROJECTIVE_ROOT;
        }
        if (root == core::AlgebraicPrime::PROJECTIVE_ROOT || root >= q) {
            return false;
        }

        const int64_t q_signed = static_cast<int64_t>(q);
        int64_t a_mod_signed = a % q_signed;
        if (a_mod_signed < 0) {
            a_mod_signed += q_signed;
        }

        // Both factors are below a uint32_t modulus, so their product fits
        // exactly in uint64_t even when q is near UINT32_MAX.
        const uint64_t expected = (b_mod * static_cast<uint64_t>(root)) % q;
        return static_cast<uint64_t>(a_mod_signed) == expected;
    }

    /// 计算代数侧大素数对应的根 r = a·b⁻¹ mod p
    /// 这是 f(x) mod p 的一个根，标识 p 上方的具体素理想 (p, α-r)
    /// 若 p | b,投影根 — 返回 AlgebraicPrime::PROJECTIVE_ROOT (UINT32_MAX,
    /// 与 FB 投影根列的 PrimeIdealKey 一致),让 matrix_builder 把这种 LP
    /// 与投影根理想合并到同一列。
    /// 对无效模数、不可逆 b 或无法用现有投影根哨兵表示的有限根，返回 INVALID_ROOT。
    /// 纯 static 工具,无实例状态依赖 → 对外暴露便于单元测试和外部调用。
    [[nodiscard]] static uint64_t compute_alg_lp_root(int64_t a, uint64_t b, uint64_t p) {
        if (p < 2) {
            return INVALID_ROOT;
        }
        // Large-prime roots identify prime ideals. A composite modulus may
        // still admit an inverse for b, but its residue is not a valid LP
        // root and must not enter relation metadata.
        if (!gnfs::util::is_prime_u64(p)) {
            return INVALID_ROOT;
        }
        if (b % p == 0) {
            return static_cast<uint64_t>(core::AlgebraicPrime::PROJECTIVE_ROOT);
        }
        const auto encode_finite_root = [](uint64_t root) {
            // A finite root equal to PROJECTIVE_ROOT cannot be represented in
            // the existing PrimePower contract without being misclassified.
            return root == static_cast<uint64_t>(core::AlgebraicPrime::PROJECTIVE_ROOT)
                       ? INVALID_ROOT
                       : root;
        };
        if (p <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            const int64_t p_signed = static_cast<int64_t>(p);
            const int64_t a_mod_signed = a % p_signed;
            const uint64_t a_mod =
                static_cast<uint64_t>(a_mod_signed < 0 ? a_mod_signed + p_signed : a_mod_signed);

            // b^{-1} mod p via extended GCD. All signed intermediates are
            // bounded by p, which is explicitly kept within int64_t here.
            const uint64_t b_mod = b % p;
            int64_t t = 0;
            int64_t nt = 1;
            int64_t r = p_signed;
            int64_t nr = static_cast<int64_t>(b_mod);
            while (nr != 0) {
                const int64_t quotient = r / nr;
                const int64_t next_t = t - quotient * nt;
                t = nt;
                nt = next_t;
                const int64_t next_r = r - quotient * nr;
                r = nr;
                nr = next_r;
            }
            if (r != 1) {
                return INVALID_ROOT;
            }
            const int64_t inverse_signed = t % p_signed;
            const uint64_t b_inv = static_cast<uint64_t>(
                inverse_signed < 0 ? inverse_signed + p_signed : inverse_signed);
            return encode_finite_root(gnfs::util::mul_mod_u64(a_mod, b_inv, p));
        }

        // Do not narrow p to int64_t. GMP handles the full uint64_t modulus
        // on LLP64 platforms as well as LP64, and gives us an explicit
        // no-inverse result for malformed/composite inputs.
        const Integer modulus(p);
        const Integer b_integer(b);
        Integer b_mod;
        Integer::mod(b_mod, b_integer, modulus);
        const Integer inverse = core::mod_inverse(b_mod, modulus);
        if (inverse.is_zero()) {
            return INVALID_ROOT;
        }

        const Integer a_integer(a);
        Integer a_mod;
        Integer::mod(a_mod, a_integer, modulus);
        if (a_mod.is_negative()) {
            a_mod += modulus;
        }
        Integer product = a_mod * inverse;
        Integer root;
        Integer::mod(root, product, modulus);
        return encode_finite_root(root.to_uint64());
    }

    /// 添加代数侧大素数（带正确的素理想根 r）
    [[nodiscard]] bool add_algebraic_large_primes(Relation::LargePrimeList& list,
                                                  const CofactorClassification& cls, int64_t a,
                                                  uint64_t b) const {
        const auto append = [&](uint64_t p, uint64_t exponent) {
            if (list.size() >= Relation::MAX_SERIALIZED_LARGE_PRIMES) {
                return false;
            }
            const uint64_t root = compute_alg_lp_root(a, b, p);
            if (root == INVALID_ROOT || exponent > std::numeric_limits<uint8_t>::max()) {
                return false;
            }
            list.push_back(PrimePower{p, root, static_cast<uint8_t>(exponent)});
            return true;
        };

        switch (cls.type) {
        case CofactorClass::Prime: {
            return append(cls.factor1, 1);
        }
        case CofactorClass::PrimePower: {
            return append(cls.factor1, cls.power);
        }
        case CofactorClass::Semiprime: {
            return append(cls.factor1, 1) && append(cls.factor2, 1);
        }
        case CofactorClass::ThreeLP: {
            return append(cls.factor1, 1) && append(cls.factor2, 1) && append(cls.factor3, 1);
        }
        default:
            return true;
        }
    }

    /// 更新统计
    void update_stats(const Relation& rel) {
        // Statistics follow the effective GF(2) LP support: even exponents and
        // repeated identical keys cancel instead of inflating the LP bucket.
        const size_t lp_count = relation::count_odd_large_prime_keys(rel);

        if (lp_count == 0) {
            stats_.full_relations.fetch_add(1, std::memory_order_relaxed);
        } else if (lp_count == 1) {
            stats_.partial_1lp.fetch_add(1, std::memory_order_relaxed);
        } else if (lp_count == 2) {
            stats_.partial_2lp.fetch_add(1, std::memory_order_relaxed);
        } else {
            // 3+ LPs (typically 3LP, may include rare 4LP if rat+alg both Semiprime)
            stats_.partial_3lp.fetch_add(1, std::memory_order_relaxed);
        }
    }
};

/// 便捷函数：验证单个候选
[[nodiscard]] inline std::optional<Relation> verify_candidate(const PolynomialContext& ctx,
                                                              const FactorBase& fb, int64_t a,
                                                              uint64_t b,
                                                              uint64_t large_prime_bound = 0) {

    CofactorizerConfig config;
    config.large_prime_bound = large_prime_bound;

    Cofactorizer cofactorizer(ctx, fb, config);
    return cofactorizer.verify(a, b);
}

} // namespace gnfs::cofactor
