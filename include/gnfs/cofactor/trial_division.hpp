#pragma once

#include "../core/integer.hpp"
#include "../core/types.hpp"
#include "../factor_base/factor_base.hpp"
#include "../util/reciprocal_mod.hpp"
#include "../util/safe_math.hpp"
#include "wheel235.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace gnfs::cofactor {

using core::Integer;
using core::PrimePower;
using factor_base::FactorBase;

#if defined(__SIZEOF_INT128__)
namespace detail {
// GMP limbs and unsigned long need not be 64 bits (for example on LLP64).
// Import/export fixed-width words instead of assuming either representation.
// Callers ensure that the nonnegative input fits in 127 bits.
[[nodiscard]] inline __uint128_t trial_u128_from_integer(const Integer& value) {
    std::array<uint64_t, 2> words{};
    mpz_export(words.data(), nullptr, -1, sizeof(uint64_t), 0, 0, value.get_mpz());
    return (static_cast<__uint128_t>(words[1]) << 64) | words[0];
}

inline void trial_integer_from_u128(Integer& out, __uint128_t value) {
    const std::array<uint64_t, 2> words{static_cast<uint64_t>(value),
                                        static_cast<uint64_t>(value >> 64)};
    mpz_import(out.get_mpz(), words.size(), -1, sizeof(uint64_t), 0, 0, words.data());
}
} // namespace detail
#endif

/// 试除结果
struct TrialDivisionResult {
    // A valuation above UINT8_MAX uses consecutive entries for the same column.
    std::vector<uint32_t> factor_indices; // 因子基中的索引
    std::vector<uint8_t> exponents;       // 对应的指数
    Integer cofactor;                     // 剩余的未分解部分
    bool is_smooth = false;               // cofactor == 1?

    /// 是否完全分解
    [[nodiscard]] bool fully_factored() const noexcept {
        return is_smooth || (cofactor.fits_uint64() && cofactor.to_uint64() == 1);
    }
};

/// TrialDivider - 试除法分解器
/// 使用因子基中的素数进行试除
class TrialDivider {
public:
    /// 构造函数
    /// @param fb 因子基
    ///
    /// The factor base must be complete. The reciprocal of every prime is
    /// computed here, once per entry and in the layout of fb.rational() and
    /// fb.algebraic(); the divisions below read these tables instead of
    /// dividing. The address of the entry storage is kept as well, so that a
    /// division can tell whether the factor base still holds these entries.
    explicit TrialDivider(const FactorBase& fb)
        : fb_(fb), rational_storage_(storage_address(fb.rational())),
          algebraic_storage_(storage_address(fb.algebraic())),
          rational_reciprocals_(reciprocals_of(fb.rational())),
          algebraic_reciprocals_(reciprocals_of(fb.algebraic())) {}

