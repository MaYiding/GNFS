#pragma once

#include "../core/integer.hpp"
#include "../util/bit_intrin.hpp"
#include "../util/primes.hpp"
#include "brent_pollard_rho.hpp"
#include "ecm.hpp"
#include "seed_provider.hpp"
#include "squfof.hpp"
#include "survival_predictor.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace gnfs::cofactor {

using core::Integer;

namespace detail {

/// Bit length of an unsigned uint64 value. Returns 0 for v == 0.
[[nodiscard]] inline uint64_t bit_length_u64(uint64_t v) noexcept {
    if (v == 0)
        return 0;
    // 64 - clz gives the position of the highest set bit + 1.
    return 64ULL - static_cast<uint64_t>(gnfs::util::clz64(v));
}

} // namespace detail

/// ENV-gate cache for `GNFS_COFACTOR_BRENT`. Parsed once (first call) and
/// cached. Returns true iff env is set to "1" (any other value disables).
[[nodiscard]] inline bool brent_pollard_enabled() {
    static const bool enabled = []() {
        const char* env = std::getenv("GNFS_COFACTOR_BRENT");
        return env != nullptr && env[0] == '1' && env[1] == '\0';
    }();
    return enabled;
}

/// Precomputed primes in [101, 65521] for trial division Phase 2.
/// ~6500 primes vs ~32K odd numbers — 4.7× fewer modular divisions.
[[nodiscard]] inline const std::vector<uint64_t>& get_mid_primes() {
    static const auto table = []() {
        std::vector<uint64_t> primes;
        primes.reserve(6600);
        // Sieve of Eratosthenes for [101, 65535]
        constexpr uint64_t LIMIT = 65536;
        std::vector<bool> is_prime(LIMIT + 1, true);
        is_prime[0] = is_prime[1] = false;
        for (uint64_t i = 2; i * i <= LIMIT; ++i) {
            if (is_prime[i]) {
                for (uint64_t j = i * i; j <= LIMIT; j += i)
                    is_prime[j] = false;
            }
        }
        for (uint64_t i = 101; i <= LIMIT; ++i) {
            if (is_prime[i])
                primes.push_back(i);
        }
        return primes;
    }();
    return table;
}

/// Cofactor 分类
enum class CofactorClass : uint8_t {
    Smooth = 0,     // cofactor = 1, 完全光滑
    Prime = 1,      // cofactor 是单个素数 (1LP)
    PrimePower = 2, // cofactor 是素数幂 p^k
    Semiprime = 3,  // cofactor = p * q (2LP)
    Composite = 4,  // 其他合数（无法分解或超 3LP space）
    TooLarge = 5,   // cofactor 超出大素数界限
    Unknown = 6,    // 无法确定
    ThreeLP = 7     // cofactor = p * q * r (3LP, 全部 ≤ B)
};

/// 分类结果
struct CofactorClassification {
    CofactorClass type = CofactorClass::Unknown;
    uint64_t factor1 = 0; // 第一个因子（如果适用）
    uint64_t factor2 = 0; // 第二个因子（如果适用）
    uint64_t factor3 = 0; // 第三个因子 (ThreeLP 时使用)
    uint8_t power = 1;    // 幂次（如果是素数幂）
};

/// 确定性 uint64 Miller-Rabin (零 GMP 分配)
///
/// 按数值范围选择前若干素数作为 witness，最多使用 2 至 37 的 12 个素数。
/// 前 12 个素数的最小强伪素数大于 2^64，因此覆盖全部 uint64 值域。
/// 参考: Sorenson and Webster, Theorem 1.1, https://arxiv.org/abs/1509.00864
[[nodiscard]] inline bool is_probable_prime_u64(uint64_t n, [[maybe_unused]] int rounds = 25) {
    if (n < 2)
        return false;
    if (n == 2 || n == 3 || n == 5 || n == 7 || n == 11 || n == 13 || n == 17)
        return true;
    if (n % 2 == 0 || n % 3 == 0 || n % 5 == 0)
        return false;
    // After excluding factors 2, 3, and 5, the first possible composite is 7^2.
    if (n < 7 * 7)
        return true;

    // Decompose n-1 = d · 2^r
    uint64_t d = n - 1;
    int r = 0;
    while ((d & 1) == 0) {
        d >>= 1;
        ++r;
    }

    // Modular exponentiation: base^exp mod mod.
    auto mod_pow = [](uint64_t base, uint64_t exp, uint64_t mod) -> uint64_t {
        uint64_t result = 1;
        base %= mod;
        while (exp > 0) {
            if (exp & 1)
                result = gnfs::util::mul_mod_u64(result, base, mod);
            exp >>= 1;
            base = gnfs::util::mul_mod_u64(base, base, mod);
        }
        return result;
    };

    // Single-witness MR test
    auto witness_test = [&](uint64_t a) -> bool {
        if (a % n == 0)
            return true; // trivial witness
        uint64_t x = mod_pow(a, d, n);
        if (x == 1 || x == n - 1)
            return true;
        for (int i = 1; i < r; ++i) {
            x = gnfs::util::mul_mod_u64(x, x, n);
            if (x == n - 1)
                return true;
        }
        return false;
    };

    // Deterministic Miller-Rabin for full uint64 range using prime bases:
    // n < 2,047:                          {2}
    // n < 1,373,653:                      {2, 3}
    // n < 25,326,001:                     {2, 3, 5}
    // n < 3,215,031,751:                  {2, 3, 5, 7}
    // n < 2,152,302,898,747:              {2, 3, 5, 7, 11}
    // n < 3,474,749,660,383:              {2, 3, 5, 7, 11, 13}
    // n < 341,550,071,728,321:            {2, 3, 5, 7, 11, 13, 17}
    // n < 3,825,123,056,546,413,051:      +19, 23
    // n < 2^64:                           +29, 31, 37 (twelve prime bases)
    constexpr uint64_t witnesses[] = {2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37};
    int num_witnesses;
    if (n < 2047ULL)
        num_witnesses = 1;
    else if (n < 1373653ULL)
        num_witnesses = 2;
    else if (n < 25326001ULL)
        num_witnesses = 3;
    else if (n < 3215031751ULL)
        num_witnesses = 4;
    else if (n < 2152302898747ULL)
        num_witnesses = 5;
    else if (n < 3474749660383ULL)
        num_witnesses = 6;
    else if (n < 341550071728321ULL)
        num_witnesses = 7;
    else if (n < 3825123056546413051ULL)
        num_witnesses = 9;
    else
        num_witnesses = 12;
    for (int i = 0; i < num_witnesses; ++i) {
        if (!witness_test(witnesses[i]))
            return false;
    }
    return true;
}

/// 检查一个数是否可能是素数（Miller-Rabin）
/// uint64 范围使用确定性 MR，大数使用 GMP probabilistic MR
[[nodiscard]] inline bool is_probable_prime(const Integer& n, int rounds = 25) {
    if (n.fits_uint64()) {
        return is_probable_prime_u64(n.to_uint64());
    }
    return n.is_probable_prime(rounds) > 0;
}

