#pragma once

// Prime-grouped row loop of the bucket sieve scatter (lattice_sieve.hpp).
//
// What it computes
// ----------------
// A factor-base prime p with lattice parameters visits one residue per row of
// the sieve region. With the row start i_mod, the column of its hit in the row
// is offset = (i_mod - i_min_mod) mod p, and the row start of the next row is
// (i_mod + delta) mod p. The scalar loop of the scatter walks every row of one
// prime before it moves to the next prime, so its row iterations are the number
// of scattered primes times the height of the region, although a prime hits a
// small fraction of the rows. This header walks the rows of a group of primes
// at once, one prime per 32-bit lane, and writes every hit through the same
// emit_hits() as the scalar loop.
//
// Bit-for-bit contract
// --------------------
// Every lane repeats the scalar arithmetic of lattice_sieve.hpp exactly:
//
//   - i_mod, delta, i_min_mod lie in [0, p) and p is at most INT32_MAX, so
//     i_mod - i_min_mod lies in (-p, p) and fits an int32_t lane;
//   - a negative offset gets p added, as in the scalar loop;
//   - a lane hits the row exactly when offset < width, which is the condition
//     under which the scalar inner loop runs at least once;
//   - i_mod + delta is below 2p and therefore below 2^32, so the addition in
//     uint32_t lanes does not wrap, and the unsigned comparison with p equals
//     the int64_t comparison of the scalar loop.
//
// Each prime therefore produces the same entries in the same rows as with the
// scalar loop. Only the order of the entries inside one scatter thread changes,
// from (prime, row) to (group, row, lane), and the sieve array is a saturating
// sum over the entries, which does not depend on the order. The sieve array,
// the entry count of every bucket region, and the candidate list are the same
// with and without a kernel.
//
// Dispatch
// --------
// The kernels are AVX2 with eight lanes, SSE2 with four lanes, and NEON with
// four lanes. AVX2 is selected at run time with __builtin_cpu_supports(). How
// the command line sets up the x86 ISA decides the form of the AVX2 kernel: a
// command line with AVX2 compiles it like any other code, a command line
// without AVX compiles it through a function-level target attribute (the CI
// Release rows, which build without -march=native), and a command line with
// AVX but without AVX2 gets no AVX2 kernel, so the scatter runs the SSE2
// kernel there. The guards below give the reason. SSE2 is the baseline of
// every x86-64 build and NEON the baseline of every ARM64 build, so they need
// no attribute and no run-time check. A platform with none of the three has
// no kernel here, and the scatter keeps its scalar loop.
//
// There is no ENV gate: the contract above makes the kernel an implementation
// detail, and tests pin one through
// LatticeSieve::set_bucket_scatter_kernel_for_testing().

#include "bucket_prefetch.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#if __has_include(<arm_neon.h>)
#include <arm_neon.h>
#define GNFS_BUCKET_SCATTER_NEON 1
#endif
#endif

// GCC and Clang on x86-64.
#if (defined(__GNUC__) || defined(__clang__)) && defined(__x86_64__) && defined(__SSE2__)
#define GNFS_BUCKET_SCATTER_X86_GNU 1
#endif

// The SSE2 kernel uses the declarations of <emmintrin.h>: GCC and Clang on
// x86-64, and MSVC x64, where <intrin.h> above has to come first.
#if defined(GNFS_BUCKET_SCATTER_X86_GNU) || defined(_M_X64)
#if __has_include(<emmintrin.h>)
#include <emmintrin.h>
#define GNFS_BUCKET_SCATTER_SSE2 1
#endif
#endif