    /// 对有理侧值进行试除
    /// @param value 有理侧值 |a - b*m|
    /// @return 试除结果
    [[nodiscard]] TrialDivisionResult divide_rational(Integer value) const {
        // uint64 快路径：小值避免 GMP 开销
        if (value.fits_uint64()) {
            return divide_rational_u64(value.to_uint64());
        }

        TrialDivisionResult result;
        // Reserve: typical relation has 8-15 distinct rat FB factors.
        result.factor_indices.reserve(16);
        result.exponents.reserve(16);
        if (value.is_negative())
            value.negate();

        if (value.is_zero()) {
            result.is_smooth = true;
            result.cofactor = int64_t(1); // mpz_set_si on default-init buffer
            return result;
        }

        // uint128 快路径: |a - b*m| often fits 65-127 bits for 40-65 digit N
#if defined(__SIZEOF_INT128__)
        if (value.bit_length() <= 127) {
            // Export into two fixed-width words without relying on GMP limb width.
            __uint128_t v128 = detail::trial_u128_from_integer(value);

            const auto& rationals = fb_.rational();
            // Wheel-2-3-5 fast prefix: strip 2/3/5 in O(1)+small-loop instead
            // of the per-prime % cost. Only fires when FB starts at 2,3,5 in
            // that order (the standard layout for any real factor base).
            uint32_t start = 0;
            if (rationals.size() >= 3 && rationals[0].p == 2 && rationals[1].p == 3 &&
                rationals[2].p == 5) {
                uint8_t e2 = 0, e3 = 0, e5 = 0;
                v128 = wheel::strip_235(v128, e2, e3, e5);
                if (e2 > 0) {
                    result.factor_indices.push_back(0);
                    result.exponents.push_back(e2);
                }
                if (e3 > 0) {
                    result.factor_indices.push_back(1);
                    result.exponents.push_back(e3);
                }
                if (e5 > 0) {
                    result.factor_indices.push_back(2);
                    result.exponents.push_back(e5);
                }
                start = 3;
            }
            for (uint32_t idx = start; idx < rationals.size() && v128 > 1; ++idx) {
                uint32_t p = rationals[idx].p;
                if (v128 % p != 0)
                    continue;
                uint8_t exp = 0;
                do {
                    v128 /= p;
                    ++exp;
                } while (v128 % p == 0 && exp < 255);
                result.factor_indices.push_back(idx);
                result.exponents.push_back(exp);
            }

            if (v128 == 1) {
                result.is_smooth = true;
                result.cofactor = int64_t(1); // mpz_set_si on default-init buffer
            } else if (v128 <= UINT64_MAX) {
                result.cofactor = static_cast<uint64_t>(v128);
            } else {
                detail::trial_integer_from_u128(result.cofactor, v128);
            }
            return result;
        }
#endif

        // GMP fallback for very large rational values
        const auto& rationals = fb_.rational();
        for (uint32_t idx = 0; idx < rationals.size(); ++idx) {
            uint32_t p = rationals[idx].p;
            const uint8_t exp = divide_gmp_prime(value, p, idx, result);
            if (exp > 0) {
                result.factor_indices.push_back(idx);
                result.exponents.push_back(exp);
            }
            if (value.fits_uint64() && value.to_uint64() == 1) {
                result.is_smooth = true;
                break;
            }
            // 切换到 uint64 快路径
            if (value.fits_uint64()) {
                auto tail = divide_rational_u64_from(value.to_uint64(), idx + 1);
                result.factor_indices.insert(result.factor_indices.end(),
                                             tail.factor_indices.begin(),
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

    /// 纯 uint64 有理试除（零 GMP 分配）
    [[nodiscard]] TrialDivisionResult divide_rational_u64(uint64_t value) const {
        return divide_rational_u64_from(value, 0);
    }

    /// 对代数侧范数进行试除
    /// @param norm 代数侧范数 |N(a, b)|
    /// @param a, b 用于确定哪个根 r 整除
    /// @param max_entries 最大遍历条目数 (0 = all, for legacy callers)
    /// @return 试除结果
    [[nodiscard]] TrialDivisionResult divide_algebraic(Integer norm, int64_t a, uint64_t b,
                                                       size_t max_entries = 0) const {
        const size_t limit = max_entries == 0 ? fb_.algebraic_count() : max_entries;
        return divide_algebraic_prefix(std::move(norm), a, b, limit);
    }

    /// Divide by exactly the available entries in the requested prefix. A
    /// limit of zero is an empty prefix, including for a special-Q-only base.
    [[nodiscard]] TrialDivisionResult divide_algebraic_prefix(Integer norm, int64_t a, uint64_t b,
                                                              size_t prefix_size) const {
        TrialDivisionResult result;
        // Reserve: typical relation has 8-15 distinct alg FB factors.
        result.factor_indices.reserve(16);
        result.exponents.reserve(16);

        // 处理符号
        if (norm.is_negative()) {
            norm.negate();
        }

        if (norm.is_zero()) {
            result.is_smooth = true;
            result.cofactor = int64_t(1); // mpz_set_si on default-init buffer
            return result;
        }

        // 对每个代数因子基素理想进行试除
        const auto& algebraics = fb_.algebraic();
        const size_t alg_limit = prefix_size < algebraics.size() ? prefix_size : algebraics.size();

        // Three-tier fast path: uint64 → uint128 → GMP
        bool use_u64 = norm.fits_uint64();
        uint64_t norm_u64 = use_u64 ? norm.to_uint64() : 0;
        bool use_u128 = false;
#if defined(__SIZEOF_INT128__)
        __uint128_t norm_u128 = 0;
        if (!use_u64 && norm.bit_length() <= 127) {
            use_u128 = true;
            norm_u128 = detail::trial_u128_from_integer(norm);
        }
#endif

        const std::vector<uint64_t>& reciprocals = algebraic_reciprocals();

        for (uint32_t idx = 0; idx < alg_limit; ++idx) {
            uint32_t p = algebraics[idx].p;
            uint32_t r = algebraics[idx].r;

            // 检查 P | (a - bα):
            // Normal root (99%+): P = (p, α - r), condition: a ≡ b*r (mod p)
            // Projective root (rare): P = (p, ∞), condition: b ≡ 0 (mod p)
            //
            // The root condition comes first. It holds for a random (a, b)
            // with probability 1/p, so the remainder of the norm below, a
            // 128-bit or arbitrary-precision division, runs only for the few
            // ideals that can divide (a - bα). The three remainders here
            // reduce small values with the precomputed reciprocal, which
            // multiplies instead of dividing. Both tests only read their
            // inputs, so their order does not change which primes survive.
            if (r != core::AlgebraicPrime::PROJECTIVE_ROOT) [[likely]] {
                const uint64_t reciprocal = reciprocals[idx];
                uint64_t b_mod = util::rem_u64(b, p, reciprocal);
                uint64_t br_mod = util::rem_u64(b_mod * static_cast<uint64_t>(r), p, reciprocal);
                uint64_t a_mod = util::rem_u64(util::safe_abs(a), p, reciprocal);
                // The remainder of a negative a is lifted into [0, p), as the
                // truncated remainder a % p of the previous check was.
                if (a < 0 && a_mod != 0)
                    a_mod = p - a_mod;
                if (a_mod != br_mod)
                    continue;
            } else {
                if (b % p != 0)
                    continue;
            }

            // Fast pre-check: skip primes that don't divide the norm.
            // Three-tier: uint64 % p, uint128 % p, or GMP mpz_divisible_ui_p.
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

            // 试除 — uint64 / uint128 / GMP 快路径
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
                // Check if we can downgrade to uint64
                if (norm_u128 <= UINT64_MAX) {
                    use_u64 = true;
                    use_u128 = false;
                    norm_u64 = static_cast<uint64_t>(norm_u128);
                }
#endif
            } else {
                exp = divide_gmp_prime(norm, p, idx, result);
                // Check for upgrade to uint128 or uint64
                if (norm.fits_uint64()) {
                    use_u64 = true;
                    norm_u64 = norm.to_uint64();
#if defined(__SIZEOF_INT128__)
                } else if (norm.bit_length() <= 127) {
                    use_u128 = true;
                    norm_u128 = detail::trial_u128_from_integer(norm);
#endif
                }
            }

            if (exp > 0) {
                result.factor_indices.push_back(idx);
                result.exponents.push_back(exp);
            }

            // 早期退出: cofactor == 1 → fully smooth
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
            // 早期退出: cofactor < p → can't be divided by any remaining FB prime
            if (use_u64 && norm_u64 > 0 && norm_u64 < p) {
                break;
            }
            // p² 早停: cofactor < p² 且 cofactor > algebraic_bound
            // cofactor 是素数且不在 FB 中 → 安全退出
            if (use_u64 && norm_u64 > fb_.params().algebraic_bound &&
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
            // Convert uint128 back to Integer
            if (norm_u128 <= UINT64_MAX) {
                result.cofactor = static_cast<uint64_t>(norm_u128);
            } else {
                detail::trial_integer_from_u128(result.cofactor, norm_u128);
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

    /// 快速检查是否可能光滑（不完全分解，只检查小素数）
    /// @param value 要检查的值
    /// @param limit 检查的素数数量限制
    /// @return 剩余的 cofactor，输入为零时返回零
    [[nodiscard]] Integer quick_divide(Integer value, size_t limit = 100) const {
        if (value.is_zero()) {
            return value;
        }
        if (value.is_negative()) {
            value.negate();
        }

        const auto& rationals = fb_.rational();
        size_t count = std::min(limit, rationals.size());

        for (size_t i = 0; i < count; ++i) {
            uint32_t p = rationals[i].p;

            while (divisible_by(value, p)) {
                divide_exact(value, p);
            }

            if (value.fits_uint64() && value.to_uint64() == 1) {
                break;
            }
        }

        return value;
    }

private:
    const FactorBase& fb_;
    /// The address of the rational entry storage at construction.
    const std::uintptr_t rational_storage_;
    /// The address of the algebraic entry storage at construction.
    const std::uintptr_t algebraic_storage_;
    /// floor(2^64 / p) of every rational factor-base prime, by entry index.
    const std::vector<uint64_t> rational_reciprocals_;
    /// floor(2^64 / p) of every algebraic factor-base prime, by entry index.
    const std::vector<uint64_t> algebraic_reciprocals_;

    /// The address of the storage of factor-base entries, as an integer, so
    /// that a division can still compare it after that storage is gone.
    template <typename Entry>
    [[nodiscard]] static std::uintptr_t storage_address(std::span<const Entry> entries) noexcept {
        return reinterpret_cast<std::uintptr_t>(entries.data());
    }

    /// floor(2^64 / p) of every entry, by entry index. The tables are const
    /// members, so they are built here and not in the body of the constructor.
    template <typename Entry>
    [[nodiscard]] static std::vector<uint64_t> reciprocals_of(std::span<const Entry> entries) {
        std::vector<uint64_t> reciprocals;
        reciprocals.reserve(entries.size());
        for (const auto& entry : entries) {
            reciprocals.push_back(util::reciprocal_u32(entry.p));
        }
        return reciprocals;
    }

    /// Whether one side of the factor base still holds the entries that the
    /// reciprocals were computed from. The public interface of a factor base
    /// changes them in two ways: an appended entry changes the count, and a
    /// move assignment from another factor base replaces the storage, even
    /// when the count stays the same. No interface edits an entry in place:
    /// FactorBase::load() fills a factor base that it has not returned yet.
    /// A reserve() that reallocates the storage is rejected as well, so the
    /// factor base is built and reserved before the divider is constructed.
    template <typename Entry>
    [[nodiscard]] static bool entries_unchanged(std::span<const Entry> entries,
                                                size_t reciprocal_count,
                                                std::uintptr_t storage) noexcept {
        return entries.size() == reciprocal_count && storage_address(entries) == storage;
    }

    /// The reciprocals of the rational primes. A division refuses to run on
    /// another rational factor base: it would reduce by the reciprocal of
    /// another prime or read past the end of the table.
    [[nodiscard]] const std::vector<uint64_t>& rational_reciprocals() const {
        if (!entries_unchanged(fb_.rational(), rational_reciprocals_.size(), rational_storage_)) {
            throw std::logic_error(
                "TrialDivider: the rational factor base changed after construction");
        }
        return rational_reciprocals_;
    }

    /// The reciprocals of the algebraic primes, with the same contract as
    /// rational_reciprocals().
    [[nodiscard]] const std::vector<uint64_t>& algebraic_reciprocals() const {
        if (!entries_unchanged(fb_.algebraic(), algebraic_reciprocals_.size(),
                               algebraic_storage_)) {
            throw std::logic_error(
                "TrialDivider: the algebraic factor base changed after construction");
        }
        return algebraic_reciprocals_;
    }

    /// 检查 value 是否被 p 整除
    [[nodiscard]] static bool divisible_by(const Integer& value, uint32_t p) {
        if (value.fits_uint64()) {
            return value.to_uint64() % p == 0;
        }
        // 使用 GMP 的模运算 - get_mpz() returns mpz_t& which decays to mpz_ptr
        return mpz_divisible_ui_p(value.get_mpz(), p) != 0;
    }

    /// value /= p（原地除法）
    static void divide_exact(Integer& value, uint32_t p) {
        if (value.fits_uint64()) {
            uint64_t v = value.to_uint64() / p;
            value = v;
        } else {
            // get_mpz() returns mpz_t& which decays to mpz_ptr
            mpz_divexact_ui(value.get_mpz(), value.get_mpz(), p);
        }
    }

    // Emit full exponent chunks here and let the caller append the last chunk.
    static uint8_t divide_gmp_prime(Integer& value, uint32_t p, uint32_t idx,
                                    TrialDivisionResult& result) {
        uint8_t exponent = 0;
        while (exponent < UINT8_MAX && divisible_by(value, p)) {
            divide_exact(value, p);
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

    /// 纯 uint64 有理试除（从指定 FB 索引开始）
    /// 零 GMP 分配——整个流程在原生 uint64 算术内完成
    [[nodiscard]] TrialDivisionResult divide_rational_u64_from(uint64_t value,
                                                               uint32_t start_idx) const {
        TrialDivisionResult result;
        // Reserve: typical relation has 8-15 distinct rat FB factors.
        result.factor_indices.reserve(16);
        result.exponents.reserve(16);

        const std::vector<uint64_t>& reciprocals = rational_reciprocals();

        if (value == 0) {
            result.is_smooth = true;
            result.cofactor = int64_t(1); // mpz_set_si on default-init buffer
            return result;
        }

        const auto& rationals = fb_.rational();

        // Wheel-2-3-5 fast prefix: only safe to apply when entering at index 0
        // and the FB really begins with 2,3,5 in that order.
        uint32_t idx_start = start_idx;
        if (start_idx == 0 && rationals.size() >= 3 && rationals[0].p == 2 && rationals[1].p == 3 &&
            rationals[2].p == 5) {
            uint8_t e2 = 0, e3 = 0, e5 = 0;
            value = wheel::strip_235(value, e2, e3, e5);
            if (e2 > 0) {
                result.factor_indices.push_back(0);
                result.exponents.push_back(e2);
            }
            if (e3 > 0) {
                result.factor_indices.push_back(1);
                result.exponents.push_back(e3);
            }
            if (e5 > 0) {
                result.factor_indices.push_back(2);
                result.exponents.push_back(e5);
            }
            idx_start = 3;

            // Re-check early termination opportunities after wheel.
            if (value == 1) {
                result.is_smooth = true;
                result.cofactor = uint64_t{1};
                return result;
            }
            // Mirror the "cofactor < next_p" early exit for the wheel boundary.
            // After consuming 2,3,5 the next FB prime is rationals[3].p (>= 7).
            if (idx_start < rationals.size()) {
                uint64_t next_p = rationals[idx_start].p;
                if (value < next_p) {
                    result.cofactor = value;
                    return result;
                }
            } else {
                // FB was exactly {2, 3, 5} (degenerate). The residual is the cofactor.
                result.cofactor = value;
                return result;
            }
        }

        for (uint32_t idx = idx_start; idx < rationals.size(); ++idx) {
            uint32_t p = rationals[idx].p;

            // Reciprocal pre-check: a multiply pair decides divisibility, and
            // the exact divisions run only for the primes that divide.
            uint8_t exp = 0;
            if (util::rem_u64(value, p, reciprocals[idx]) == 0) {
                while (value % p == 0 && exp < 255) {
                    value /= p;
                    ++exp;
                }
            }
            if (exp > 0) {
                result.factor_indices.push_back(idx);
                result.exponents.push_back(exp);
            }
            if (value == 1) {
                result.is_smooth = true;
                break;
            }
            // 早期退出: cofactor < next_p → 不可能被任何剩余 FB 素数整除
            if (idx + 1 < rationals.size()) {
                uint64_t next_p = rationals[idx + 1].p;
                if (value < next_p) {
                    break;
                }
            }
            // p² 早停: cofactor < p² 且 cofactor > rational_bound
            // cofactor 是素数且不在 FB 中 → 安全退出
            if (value > fb_.params().rational_bound && value < static_cast<uint64_t>(p) * p) {
                break;
            }
        }

        result.cofactor = value;
        if (value == 1)
            result.is_smooth = true;
        return result;
    }
};

} // namespace gnfs::cofactor