/// 检查是否是完全平方数
/// @param n 要检查的数
/// @param root 输出：如果是完全平方，存储平方根
/// @return true 如果是完全平方
[[nodiscard]] inline bool is_perfect_square(uint64_t n, uint64_t& root) {
    if (n == 0) {
        root = 0;
        return true;
    }

    uint64_t x = static_cast<uint64_t>(std::sqrt(static_cast<double>(n)));

    // 检查附近的值（浮点精度问题）
    for (uint64_t candidate = (x > 0 ? x - 1 : 0); candidate <= x + 1; ++candidate) {
        if (candidate * candidate == n) {
            root = candidate;
            return true;
        }
    }

    return false;
}

/// 检查是否是完全幂 n = b^k
/// @param n 要检查的数
/// @param base 输出：底数
/// @param exp 输出：指数
/// @return true 如果是完全幂
[[nodiscard]] inline bool is_perfect_power(uint64_t n, uint64_t& base, uint8_t& exp) {
    // n=0/1 不是有意义的"完全幂"。语义上 1=1^k 对任意 k 都成立,n=0 也病态。
    // 返回 false 避免下游 if(exp>1) 误判。
    if (n < 2)
        return false;

    // 检查是否是 2 的幂
    if ((n & (n - 1)) == 0) {
        base = 2;
        exp = 0;
        while (n > 1) {
            n >>= 1;
            ++exp;
        }
        if (exp < 2)
            return false; // n=2 本身不是幂
        return true;
    }

    // 检查小指数 (2 到 63)
    // std::pow(double, 1.0/k) 对 n > 2^53 有精度损失，
    // 所以对 round 结果的 b-1, b, b+1 三个候选都验证
    for (uint8_t k = 2; k <= 63; ++k) {
        double root = std::pow(static_cast<double>(n), 1.0 / k);
        uint64_t b_mid = static_cast<uint64_t>(std::round(root));

        if (b_mid < 2)
            break;

        for (uint64_t b_try = (b_mid > 2 ? b_mid - 1 : 2); b_try <= b_mid + 1; ++b_try) {
            uint64_t power = 1;
            bool overflow = false;

            for (uint8_t i = 0; i < k && !overflow; ++i) {
                if (power > UINT64_MAX / b_try) {
                    overflow = true;
                } else {
                    power *= b_try;
                }
            }

            if (!overflow && power == n) {
                base = b_try;
                exp = k;
                return true;
            }
        }
    }

    base = n;
    exp = 1;
    return false;
}

/// 使用 Pollard's rho 算法尝试分解
/// Brent variant with batch GCD (128-step accumulation)
///
/// 相比 Floyd + 逐步 GCD:
///   - Brent 减少 ~36% 函数求值（利用 2^k 步长周期探测）
///   - 批量 GCD 减少 ~128× gcd 调用（累乘后一次性检测）
///   - 当累积积恰好 ≡ 0 (mod n) 时自动回退逐步检测
///
/// @param n 要分解的数
/// @param max_iterations 最大函数求值次数（跨所有 c 值的总限额）
/// @return 找到的因子，如果失败返回 1
[[nodiscard]] inline uint64_t pollard_rho(uint64_t n, size_t max_iterations = 100000) {
    if (n < 2)
        return 1;
    if (n % 2 == 0)
        return 2;
    if (n % 3 == 0)
        return 3;

    auto gcd = [](uint64_t a, uint64_t b) -> uint64_t {
        while (b != 0) {
            uint64_t t = b;
            b = a % b;
            a = t;
        }
        return a;
    };

    constexpr size_t BATCH_SIZE = 128;

    // `max_iterations` is a total budget across every polynomial retry. Keep
    // this counter outside the retry loop so a caller cannot accidentally
    // multiply its requested work by the number of c values.
    size_t total_evals = 0;
    for (uint64_t c = 1; c <= 19; c += 2) {
        if (total_evals >= max_iterations)
            break;

        // Let the current polynomial use at most half of the remaining work,
        // reserving the other half for later retries. The final retry naturally
        // receives all remaining evaluations, and the function-level counter
        // remains the hard ceiling for every f(x) call.
        const size_t remaining_budget = max_iterations - total_evals;
        const size_t attempt_budget =
            remaining_budget / 2 + static_cast<size_t>(remaining_budget % 2 != 0);
        const size_t attempt_limit = total_evals + attempt_budget;

        auto f = [n, c](uint64_t x) -> uint64_t {
            return gnfs::util::add_mod_u64(gnfs::util::mul_mod_u64(x, x, n), c, n);
        };

        uint64_t x = 2, y = 2;
        uint64_t d = 1;
        uint64_t r = 1;  // Brent step size (doubles each phase)
        uint64_t q = 1;  // accumulated product for batch GCD
        uint64_t ys = 0; // save point for backtracking
        do {
            x = y;
            // Brent phase advance: create initial distance
            for (uint64_t i = 0; i < r && total_evals < attempt_limit; ++i, ++total_evals) {
                y = f(y);
            }

            // Accumulate |x - y| products, check gcd every BATCH_SIZE
            uint64_t k = 0;
            do {
                ys = y;
                uint64_t batch = std::min(static_cast<uint64_t>(BATCH_SIZE), r - k);
                for (uint64_t i = 0; i < batch && total_evals < attempt_limit; ++i, ++total_evals) {
                    y = f(y);
                    uint64_t diff = (x > y) ? x - y : y - x;
                    if (diff == 0) {
                        d = n;
                        break;
                    } // cycle without factor
                    q = gnfs::util::mul_mod_u64(q, diff, n);
                }
                if (q == 0) {
                    d = n;
                    break;
                } // product ≡ 0 (mod n)
                d = gcd(q, n);
                k += BATCH_SIZE;
            } while (k < r && d == 1);

            r *= 2;
        } while (d == 1 && total_evals < attempt_limit);

        // Backtrack: batch product was divisible by n, check individual steps
        if (d == n) {
            d = 1;
            size_t backtrack_steps = 0;
            constexpr size_t MAX_BACKTRACK = BATCH_SIZE * 2;
            while (d == 1 && backtrack_steps < MAX_BACKTRACK && total_evals < attempt_limit) {
                ys = f(ys);
                ++total_evals;
                uint64_t diff = (x > ys) ? x - ys : ys - x;
                if (diff == 0)
                    break;
                d = gcd(diff, n);
                ++backtrack_steps;
            }
        }

        if (d != 1 && d != n)
            return d;
    }

    return 1;
}