// How the command line sets up the ISA decides whether the AVX2 kernel exists
// and what it looks like; GCC sets the rule. With AVX2 on the command line
// (-mavx2, or -march=native on an AVX2 host), GCC compiles the always-inline
// intrinsics of <immintrin.h> with the command-line ISA, and a function-level
// target that drops part of that ISA makes them impossible to inline: the
// kernel needs no attribute. With AVX but without AVX2 (-mavx, or
// -march=native on Sandy Bridge or Ivy Bridge), GCC leaves the AVX intrinsics
// of <immintrin.h> without a target pragma, so they keep the command-line
// ISA, which target("avx2") does not cover in general, and GCC would refuse to
// inline them into the kernel: that build gets no AVX2 kernel and runs the
// SSE2 kernel. With neither, every intrinsic wrapper carries a target pragma
// on the same basis as the attribute, and the kernel compiles with
// target("avx2"), so a build without -march=native contains it.
#if defined(GNFS_BUCKET_SCATTER_X86_GNU)
#if defined(__AVX2__) || !defined(__AVX__)
#if __has_include(<immintrin.h>)
#include <immintrin.h>
#define GNFS_BUCKET_SCATTER_AVX2 1
#if defined(__AVX2__)
#define GNFS_BUCKET_SCATTER_AVX2_TARGET
#else
#define GNFS_BUCKET_SCATTER_AVX2_TARGET __attribute__((target("avx2")))
#endif
#endif
#endif
#endif

namespace gnfs::sieve {

/// Log2 of the cells per bucket region. 2^16 = 65536 cells x 2B = 128KB, about
/// the L1 cache.
inline constexpr std::uint32_t kBucketScatterLogRegion = 16;
inline constexpr std::uint32_t kBucketScatterRegionSize = 1u << kBucketScatterLogRegion;

/// One bucket entry: a hit, as the offset of its cell inside its bucket region
/// and the log contribution of its prime.
struct BucketRegionEntry {
    std::uint16_t offset;
    std::uint16_t log_p;
};

/// The kernel of the row loop of the bucket sieve scatter: the scalar loop,
/// which walks one prime at a time, or a prime-grouped SIMD kernel.
enum class BucketScatterKernel : std::uint8_t {
    Scalar,
    Avx2,
    Sse2,
    Neon,
};

/// The widest group, eight 32-bit lanes.
inline constexpr std::size_t kBucketScatterMaxLanes = 8;

/// One group of primes, one prime per 32-bit lane. The caller fills the first
/// bucket_scatter_lanes(kernel) lanes of every array from its primes and
/// leaves the rest zero.
struct BucketScatterGroup {
    std::int32_t p[kBucketScatterMaxLanes] = {};
    std::uint16_t log_p[kBucketScatterMaxLanes] = {};
    std::int32_t delta[kBucketScatterMaxLanes] = {};
    std::int32_t i_min_mod[kBucketScatterMaxLanes] = {};
    /// The row start of row zero, i_mod_init of the prime.
    std::int32_t i_mod[kBucketScatterMaxLanes] = {};
};

/// The rows of the sieve region and the place where the scatter writes its
/// hits: the per-region entry vectors of one scatter thread.
struct BucketScatterTarget {
    std::int32_t height = 0;
    std::int32_t width = 0;
    std::vector<std::vector<BucketRegionEntry>>* per_region = nullptr;
    std::size_t num_regions = 0;
    bool prefetch_on = false;
};

namespace bucket_scatter_detail {

/// Writes the hits of one prime in one row: the columns from `offset` on, at
/// the stride p, up to the end of the row. One entry per hit.
inline void emit_hits(std::uint32_t p, std::uint16_t log_p, std::size_t row_base,
                      std::int32_t offset, const BucketScatterTarget& target) {
    const std::size_t stride = static_cast<std::size_t>(p);
    const std::size_t row_end = row_base + static_cast<std::size_t>(target.width);
    for (std::size_t pos = row_base + static_cast<std::size_t>(offset); pos < row_end;
         pos += stride) {
        const std::size_t region_idx = pos >> kBucketScatterLogRegion;
        // Speculatively touch the destination region vector's metadata for an
        // iteration far enough ahead that the L1 fill should land before we
        // issue the next push_back. The prefetch is a hint: the output is
        // bit-for-bit identical with or without it.
        if (target.prefetch_on) {
            const std::size_t look_pos = pos + kBucketPrefetchDistance * stride;
            if (look_pos < row_end) {
                const std::size_t look_region = look_pos >> kBucketScatterLogRegion;
                if (look_region < target.num_regions) {
                    const auto& look_bucket = (*target.per_region)[look_region];
                    prefetch_bucket_write(static_cast<const void*>(&look_bucket));
                }
            }
        }
        if (region_idx < target.num_regions) {
            auto& region_bucket = (*target.per_region)[region_idx];
            region_bucket.push_back(
                {static_cast<std::uint16_t>(pos & (kBucketScatterRegionSize - 1)), log_p});
        }
    }
}

#if defined(GNFS_BUCKET_SCATTER_AVX2)
inline GNFS_BUCKET_SCATTER_AVX2_TARGET void scatter_rows_avx2(const BucketScatterGroup& group,
                                                              const BucketScatterTarget& target) {
    constexpr unsigned lane_count = 8;
    static_assert(lane_count <= kBucketScatterMaxLanes);
    const __m256i p = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(group.p));
    const __m256i delta = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(group.delta));
    const __m256i i_min_mod = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(group.i_min_mod));
    __m256i i_mod = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(group.i_mod));
    const __m256i zero = _mm256_setzero_si256();
    const __m256i width_lanes = _mm256_set1_epi32(target.width);
    // Flipping the sign bit of both operands turns the signed compare of the
    // lanes into an unsigned one. The row start is at least p when the biased
    // sum is greater than the biased p - 1.
    const __m256i sign_bit = _mm256_set1_epi32(INT32_MIN);
    const __m256i p_minus_1_biased =
        _mm256_xor_si256(_mm256_sub_epi32(p, _mm256_set1_epi32(1)), sign_bit);

    for (std::int32_t row_offset = 0; row_offset < target.height; ++row_offset) {
        // offset = (i_mod - i_min_mod) mod p: the column of the hit.
        __m256i offset = _mm256_sub_epi32(i_mod, i_min_mod);
        const __m256i negative = _mm256_cmpgt_epi32(zero, offset);
        offset = _mm256_add_epi32(offset, _mm256_and_si256(negative, p));
        // The sign bit of every 32-bit lane, one bit per lane.
        const int hits =
            _mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpgt_epi32(width_lanes, offset)));

        // i_mod = (i_mod + delta) mod p: the row start of the next row.
        i_mod = _mm256_add_epi32(i_mod, delta);
        const __m256i at_least_p =
            _mm256_cmpgt_epi32(_mm256_xor_si256(i_mod, sign_bit), p_minus_1_biased);
        i_mod = _mm256_sub_epi32(i_mod, _mm256_and_si256(at_least_p, p));

        if (hits == 0) {
            continue;
        }
        std::int32_t offsets[lane_count];
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(offsets), offset);
        const auto row_base =
            static_cast<std::size_t>(row_offset) * static_cast<std::size_t>(target.width);
        unsigned pending = static_cast<unsigned>(hits);
        for (; pending != 0; pending &= pending - 1) {
            const unsigned lane = static_cast<unsigned>(std::countr_zero(pending));
            emit_hits(static_cast<std::uint32_t>(group.p[lane]), group.log_p[lane], row_base,
                      offsets[lane], target);
        }
    }
}
#endif

#if defined(GNFS_BUCKET_SCATTER_SSE2)
inline void scatter_rows_sse2(const BucketScatterGroup& group, const BucketScatterTarget& target) {
    constexpr unsigned lane_count = 4;
    static_assert(lane_count <= kBucketScatterMaxLanes);
    const __m128i p = _mm_loadu_si128(reinterpret_cast<const __m128i*>(group.p));
    const __m128i delta = _mm_loadu_si128(reinterpret_cast<const __m128i*>(group.delta));
    const __m128i i_min_mod = _mm_loadu_si128(reinterpret_cast<const __m128i*>(group.i_min_mod));
    __m128i i_mod = _mm_loadu_si128(reinterpret_cast<const __m128i*>(group.i_mod));
    const __m128i zero = _mm_setzero_si128();
    const __m128i width_lanes = _mm_set1_epi32(target.width);
    // The same biased unsigned compare as in the AVX2 kernel.
    const __m128i sign_bit = _mm_set1_epi32(INT32_MIN);
    const __m128i p_minus_1_biased = _mm_xor_si128(_mm_sub_epi32(p, _mm_set1_epi32(1)), sign_bit);

    for (std::int32_t row_offset = 0; row_offset < target.height; ++row_offset) {
        // offset = (i_mod - i_min_mod) mod p: the column of the hit.
        __m128i offset = _mm_sub_epi32(i_mod, i_min_mod);
        const __m128i negative = _mm_cmpgt_epi32(zero, offset);
        offset = _mm_add_epi32(offset, _mm_and_si128(negative, p));
        // The sign bit of every 32-bit lane, one bit per lane.
        const int hits = _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(width_lanes, offset)));

        // i_mod = (i_mod + delta) mod p: the row start of the next row.
        i_mod = _mm_add_epi32(i_mod, delta);
        const __m128i at_least_p =
            _mm_cmpgt_epi32(_mm_xor_si128(i_mod, sign_bit), p_minus_1_biased);
        i_mod = _mm_sub_epi32(i_mod, _mm_and_si128(at_least_p, p));

        if (hits == 0) {
            continue;
        }
        std::int32_t offsets[lane_count];
        _mm_storeu_si128(reinterpret_cast<__m128i*>(offsets), offset);
        const auto row_base =
            static_cast<std::size_t>(row_offset) * static_cast<std::size_t>(target.width);
        unsigned pending = static_cast<unsigned>(hits);
        for (; pending != 0; pending &= pending - 1) {
            const unsigned lane = static_cast<unsigned>(std::countr_zero(pending));
            emit_hits(static_cast<std::uint32_t>(group.p[lane]), group.log_p[lane], row_base,
                      offsets[lane], target);
        }
    }
}
#endif