/// 尝试用 SQUFOF / Pollard rho 分解 c 找一个非平凡因子.
/// 仅用于 try_classify_three_lp 内部. 返回 1 表示找不到.
///
/// PERF: 此函数 ~1-2ms cost (SQUFOF iter cap + Pollard fallback). caller
/// 应该先用 has_small_factor() 过滤明显的"不可分" cofactors, 避免大量浪费.
[[nodiscard]] inline uint64_t try_find_one_factor_fast(uint64_t c) {
    if (c <= 1)
        return 1;
    constexpr uint64_t small_primes[] = {2,  3,  5,  7,  11, 13, 17, 19, 23, 29, 31, 37, 41,
                                         43, 47, 53, 59, 61, 67, 71, 73, 79, 83, 89, 97};
    for (uint64_t sp : small_primes) {
        if (c % sp == 0 && sp != c)
            return sp;
    }
    if (c < UINT64_C(0x100000000)) {
        const auto& mid = get_mid_primes();
        uint64_t limit = static_cast<uint64_t>(std::sqrt(static_cast<double>(c))) + 1;
        for (uint64_t p : mid) {
            if (p > limit)
                break;
            if (c % p == 0)
                return p;
        }
    }
    // SQUFOF 用 short iter cap 避免 3LP path 长时间 stall
    if (c < (UINT64_C(1) << 62)) {
        // Cap iterations more aggressively in 3LP path: 1000 vs 2000-20000 in normal path
        uint32_t lim = (c < (UINT64_C(1) << 40)) ? 1000 : (c < (UINT64_C(1) << 50)) ? 2000 : 5000;
        uint64_t f = SQUFOF::factor(c, lim);
        if (f != 1 && f != c)
            return f;
    }
    // Pollard rho with tight iter cap
    size_t max_iter = (c < (UINT64_C(1) << 40)) ? 5000 : 30000;
    uint64_t f = pollard_rho(c, max_iter);
    if (f != 1 && f != c)
        return f;
    return 1;
}

/// 快速预筛: 检查 c 是否有小素数因子 (≤ 97).
/// 用于 try_classify_three_lp 入口, 大多数 hard composite 3LP 候选会被这个
/// 筛选掉, 避免 SQUFOF/Pollard 的 ~1ms 浪费.
///
/// 注意: 3LP 实际场景 c = p*q*r where p,q,r prime ≤ B = 2^lp_bits. p,q,r 都
/// 可能 ≥ 1000 (lp_bits=23 时 typical), 所以 has_small_factor 返回 false 不
/// 等于"不能 3LP". 但 sieve 路径上 80%+ 的 cofactor 是 random composite, 这
/// 个 fast 拒绝节省大量浪费.
///
/// 经验权衡: lp_bits ≥ 23 (50d+) 时 typical 3LP cofactors 的 smallest prime
/// 平均 ~1000-100K, 不会被 small_primes 筛过 → fast path miss 大多数真 3LP.
/// 这是个 tradeoff: 节省 sieve overhead 是首要的, 接受少量 3LP loss.
[[nodiscard]] inline bool has_small_factor(uint64_t c, uint64_t bound = 97) {
    // 用前 10 个 smallest primes 已足够覆盖大多数 random composites
    constexpr uint64_t tiny_primes[] = {2, 3, 5, 7, 11, 13, 17, 19, 23, 29};
    for (uint64_t p : tiny_primes) {
        if (p > bound)
            break;
        if (c % p == 0)
            return true;
    }
    return false;
}

/// 尝试将 cofactor 分解为 3 个素数 (3LP)。
///
/// 前置: caller 已确认 cofactor 在 (B², B³] 区间, 且 fits_uint64.
/// 策略 (sieve-fast path):
///   1. 用 SQUFOF/Pollard 找第一个因子 f1 (no ECM).
///   2. 若 f1 prime 且 ≤ B, 分解 rest (再调一次 SQUFOF/Pollard).
///   3. 若 f1 composite, split 后检查是否构成 (p, q, rest).
///   4. 失败立即返回 nullopt — caller 会 reject relation.
///
/// PERF: 单次调用 ~1-2ms 即使失败. 高 sieve throughput 需要 caller (e.g.
/// classify_cofactor) 用 has_small_factor 作 fast pre-filter. 否则每个
/// algebraic cofactor reject 都 ~1ms wasted, 50K rejects/SQ → 50s 浪费.
[[nodiscard]] inline std::optional<CofactorClassification>
try_classify_three_lp(uint64_t c, uint64_t large_prime_bound) {
    if (c <= 1)
        return std::nullopt;

    uint64_t f1 = try_find_one_factor_fast(c);
    if (f1 == 1)
        return std::nullopt;
    uint64_t rest = c / f1;
    if (f1 * rest != c)
        return std::nullopt; // safety

    if (f1 > rest)
        std::swap(f1, rest);

    if (is_probable_prime_u64(f1)) {
        if (f1 > large_prime_bound)
            return std::nullopt;
        if (is_probable_prime_u64(rest)) {
            if (rest <= large_prime_bound) {
                CofactorClassification r;
                r.type = CofactorClass::Semiprime;
                r.factor1 = std::min(f1, rest);
                r.factor2 = std::max(f1, rest);
                return r;
            }
            return std::nullopt;
        }
        uint64_t f2 = try_find_one_factor_fast(rest);
        if (f2 == 1 || f2 == rest)
            return std::nullopt;
        uint64_t f3 = rest / f2;
        if (f2 * f3 != rest)
            return std::nullopt;
        if (!is_probable_prime_u64(f2) || !is_probable_prime_u64(f3))
            return std::nullopt;
        if (f2 > large_prime_bound || f3 > large_prime_bound)
            return std::nullopt;
        uint64_t a = f1, b = f2, d = f3;
        if (a > b)
            std::swap(a, b);
        if (b > d)
            std::swap(b, d);
        if (a > b)
            std::swap(a, b);
        CofactorClassification r;
        r.type = CofactorClass::ThreeLP;
        r.factor1 = a;
        r.factor2 = b;
        r.factor3 = d;
        return r;
    }

    uint64_t f1a = try_find_one_factor_fast(f1);
    if (f1a == 1 || f1a == f1)
        return std::nullopt;
    uint64_t f1b = f1 / f1a;
    if (f1a * f1b != f1)
        return std::nullopt;
    if (!is_probable_prime_u64(f1a) || !is_probable_prime_u64(f1b))
        return std::nullopt;
    if (f1a > large_prime_bound || f1b > large_prime_bound)
        return std::nullopt;
    if (!is_probable_prime_u64(rest))
        return std::nullopt;
    if (rest > large_prime_bound)
        return std::nullopt;
    uint64_t a = f1a, b = f1b, d = rest;
    if (a > b)
        std::swap(a, b);
    if (b > d)
        std::swap(b, d);
    if (a > b)
        std::swap(a, b);
    CofactorClassification r;
    r.type = CofactorClass::ThreeLP;
    r.factor1 = a;
    r.factor2 = b;
    r.factor3 = d;
    return r;
}

/// Thread time and call counts of the steps that classify a uint64 cofactor,
/// added over the cofactors of both sides.
///
/// classify_cofactor_impl_v1 runs these steps on a uint64 cofactor in the 2LP
/// window and adds each one to a counter that belongs to the calling thread
/// (detail::classify_step_counters()). A Cofactorizer adds the change of one
/// classification to the `classify` member of its CofactorStepTimings, so a
/// sum over the workers is the time on the threads that ran the steps. The
/// times are nanoseconds of std::chrono::steady_clock, and no counter enters
/// a decision. The 3LP window and the arbitrary-precision path count nothing.
struct ClassifyStepCounters final {
    /// The primality test of the cofactor.
    std::uint64_t prime_ns = 0;
    std::uint64_t prime_calls = 0;
    /// The perfect-power test, with the primality tests of the base it finds.
    std::uint64_t power_ns = 0;
    std::uint64_t power_calls = 0;
    /// The trial division by the 25 primes up to 97 and, below 2^32, by the
    /// primes up to 65521.
    std::uint64_t trial_ns = 0;
    std::uint64_t trial_calls = 0;
    /// SQUFOF. A call fails when it returns 1, and squfof_iters counts the
    /// forward iterations of every multiplier that the calls attempted.
    std::uint64_t squfof_ns = 0;
    std::uint64_t squfof_calls = 0;
    std::uint64_t squfof_fail = 0;
    std::uint64_t squfof_iters = 0;
    /// The seeded Brent stage, when its gate and budget let it run. A call
    /// fails when it yields no proper factor of the cofactor.
    std::uint64_t brent_ns = 0;
    std::uint64_t brent_calls = 0;
    std::uint64_t brent_fail = 0;
    /// The legacy Pollard rho, which fails when it returns 1.
    std::uint64_t rho_ns = 0;
    std::uint64_t rho_calls = 0;
    std::uint64_t rho_fail = 0;
    /// The ECM fallback.
    std::uint64_t ecm_ns = 0;
    std::uint64_t ecm_calls = 0;

    [[nodiscard]] bool operator==(const ClassifyStepCounters&) const = default;

    /// Adds the counters of `other` to these.
    void accumulate(const ClassifyStepCounters& other) noexcept {
        prime_ns += other.prime_ns;
        prime_calls += other.prime_calls;
        power_ns += other.power_ns;
        power_calls += other.power_calls;
        trial_ns += other.trial_ns;
        trial_calls += other.trial_calls;
        squfof_ns += other.squfof_ns;
        squfof_calls += other.squfof_calls;
        squfof_fail += other.squfof_fail;
        squfof_iters += other.squfof_iters;
        brent_ns += other.brent_ns;
        brent_calls += other.brent_calls;
        brent_fail += other.brent_fail;
        rho_ns += other.rho_ns;
        rho_calls += other.rho_calls;
        rho_fail += other.rho_fail;
        ecm_ns += other.ecm_ns;
        ecm_calls += other.ecm_calls;
    }

    /// The counters that were added to this value after `earlier` held it.
    [[nodiscard]] ClassifyStepCounters
    change_since(const ClassifyStepCounters& earlier) const noexcept {
        ClassifyStepCounters change;
        change.prime_ns = prime_ns - earlier.prime_ns;
        change.prime_calls = prime_calls - earlier.prime_calls;
        change.power_ns = power_ns - earlier.power_ns;
        change.power_calls = power_calls - earlier.power_calls;
        change.trial_ns = trial_ns - earlier.trial_ns;
        change.trial_calls = trial_calls - earlier.trial_calls;
        change.squfof_ns = squfof_ns - earlier.squfof_ns;
        change.squfof_calls = squfof_calls - earlier.squfof_calls;
        change.squfof_fail = squfof_fail - earlier.squfof_fail;
        change.squfof_iters = squfof_iters - earlier.squfof_iters;
        change.brent_ns = brent_ns - earlier.brent_ns;
        change.brent_calls = brent_calls - earlier.brent_calls;
        change.brent_fail = brent_fail - earlier.brent_fail;
        change.rho_ns = rho_ns - earlier.rho_ns;
        change.rho_calls = rho_calls - earlier.rho_calls;
        change.rho_fail = rho_fail - earlier.rho_fail;
        change.ecm_ns = ecm_ns - earlier.ecm_ns;
        change.ecm_calls = ecm_calls - earlier.ecm_calls;
        return change;
    }
};