#if defined(GNFS_BUCKET_SCATTER_NEON)
inline void scatter_rows_neon(const BucketScatterGroup& group, const BucketScatterTarget& target) {
    constexpr unsigned lane_count = 4;
    static_assert(lane_count <= kBucketScatterMaxLanes);
    const int32x4_t p = vld1q_s32(group.p);
    const int32x4_t delta = vld1q_s32(group.delta);
    const int32x4_t i_min_mod = vld1q_s32(group.i_min_mod);
    int32x4_t i_mod = vld1q_s32(group.i_mod);
    const int32x4_t zero = vdupq_n_s32(0);
    const uint32x4_t p_unsigned = vreinterpretq_u32_s32(p);

    for (std::int32_t row_offset = 0; row_offset < target.height; ++row_offset) {
        // offset = (i_mod - i_min_mod) mod p: the column of the hit.
        int32x4_t offset = vsubq_s32(i_mod, i_min_mod);
        const uint32x4_t negative = vcgtq_s32(zero, offset);
        offset = vaddq_s32(offset, vreinterpretq_s32_u32(vandq_u32(negative, p_unsigned)));

        // i_mod = (i_mod + delta) mod p: the row start of the next row. The
        // unsigned compare is native here.
        const uint32x4_t sum =
            vaddq_u32(vreinterpretq_u32_s32(i_mod), vreinterpretq_u32_s32(delta));
        const uint32x4_t at_least_p = vcgeq_u32(sum, p_unsigned);
        i_mod = vreinterpretq_s32_u32(vsubq_u32(sum, vandq_u32(at_least_p, p_unsigned)));

        // One bit per lane, set where the column lies inside the row.
        std::int32_t offsets[lane_count];
        vst1q_s32(offsets, offset);
        unsigned hits = 0;
        for (unsigned lane = 0; lane < lane_count; ++lane) {
            if (offsets[lane] < target.width) {
                hits |= 1u << lane;
            }
        }
        if (hits == 0) {
            continue;
        }
        const auto row_base =
            static_cast<std::size_t>(row_offset) * static_cast<std::size_t>(target.width);
        for (; hits != 0; hits &= hits - 1) {
            const unsigned lane = static_cast<unsigned>(std::countr_zero(hits));
            emit_hits(static_cast<std::uint32_t>(group.p[lane]), group.log_p[lane], row_base,
                      offsets[lane], target);
        }
    }
}
#endif

} // namespace bucket_scatter_detail

/// The primes per group of a kernel: one for the scalar loop.
[[nodiscard]] constexpr std::size_t bucket_scatter_lanes(BucketScatterKernel kernel) noexcept {
    switch (kernel) {
    case BucketScatterKernel::Avx2:
        return 8;
    case BucketScatterKernel::Sse2:
    case BucketScatterKernel::Neon:
        return 4;
    case BucketScatterKernel::Scalar:
        return 1;
    }
    return 1;
}