namespace detail {

/// The classification counters of the calling thread.
///
/// The classification adds to them and never resets them, so a reader takes
/// the value before and after its calls and keeps the difference.
[[nodiscard]] inline ClassifyStepCounters& classify_step_counters() noexcept {
    thread_local ClassifyStepCounters counters;
    return counters;
}

struct SeededCofactorRandomnessV1 final {
    CofactorAttemptCoordinates coordinates{};
    CofactorSide side = CofactorSide::rational;
    const CofactorSeedProvider* provider = nullptr;
    std::uint32_t ecm_brent_suyama_degree = 0;
    bool brent_pollard_enabled = false;
    BrentPollardRho::EvaluationBudgetV1 brent_pollard_budget{};
};

inline void validate_seeded_cofactor_randomness_v1(CofactorSide side,
                                                   std::uint32_t ecm_brent_suyama_degree) {
    switch (side) {
    case CofactorSide::rational:
    case CofactorSide::algebraic:
        break;
    default:
        throw std::invalid_argument("unknown seeded cofactor side");
    }
    if (ecm_brent_suyama_degree != 0 &&
        !brent_suyama::is_supported_degree(ecm_brent_suyama_degree)) {
        throw std::invalid_argument("seeded cofactor Brent-Suyama degree is unsupported");
    }
}

[[nodiscard]] inline std::optional<Integer>
quick_factor_with_seeded_randomness_v1(const Integer& cofactor,
                                       const SeededCofactorRandomnessV1* randomness) {
    if (randomness == nullptr) {
        return ECM::quick_factor(cofactor);
    }
    if (randomness->provider == nullptr) {
        throw std::invalid_argument("seeded cofactor randomness requires a provider");
    }

    const CofactorAttemptContext attempt = make_cofactor_attempt_context_v1(
        cofactor, randomness->coordinates, randomness->side,
        CofactorRandomDomainV1::ecm_curve_schedule,
        COFACTOR_ECM_CURVE_SCHEDULE_ALGORITHM_IDENTITY_V1, *randomness->provider);
    const ECM::DeterministicCurveSchedule schedule =
        ECM::make_deterministic_curve_schedule(COFACTOR_ECM_QUICK_CURVE_COUNT_V1, attempt);
    return ECM::quick_factor(cofactor, schedule, randomness->ecm_brent_suyama_degree);
}

/// Whether the Brent stage of the uint64 semiprime path runs. The legacy
/// path needs its cached GNFS_COFACTOR_BRENT gate, the explicit seeded path
/// its own flag and a nonzero evaluation budget.
[[nodiscard]] inline bool brent_stage_enabled_v1(const SeededCofactorRandomnessV1* randomness) {
    if (randomness == nullptr) {
        return brent_pollard_enabled();
    }
    return randomness->brent_pollard_enabled &&
           randomness->brent_pollard_budget.max_function_evaluations != 0;
}

[[nodiscard]] inline std::optional<std::pair<Integer, Integer>>
brent_split_with_seeded_randomness_v1(std::uint64_t cofactor, std::uint64_t legacy_budget,
                                      const SeededCofactorRandomnessV1* randomness) {
    if (!brent_stage_enabled_v1(randomness)) {
        return std::nullopt;
    }
    if (randomness == nullptr) {
        return BrentPollardRho::split(Integer(cofactor), legacy_budget, /*seed=*/1);
    }
    if (randomness->provider == nullptr) {
        throw std::invalid_argument("seeded cofactor randomness requires a provider");
    }

    const Integer cofactor_integer(cofactor);
    const CofactorAttemptContext attempt = make_cofactor_attempt_context_v1(
        cofactor_integer, randomness->coordinates, randomness->side,
        CofactorRandomDomainV1::brent_pollard_rho,
        COFACTOR_BRENT_POLLARD_RHO_SCHEDULE_ALGORITHM_IDENTITY_V1, *randomness->provider);
    const BrentPollardRho::Seed256RetryScheduleV1 schedule =
        BrentPollardRho::make_seed256_retry_schedule_v1(cofactor_integer,
                                                        randomness->brent_pollard_budget, attempt);
    BrentPollardRho::SplitOutcomeV1 outcome =
        BrentPollardRho::split_seeded_v1(cofactor_integer, schedule);
    return std::move(outcome.factors);
}

/// Find an inexpensive uint64 divisor of an arbitrary-precision cofactor.
///
/// The Integer 3LP path is only entered for a cofactor above B², so a short
/// trial-division pass is cheap insurance for the common case with a small
/// large-prime.  The caller supplies the expensive (ECM or seeded ECM) fallback.
[[nodiscard]] inline std::optional<Integer>
find_small_integer_factor_for_three_lp(const Integer& value) {
    constexpr uint64_t small_primes[] = {2,  3,  5,  7,  11, 13, 17, 19, 23, 29, 31, 37, 41,
                                         43, 47, 53, 59, 61, 67, 71, 73, 79, 83, 89, 97};
    for (uint64_t p : small_primes) {
        if (mpz_divisible_ui_p(value.get_mpz(), p) != 0)
            return Integer(p);
    }
    for (uint64_t p : get_mid_primes()) {
        if (mpz_divisible_ui_p(value.get_mpz(), p) != 0)
            return Integer(p);
    }
    return std::nullopt;
}

/// Classify an arbitrary-precision cofactor in the 3LP-only window.
///
/// `find_factor` must return a proper divisor or nullopt.  Keeping that
/// operation injectable lets the ambient path use ECM while the seeded path
/// retains its algorithm-bound deterministic curve schedule.
template <typename FindFactor>
[[nodiscard]] inline std::optional<CofactorClassification>
try_classify_three_lp_integer_impl(const Integer& cofactor, uint64_t large_prime_bound,
                                   FindFactor&& find_factor) {
    if (cofactor <= Integer(static_cast<uint64_t>(1)))
        return std::nullopt;

    const Integer bound(static_cast<unsigned long long>(large_prime_bound));
    const Integer bound_sq = bound * bound;
    const Integer bound_cube = bound_sq * bound;
    if (cofactor.compare(bound_sq) <= 0 || cofactor.compare(bound_cube) > 0)
        return std::nullopt;

    // A B³ boundary formed by a prime B is a valid repeated-factor 3LP.  Brent
    // rho intentionally skips perfect powers, so recognize exact cubes first.
    Integer cube_root;
    if (mpz_root(cube_root.get_mpz(), cofactor.get_mpz(), 3) != 0 &&
        cube_root.compare(Integer(static_cast<uint64_t>(1))) > 0 &&
        cube_root.is_probable_prime() > 0 && cube_root.fits_uint64() &&
        cube_root.compare(bound) <= 0) {
        const uint64_t factor = cube_root.to_uint64();
        CofactorClassification result;
        result.type = CofactorClass::ThreeLP;
        result.factor1 = factor;
        result.factor2 = factor;
        result.factor3 = factor;
        return result;
    }

    std::vector<Integer> factors;
    factors.reserve(3);
    auto split = [&](auto&& self, const Integer& value) -> bool {
        if (value.is_one())
            return true;
        if (value.is_probable_prime() > 0) {
            if (factors.size() >= 3 || !value.fits_uint64())
                return false;
            factors.push_back(value.clone());
            return true;
        }
        if (factors.size() >= 3)
            return false;

        // Handle repeated prime factors without relying on rho's perfect-power
        // behavior.  For a 3LP candidate only an exact cube can add three roots.
        Integer root;
        if (mpz_root(root.get_mpz(), value.get_mpz(), 3) != 0 &&
            root.compare(Integer(static_cast<uint64_t>(1))) > 0) {
            const size_t before = factors.size();
            if (self(self, root) && self(self, root) && self(self, root))
                return true;
            factors.resize(before);
            return false;
        }

        auto divisor = find_factor(value);
        if (!divisor || divisor->compare(Integer(static_cast<uint64_t>(1))) <= 0 ||
            divisor->compare(value) >= 0)
            return false;
        Integer remainder;
        if (mpz_divisible_p(value.get_mpz(), divisor->get_mpz()) == 0)
            return false;
        mpz_divexact(remainder.get_mpz(), value.get_mpz(), divisor->get_mpz());

        const size_t before = factors.size();
        if (!self(self, *divisor) || !self(self, remainder)) {
            factors.resize(before);
            return false;
        }
        return true;
    };

    if (!split(split, cofactor) || factors.size() != 3)
        return std::nullopt;

    std::array<uint64_t, 3> values{};
    Integer product(static_cast<uint64_t>(1));
    for (size_t i = 0; i < factors.size(); ++i) {
        if (!factors[i].fits_uint64() || factors[i].compare(bound) > 0 ||
            factors[i].is_probable_prime() <= 0)
            return std::nullopt;
        values[i] = factors[i].to_uint64();
        product *= factors[i];
    }
    if (product.compare(cofactor) != 0)
        return std::nullopt;

    std::sort(values.begin(), values.end());
    CofactorClassification result;
    result.type = CofactorClass::ThreeLP;
    result.factor1 = values[0];
    result.factor2 = values[1];
    result.factor3 = values[2];
    return result;
}

/// Internal classification implementation shared by the legacy and explicit
/// deterministic-seed entry points.
///
/// The randomness pointer is null for the legacy path and non-null only for
/// the explicit V1 provider path.
/// 分类 cofactor
/// @param cofactor 剩余的未分解部分
/// @param large_prime_bound 大素数上界
/// @param allow_3lp 是否尝试 3LP 分解 (默认 false: 保留旧行为)
/// @param smoothness_bound 光滑界 B（用于 survival predictor，0 = 禁用 predictor）
/// @return 分类结果
[[nodiscard]] inline CofactorClassification
classify_cofactor_impl_v1(const Integer& cofactor, uint64_t large_prime_bound, bool allow_3lp,
                          uint64_t smoothness_bound,
                          const SeededCofactorRandomnessV1* seeded_randomness) {

    CofactorClassification result;

    // Survival predictor early reject (default OFF via ENV).
    // Inserted BEFORE trial division / SQUFOF / ECM. Only takes effect when:
    //   GNFS_SURVIVAL_FILTER=1 + GNFS_SURVIVAL_THRESHOLD > 0
    //   + smoothness_bound > 0 (caller supplied real B).
    // When all conditions hold and Dickman estimate < threshold, return
    // TooLarge (treats cofactor as too large to be smooth).
    //
    // When predictor is enabled but does NOT reject, we record at the end
    // whether the cofactor turned out smooth (pass_smooth) or not
    // (pass_failed). The predictor_passed flag below propagates that
    // intent.
    const bool survival_predictor_active =
        smoothness_bound > 0 && survival_filter_enabled() && survival_threshold() > 0.0;
    if (survival_predictor_active) {
        const uint64_t c_bits = cofactor.fits_uint64()
                                    ? detail::bit_length_u64(cofactor.to_uint64())
                                    : static_cast<uint64_t>(mpz_sizeinbase(cofactor.get_mpz(), 2));
        const uint64_t B_bits = detail::bit_length_u64(smoothness_bound);
        const uint64_t LP_bits = detail::bit_length_u64(large_prime_bound);
        if (should_reject_cofactor(c_bits, B_bits, LP_bits)) {
            survival_stats().record_reject();
            result.type = CofactorClass::TooLarge;
            return result;
        }
    }

    // RAII-style stats updater: records pass_smooth or pass_failed when the
    // predictor was active and we didn't reject. Triggered on every return
    // path of classify_cofactor (including exceptions).
    struct PassRecorder {
        bool active;
        const CofactorClassification* result_ref;
        ~PassRecorder() {
            if (!active)
                return;
            // pass_smooth covers Smooth / Prime / PrimePower / Semiprime / ThreeLP
            // pass_failed covers TooLarge / Composite / Unknown
            switch (result_ref->type) {
            case CofactorClass::Smooth:
            case CofactorClass::Prime:
            case CofactorClass::PrimePower:
            case CofactorClass::Semiprime:
            case CofactorClass::ThreeLP:
                survival_stats().record_pass_smooth();
                break;
            case CofactorClass::TooLarge:
            case CofactorClass::Composite:
            case CofactorClass::Unknown:
            default:
                survival_stats().record_pass_failed();
                break;
            }
        }
    };
    PassRecorder pass_recorder{survival_predictor_active, &result};

    // 检查是否为 1
    if (cofactor.fits_uint64()) {
        uint64_t c = cofactor.to_uint64();

        if (c == 1) {
            result.type = CofactorClass::Smooth;
            return result;
        }

        // 检查是否超出 2LP 界限 (overflow-safe for large B)
        if (gnfs::util::u64_gt_square(c, large_prime_bound)) {
            // c > B²: 进 3LP 空间
            if (allow_3lp) {
                // 检查上界 B³.
                if (gnfs::util::u64_gt_cube(c, large_prime_bound)) {
                    result.type = CofactorClass::TooLarge;
                    return result;
                }
                // c ≤ B³ 且非素数 (后面会检测) → 尝试 3LP
                // 注意: c 也可能是 prime in (B, B²-something) — 实际不可能, 因 c > B²
                // 所以一定是合数
                if (auto three = try_classify_three_lp(c, large_prime_bound)) {
                    // Keep the local result in sync before PassRecorder runs
                    // on scope exit; returning the temporary directly would
                    // misclassify a successful 3LP predictor pass as failed.
                    result = *three;
                    return result;
                }
                // 3LP 分解失败 → Composite (caller 决定是否接受)
                result.type = CofactorClass::Composite;
                return result;
            }
            result.type = CofactorClass::TooLarge;
            return result;
        }

        // The steps below add their time and their calls to the counters of
        // this thread. One read of the clock ends a step and starts the next:
        // a cofactor that is prime costs two reads, one that reaches ECM
        // seven, and a cofactor of 1 none. No counter enters a decision.
        ClassifyStepCounters& steps = classify_step_counters();
        auto step_started = std::chrono::steady_clock::now();
        const auto end_step = [&step_started](std::uint64_t& nanoseconds) {
            const auto now = std::chrono::steady_clock::now();
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::nanoseconds>(now - step_started).count();
            nanoseconds += elapsed > 0 ? static_cast<std::uint64_t>(elapsed) : 0;
            step_started = now;
        };

        // 检查是否是素数
        const bool c_is_prime = is_probable_prime_u64(c);
        end_step(steps.prime_ns);
        ++steps.prime_calls;
        if (c_is_prime) {
            if (c <= large_prime_bound) {
                result.type = CofactorClass::Prime;
                result.factor1 = c;
            } else {
                result.type = CofactorClass::TooLarge;
            }
            return result;
        }

        // 检查是否是素数幂
        {
            uint64_t base;
            uint8_t exp;
            const bool is_power = is_perfect_power(c, base, exp);
            ++steps.power_calls;
            if (is_power && exp > 1) {
                for (;;) {
                    if (is_probable_prime_u64(base)) {
                        end_step(steps.power_ns);
                        if (base <= large_prime_bound) {
                            result.type = CofactorClass::PrimePower;
                            result.factor1 = base;
                            result.power = exp;
                            return result;
                        } else {
                            result.type = CofactorClass::TooLarge;
                            return result;
                        }
                    }
                    // The first representation can have a composite base:
                    // 3^12 is found as 729^2, then 27^4, and finally 3^12.
                    // Keep reducing the base until it is prime or not a power.
                    uint64_t nested_base;
                    uint8_t nested_exp;
                    const bool nested_is_power = is_perfect_power(base, nested_base, nested_exp);
                    ++steps.power_calls;
                    if (!nested_is_power)
                        break;
                    base = nested_base;
                    // A uint64 value with base >= 2 has total exponent <= 63.
                    exp = static_cast<uint8_t>(exp * nested_exp);
                }
            }
        }
        end_step(steps.power_ns);

        // 检查是否是半素数 (p * q)
        // Layered strategy: trial division by the small and the mid primes,
        // then Pollard rho, SQUFOF, and ECM.
        {
            // Phase 1: 小素数预筛 (2,3,5,...,97)
            // 很多 semiprime 有小因子，25 次除法比 Pollard rho 快 100-1000×
            constexpr uint64_t small_primes[] = {2,  3,  5,  7,  11, 13, 17, 19, 23, 29, 31, 37, 41,
                                                 43, 47, 53, 59, 61, 67, 71, 73, 79, 83, 89, 97};
            uint64_t factor = 1;
            for (uint64_t sp : small_primes) {
                if (c % sp == 0) {
                    factor = sp;
                    break;
                }
            }

            // Phase 2: 素数表试除到 sqrt(c) — 只测素数 (was: 全奇数)
            // 对 c < 2^32 (sqrt < 2^16)，用 [101..65521] 的素数试除
            if (factor == 1 && c < UINT64_C(0x100000000)) {
                static const auto& mid_primes = get_mid_primes();
                uint64_t limit = static_cast<uint64_t>(std::sqrt(static_cast<double>(c))) + 1;
                for (uint64_t p : mid_primes) {
                    if (p > limit)
                        break;
                    if (c % p == 0) {
                        factor = p;
                        break;
                    }
                }
            }
            end_step(steps.trial_ns);
            ++steps.trial_calls;

            // Phase 3: Pollard rho comes before SQUFOF. In the 2LP window
            // (c <= B^2) a cofactor with two prime factors has the smaller one
            // at most sqrt(c), hence at most B, and rho finds a prime factor
            // p after about 1.2 * sqrt(p) evaluations of f, a few nanoseconds
            // each: about 3,500 for p near B = 2^23, the bound of a 50-digit
            // run. The budgets keep their values, and the first polynomial
            // gets half of each: 5,000 evaluations below 2^40, where p is
            // below 2^20, and 50,000 above. That budget was measured, with a
            // line-by-line port of pollard_rho() to Python, on balanced
            // semiprimes p * q with p and q in [B/2, B) only: none of 120
            // exhausted it below 2^40 or at B = 2^23 and 2^26, and from
            // B = 2^28 on a growing share did (2, 16, and 40 of 120 at 2^28,
            // 2^29, and 2^30, the largest lp_bits); such a cofactor goes on
            // to SQUFOF and ECM as before. With SQUFOF first, a 50-digit run
            // with B = 2^23 spent 96% of its cofactorization time in this
            // classification, 0.94 ms per candidate: a composite that SQUFOF
            // does not split costs the iteration cap on each of its eleven
            // multipliers before rho runs. ClassifyStepCounters shows how
            // often each stage runs and fails. Every method stays in the
            // chain, so a cofactor keeps its class and factors: they depend
            // on the factorization alone.
            //
            // Phase 3a: BrentPollardRho. The legacy path keeps its cached
            // GNFS_COFACTOR_BRENT gate and fixed integer seed. The explicit
            // path consumes only its frozen gate, budget, and Seed256 provider.
            if (factor == 1 && brent_stage_enabled_v1(seeded_randomness)) {
                const uint64_t bp_max = (c < (UINT64_C(1) << 40)) ? 20000 : 200000;
                auto sp = brent_split_with_seeded_randomness_v1(c, bp_max, seeded_randomness);
                if (sp && sp->first.fits_uint64()) {
                    uint64_t f = sp->first.to_uint64();
                    if (f > 1 && f < c && c % f == 0) {
                        factor = f;
                    }
                }
                ++steps.brent_calls;
                if (factor == 1) {
                    ++steps.brent_fail;
                }
                end_step(steps.brent_ns);
            }

            // Phase 3b: Pollard rho (Brent variant)
            if (factor == 1) {
                size_t max_iter = (c < (UINT64_C(1) << 40)) ? 10000 : 100000;
                factor = pollard_rho(c, max_iter);
                ++steps.rho_calls;
                if (factor == 1) {
                    ++steps.rho_fail;
                }
                end_step(steps.rho_ns);
            }

            // Phase 4: SQUFOF (O(N^{1/4})), after both rho stages.
            // Limit iterations: for 2LP cofactors (~10^12), O(N^{1/4}) ≈ 1000 iters.
            // Cap at 2000 to avoid spending too long on hard composites.
            if (factor == 1 && c < (UINT64_C(1) << 62)) {
                uint32_t squfof_limit = (c < (UINT64_C(1) << 40))   ? 2000
                                        : (c < (UINT64_C(1) << 50)) ? 5000
                                                                    : 20000;
                // The diagnostics variant returns what factor() returns and
                // counts the forward iteration of every multiplier it tried.
                SQUFOF::Diagnostics diagnostics;
                factor = SQUFOF::factor_with_diagnostics(c, squfof_limit, diagnostics);
                for (const auto& slot : diagnostics.slots) {
                    steps.squfof_iters += slot.forward_iterations;
                }
                ++steps.squfof_calls;
                if (factor == 1) {
                    ++steps.squfof_fail;
                }
                end_step(steps.squfof_ns);
            }

            if (factor != 1 && factor != c) {
                uint64_t other = c / factor;
                if (is_probable_prime_u64(factor) && is_probable_prime_u64(other)) {
                    if (factor <= large_prime_bound && other <= large_prime_bound) {
                        result.type = CofactorClass::Semiprime;
                        result.factor1 = std::min(factor, other);
                        result.factor2 = std::max(factor, other);
                        return result;
                    }
                }
                result.type = CofactorClass::Composite;
                return result;
            }
        }

        // Phase 5: the ECM fallback, after both rho stages and SQUFOF failed
        {
            Integer c_int(static_cast<unsigned long long>(c));
            auto ecm_result = quick_factor_with_seeded_randomness_v1(c_int, seeded_randomness);
            ++steps.ecm_calls;
            end_step(steps.ecm_ns);
            if (ecm_result && ecm_result->fits_uint64()) {
                uint64_t f1 = ecm_result->to_uint64();
                if (f1 != 1 && f1 != c) {
                    uint64_t f2 = c / f1;
                    if (is_probable_prime_u64(f1) && is_probable_prime_u64(f2)) {
                        if (f1 <= large_prime_bound && f2 <= large_prime_bound) {
                            result.type = CofactorClass::Semiprime;
                            result.factor1 = std::min(f1, f2);
                            result.factor2 = std::max(f1, f2);
                            return result;
                        }
                    }
                    result.type = CofactorClass::Composite;
                    return result;
                }
            }
        }

        // 所有分解方法均失败
        result.type = CofactorClass::Composite;
        return result;
    }

    // 大数情况 - 超出 uint64_t
    // 先检查是否是素数
    if (is_probable_prime(cofactor)) {
        // 大素数，检查是否在界限内 (用 Integer 比较)
        Integer lp_int(static_cast<unsigned long long>(large_prime_bound));
        if (cofactor.compare(lp_int) <= 0) {
            result.type = CofactorClass::Prime;
            // factor1/factor2 无法存储大数，但 type 正确
            return result;
        }
        result.type = CofactorClass::TooLarge;
        return result;
    }

    // 检查是否在 B^2 范围内. Build B as a full-width Integer because
    // unsigned long is only 32 bits under Windows LLP64.
    const Integer lp_int(static_cast<unsigned long long>(large_prime_bound));
    Integer lp_sq;
    mpz_mul(lp_sq.get_mpz(), lp_int.get_mpz(), lp_int.get_mpz());
    if (cofactor.compare(lp_sq) > 0) {
        // Integer cofactor in the 3LP window.  Every accepted factor remains
        // uint64 because the configured large-prime bound is uint64_t, while
        // their product may exceed UINT64_MAX (up to B³).
        if (allow_3lp) {
            Integer lp_cube;
            mpz_mul(lp_cube.get_mpz(), lp_sq.get_mpz(), lp_int.get_mpz());
            if (cofactor.compare(lp_cube) > 0) {
                result.type = CofactorClass::TooLarge;
                return result;
            }

            auto find_factor = [seeded_randomness](const Integer& value) -> std::optional<Integer> {
                if (auto small = find_small_integer_factor_for_three_lp(value))
                    return small;
                return quick_factor_with_seeded_randomness_v1(value, seeded_randomness);
            };
            if (auto three =
                    try_classify_three_lp_integer_impl(cofactor, large_prime_bound, find_factor)) {
                // See the uint64 path above: PassRecorder observes `result`
                // during destruction, so preserve the successful class.
                result = *three;
                return result;
            }
            result.type = CofactorClass::Composite;
            return result;
        }
        result.type = CofactorClass::TooLarge;
        return result;
    }

    // A residual in the B^2 window can still be a prime power above uint64.
    // Do not rely on ECM to split it into two primes: p^k with k > 2 can
    // never satisfy that condition. The uint64 bound limits this branch to
    // 128 bits, so every possible exponent is representable in result.power.
    if (cofactor.is_positive() && mpz_perfect_power_p(cofactor.get_mpz()) != 0) {
        Integer root;
        const size_t bits = mpz_sizeinbase(cofactor.get_mpz(), 2);
        for (unsigned long exponent = 2; exponent < bits; ++exponent) {
            if (mpz_root(root.get_mpz(), cofactor.get_mpz(), exponent) == 0 ||
                !is_probable_prime(root))
                continue;
            if (root.compare(lp_int) > 0) {
                result.type = CofactorClass::TooLarge;
                return result;
            }
            result.type = CofactorClass::PrimePower;
            result.factor1 = root.to_uint64();
            result.power = static_cast<uint8_t>(exponent);
            return result;
        }
    }

    // 尝试 ECM 分解
    auto ecm_result = quick_factor_with_seeded_randomness_v1(cofactor, seeded_randomness);
    if (ecm_result) {
        Integer other;
        mpz_divexact(other.get_mpz(), cofactor.get_mpz(), ecm_result->get_mpz());

        // 检查两个因子是否都是素数且在界限内
        if (is_probable_prime(*ecm_result) && is_probable_prime(other) &&
            ecm_result->compare(lp_int) <= 0 && other.compare(lp_int) <= 0) {
            result.type = CofactorClass::Semiprime;
            // 尝试将因子存储为 uint64_t (如果可能)
            if (ecm_result->fits_uint64() && other.fits_uint64()) {
                result.factor1 = std::min(ecm_result->to_uint64(), other.to_uint64());
                result.factor2 = std::max(ecm_result->to_uint64(), other.to_uint64());
            }
            return result;
        }
    }

    // ECM 也失败了
    result.type = CofactorClass::Composite;
    return result;
}

} // namespace detail

/// Try to classify an arbitrary-precision cofactor as a 3LP product.
///
/// The result stores factors in the existing uint64_t fields because each
/// accepted factor is bounded by `large_prime_bound`; only the product needs
/// arbitrary precision.  Cofactors outside `(B², B³]` or with a factor above
/// `B` return nullopt.
[[nodiscard]] inline std::optional<CofactorClassification>
try_classify_three_lp(const Integer& cofactor, uint64_t large_prime_bound) {
    const Integer bound(static_cast<unsigned long long>(large_prime_bound));
    const Integer bound_sq = bound * bound;
    const Integer bound_cube = bound_sq * bound;
    if (cofactor.compare(bound_sq) <= 0 || cofactor.compare(bound_cube) > 0)
        return std::nullopt;

    if (cofactor.fits_uint64())
        return try_classify_three_lp(cofactor.to_uint64(), large_prime_bound);

    auto find_factor = [](const Integer& value) -> std::optional<Integer> {
        if (auto small = detail::find_small_integer_factor_for_three_lp(value))
            return small;
        return ECM::quick_factor(value);
    };
    return detail::try_classify_three_lp_integer_impl(cofactor, large_prime_bound, find_factor);
}

/// Classify a cofactor using the legacy ambient ECM policy.
[[nodiscard]] inline CofactorClassification classify_cofactor(const Integer& cofactor,
                                                              uint64_t large_prime_bound,
                                                              bool allow_3lp = false,
                                                              uint64_t smoothness_bound = 0) {
    return detail::classify_cofactor_impl_v1(cofactor, large_prime_bound, allow_3lp,
                                             smoothness_bound, nullptr);
}