/// Whether this build contains the kernel. The scalar loop lives in the
/// sieve, not here, so it always counts as present.
[[nodiscard]] constexpr bool bucket_scatter_kernel_compiled(BucketScatterKernel kernel) noexcept {
    switch (kernel) {
    case BucketScatterKernel::Avx2:
#if defined(GNFS_BUCKET_SCATTER_AVX2)
        return true;
#else
        return false;
#endif
    case BucketScatterKernel::Sse2:
#if defined(GNFS_BUCKET_SCATTER_SSE2)
        return true;
#else
        return false;
#endif
    case BucketScatterKernel::Neon:
#if defined(GNFS_BUCKET_SCATTER_NEON)
        return true;
#else
        return false;
#endif
    case BucketScatterKernel::Scalar:
        return true;
    }
    return false;
}

/// Whether the host can run the kernel: the kernel is compiled into this
/// build, and the CPU and the operating system provide its instruction set.
/// The answer does not change during the run.
[[nodiscard]] inline bool bucket_scatter_kernel_runnable(BucketScatterKernel kernel) noexcept {
    switch (kernel) {
    case BucketScatterKernel::Avx2:
#if defined(GNFS_BUCKET_SCATTER_AVX2)
    {
        // The probe reports AVX2 only when the operating system also saves
        // the YMM state that the kernel needs.
        static const bool supported = __builtin_cpu_supports("avx2") != 0;
        return supported;
    }
#else
        return false;
#endif
    case BucketScatterKernel::Sse2:
    case BucketScatterKernel::Neon:
    case BucketScatterKernel::Scalar:
        return bucket_scatter_kernel_compiled(kernel);
    }
    return false;
}

/// The name of a kernel for the one report that the sieve prints per process.
[[nodiscard]] constexpr std::string_view
bucket_scatter_kernel_name(BucketScatterKernel kernel) noexcept {
    switch (kernel) {
    case BucketScatterKernel::Avx2:
        return "avx2";
    case BucketScatterKernel::Sse2:
        return "sse2";
    case BucketScatterKernel::Neon:
        return "neon";
    case BucketScatterKernel::Scalar:
        break;
    }
    return "scalar";
}

/// The kernel that the scatter uses by default: AVX2 when the host runs it,
/// otherwise SSE2 or NEON, otherwise the scalar loop.
[[nodiscard]] inline BucketScatterKernel bucket_scatter_auto_kernel() noexcept {
    static const BucketScatterKernel kernel = []() noexcept {
        if (bucket_scatter_kernel_runnable(BucketScatterKernel::Avx2)) {
            return BucketScatterKernel::Avx2;
        }
        if (bucket_scatter_kernel_compiled(BucketScatterKernel::Sse2)) {
            return BucketScatterKernel::Sse2;
        }
        if (bucket_scatter_kernel_compiled(BucketScatterKernel::Neon)) {
            return BucketScatterKernel::Neon;
        }
        return BucketScatterKernel::Scalar;
    }();
    return kernel;
}

/// Walks every row of one group of primes and writes every hit through
/// emit_hits(), in the order of the rows and, within a row, in the order of
/// the lanes. `group` holds bucket_scatter_lanes(kernel) primes, and `target`
/// the rows and the per-region vectors of one scatter thread.
///
/// Returns false when this build does not contain `kernel`: nothing is
/// written then, and the caller has to walk the primes itself.
inline bool bucket_scatter_prime_group(BucketScatterKernel kernel, const BucketScatterGroup& group,
                                       const BucketScatterTarget& target) {
    switch (kernel) {
    case BucketScatterKernel::Avx2:
#if defined(GNFS_BUCKET_SCATTER_AVX2)
        bucket_scatter_detail::scatter_rows_avx2(group, target);
        return true;
#else
        break;
#endif
    case BucketScatterKernel::Sse2:
#if defined(GNFS_BUCKET_SCATTER_SSE2)
        bucket_scatter_detail::scatter_rows_sse2(group, target);
        return true;
#else
        break;
#endif
    case BucketScatterKernel::Neon:
#if defined(GNFS_BUCKET_SCATTER_NEON)
        bucket_scatter_detail::scatter_rows_neon(group, target);
        return true;
#else
        break;
#endif
    case BucketScatterKernel::Scalar:
        break;
    }
    // The references keep the arguments in use on a platform that has no
    // kernel at all.
    (void)group;
    (void)target;
    return false;
}

} // namespace gnfs::sieve