/// Classify a cofactor with lazy, algorithm-bound randomness.
///
/// The provider is not called on deterministic exits. If classification
/// reaches an enabled Brent stage or an ECM fallback, each stage derives one
/// domain-separated V1 request from the residual cofactor, stable candidate
/// coordinates, and side. A disabled or zero-budget Brent stage makes no
/// request. Provider exceptions propagate; this path never falls back to
/// ambient entropy.
///
/// V1 intentionally inserts seeded Brent only at the existing uint64
/// semiprime stage. Larger Integer cofactors retain the existing seeded
/// direct-to-ECM path. A nonzero smoothness bound can still activate the
/// existing ambient survival-predictor policy.
[[nodiscard]] inline CofactorClassification classify_cofactor_seeded_with_brent_v1(
    const Integer& cofactor, uint64_t large_prime_bound, bool allow_3lp, uint64_t smoothness_bound,
    CofactorAttemptCoordinates coordinates, CofactorSide side, const CofactorSeedProvider& provider,
    std::uint32_t ecm_brent_suyama_degree, bool brent_pollard_enabled,
    std::uint64_t brent_pollard_max_function_evaluations) {
    detail::validate_seeded_cofactor_randomness_v1(side, ecm_brent_suyama_degree);
    const detail::SeededCofactorRandomnessV1 randomness{
        .coordinates = coordinates,
        .side = side,
        .provider = &provider,
        .ecm_brent_suyama_degree = ecm_brent_suyama_degree,
        .brent_pollard_enabled = brent_pollard_enabled,
        .brent_pollard_budget =
            BrentPollardRho::EvaluationBudgetV1{brent_pollard_max_function_evaluations},
    };
    return detail::classify_cofactor_impl_v1(cofactor, large_prime_bound, allow_3lp,
                                             smoothness_bound, &randomness);
}

/// Source- and function-type-compatible entry point for seeded ECM.
///
/// This wrapper intentionally disables the ambient fixed-seed Brent gate.
/// Use classify_cofactor_seeded_with_brent_v1() for explicit Brent policy.
[[nodiscard]] inline CofactorClassification
classify_cofactor_seeded_v1(const Integer& cofactor, uint64_t large_prime_bound, bool allow_3lp,
                            uint64_t smoothness_bound, CofactorAttemptCoordinates coordinates,
                            CofactorSide side, const CofactorSeedProvider& provider,
                            std::uint32_t ecm_brent_suyama_degree = 0) {
    return classify_cofactor_seeded_with_brent_v1(cofactor, large_prime_bound, allow_3lp,
                                                  smoothness_bound, coordinates, side, provider,
                                                  ecm_brent_suyama_degree, false, 0);
}

/// 快速检查 cofactor 是否可能有用（粗略筛选）
/// @param cofactor 剩余的未分解部分
/// @param large_prime_bound 大素数上界
/// @param allow_2lp 是否允许 2LP
/// @param allow_3lp 是否允许 3LP (默认 false 兼容旧调用)
/// @return true 如果值得进一步检查
[[nodiscard]] inline bool quick_cofactor_check(const Integer& cofactor, uint64_t large_prime_bound,
                                               bool allow_2lp = true, bool allow_3lp = false) {

    // A cofactor is an absolute residual.  Negative values are malformed and
    // must not pass the range comparisons below (negative <= B would otherwise
    // look like a valid 1LP candidate in the arbitrary-precision path).
    if (cofactor.is_negative())
        return false;

    if (cofactor.fits_uint64()) {
        uint64_t c = cofactor.to_uint64();

        // 完全光滑
        if (c == 1)
            return true;

        // 单个大素数
        if (c <= large_prime_bound)
            return true;

        // 2LP: cofactor <= B^2
        if (allow_2lp && !gnfs::util::u64_gt_square(c, large_prime_bound)) {
            return true;
        }

        // 3LP: cofactor <= B^3
        if (allow_3lp) {
            if (!gnfs::util::u64_gt_cube(c, large_prime_bound))
                return true;
        }

        return false;
    }

    // 超出 uint64_t 范围 — 用 Integer 比较
    Integer lp_int(static_cast<unsigned long long>(large_prime_bound));
    if (cofactor.compare(lp_int) <= 0)
        return true; // 1LP

    if (allow_2lp) {
        const Integer lp_sq = lp_int * lp_int;
        if (cofactor.compare(lp_sq) <= 0)
            return true; // 2LP
    }

    if (allow_3lp) {
        const Integer lp_cube = lp_int * lp_int * lp_int;
        if (cofactor.compare(lp_cube) <= 0)
            return true; // 3LP
    }

    return false;
}

} // namespace gnfs::cofactor
