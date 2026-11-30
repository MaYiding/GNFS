cmake_minimum_required(VERSION 3.20)

project(GNFS
    VERSION 0.1.0
    DESCRIPTION "Industrial-grade General Number Field Sieve implementation"
    LANGUAGES CXX
)

# ============================================================
# 编译选项
# ============================================================

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 编译警告
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    add_compile_options(-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
    option(GNFS_ENABLE_NATIVE_ARCH "Enable native CPU tuning flags in optimized builds" ON)
    # 优化:
    #   - Apple Silicon: -mcpu=native (隐含 -march)
    #   - Linux x86_64:  -march=native
    #   - Linux ARM64:   -mcpu=native (preferred over -march=native on ARM)
    #   - 其它:          omit (let toolchain default; avoid GitHub-hosted
    #                    runner CPU surprises producing illegal-instruction
    #                    binaries on differently-provisioned re-runs)
    if(NOT GNFS_ENABLE_NATIVE_ARCH)
        set(GNFS_NATIVE_FLAG "")
    elseif(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
        set(GNFS_NATIVE_FLAG -mcpu=native)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        set(GNFS_NATIVE_FLAG -march=native)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
        set(GNFS_NATIVE_FLAG -mcpu=native)
    else()
        set(GNFS_NATIVE_FLAG "")
    endif()
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        # LTO is a per-target property; see "Link-Time Optimization (LTO)".
        add_compile_options(-O3 ${GNFS_NATIVE_FLAG})
    elseif(CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
        add_compile_options(-O2 -g ${GNFS_NATIVE_FLAG})
    endif()
elseif(MSVC)
    # /W4 = warning level 4 (project target); /permissive- = strict standards
    # conformance; /Zc:__cplusplus reports correct __cplusplus macro value
    # which C++20 feature-test macros depend on.
    # NOMINMAX prevents <windows.h> defining min/max macros that conflict
    # with std::min/std::max.
    # WIN32_LEAN_AND_MEAN trims rarely-used windows.h surface.
    # _CRT_SECURE_NO_WARNINGS silences C4996 deprecation for fopen/strcpy etc.
    add_compile_options(/W4 /permissive- /Zc:__cplusplus /utf-8)
    # /MP compiles the source files of one target on several processes. The
    # core libraries hold most of the translation units, and a Visual Studio
    # generator build compiles them one after another without it.
    add_compile_options(/MP)
    add_compile_definitions(
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _CRT_SECURE_NO_WARNINGS
        _SILENCE_ALL_CXX23_DEPRECATION_WARNINGS
    )
    add_compile_options(/FI${CMAKE_CURRENT_SOURCE_DIR}/include/gnfs/util/msvc_compat.hpp)
    # MSVC does not implement -fsanitize=*; instrumentation is via /fsanitize=address
    # but only with cl 16.9+. Out of scope for this CI matrix.
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        # /O2 is the MSVC default for Release-style configs; /GL = whole-program
        # optimisation (corresponds to LTO). /GL and /LTCG are per-target
        # properties, see "Link-Time Optimization (LTO)". /Qpar =
        # auto-parallelize trivial loops. Caller can override.
        add_compile_options(/O2)
    endif()
endif()

# Sanitizer 选项
option(GNFS_ENABLE_ASAN  "Enable AddressSanitizer"        OFF)
option(GNFS_ENABLE_TSAN  "Enable ThreadSanitizer"         OFF)
option(GNFS_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer" OFF)

if(GNFS_ENABLE_ASAN AND GNFS_ENABLE_TSAN)
    message(FATAL_ERROR
        "GNFS sanitizers: AddressSanitizer and ThreadSanitizer cannot be enabled together")
endif()

if(GNFS_ENABLE_ASAN)
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
endif()
if(GNFS_ENABLE_TSAN)
    if(NOT (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_SYSTEM_NAME STREQUAL "Darwin"))
        message(FATAL_ERROR
            "GNFS ThreadSanitizer supports Linux and macOS only "
            "(got ${CMAKE_SYSTEM_NAME})")
    endif()
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        message(FATAL_ERROR
            "GNFS ThreadSanitizer requires Clang or GNU C++ "
            "(got ${CMAKE_CXX_COMPILER_ID})")
    endif()

    include(CheckCXXSourceCompiles)
    include(CMakePushCheckState)
    cmake_push_check_state(RESET)
    set(CMAKE_REQUIRED_FLAGS "-fsanitize=thread -fno-omit-frame-pointer")
    set(CMAKE_REQUIRED_LINK_OPTIONS "-fsanitize=thread")
    check_cxx_source_compiles("int main() { return 0; }"
        GNFS_TSAN_TOOLCHAIN_SUPPORTED)
    cmake_pop_check_state()
    if(NOT GNFS_TSAN_TOOLCHAIN_SUPPORTED)
        message(FATAL_ERROR
            "GNFS ThreadSanitizer was requested, but ${CMAKE_CXX_COMPILER} "
            "cannot compile and link the ThreadSanitizer runtime")
    endif()

    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
endif()
if(GNFS_ENABLE_UBSAN)
    add_compile_options(-fsanitize=undefined)
    add_link_options(-fsanitize=undefined)
endif()

# ============================================================
# Profile-Guided Optimization (PGO)
# ============================================================
# 两阶段 PGO 工作流（详见 docs/perf/performance-doctrine.md §5.2）:
#   阶段 1 (训练): -DGNFS_ENABLE_PGO_GEN=ON, 跑训练样本生成 .profraw
#   阶段 2 (优化): -DGNFS_ENABLE_PGO_USE=ON, 消费 merged.profdata 重编
# 自动化入口: scripts/pgo-train.sh
option(GNFS_ENABLE_PGO_GEN "Enable PGO instrumentation (training run)"   OFF)
option(GNFS_ENABLE_PGO_USE "Enable PGO optimized build (consume profile)" OFF)
set(GNFS_PGO_PROFILE_DIR "${CMAKE_BINARY_DIR}/pgo-profiles"
    CACHE PATH "Directory for PGO .profraw / merged.profdata")

if(GNFS_ENABLE_PGO_GEN AND GNFS_ENABLE_PGO_USE)
    message(FATAL_ERROR
        "GNFS PGO: cannot enable both GNFS_ENABLE_PGO_GEN and GNFS_ENABLE_PGO_USE. "
        "Use separate build directories for the two phases.")
endif()

if(GNFS_ENABLE_PGO_GEN OR GNFS_ENABLE_PGO_USE)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "GNFS PGO requires Clang (got ${CMAKE_CXX_COMPILER_ID})")
    endif()
endif()

if(GNFS_ENABLE_PGO_GEN)
    file(MAKE_DIRECTORY ${GNFS_PGO_PROFILE_DIR})
    add_compile_options(-fprofile-instr-generate)
    add_link_options(-fprofile-instr-generate)
    message(STATUS "GNFS PGO: instrumentation enabled, profiles -> ${GNFS_PGO_PROFILE_DIR}")
endif()

if(GNFS_ENABLE_PGO_USE)
    set(_pgo_data "${GNFS_PGO_PROFILE_DIR}/merged.profdata")
    if(NOT EXISTS ${_pgo_data})
        message(FATAL_ERROR
            "GNFS PGO_USE: profile not found at ${_pgo_data}. "
            "Run 'scripts/pgo-train.sh' first, or set GNFS_PGO_PROFILE_DIR to a populated dir.")
    endif()
    add_compile_options(-fprofile-instr-use=${_pgo_data})
    add_link_options(-fprofile-instr-use=${_pgo_data})
    # 防止小代码改动后强失败 — PGO 数据稍旧仍可用
    add_compile_options(-Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled)
    message(STATUS "GNFS PGO: consuming profile ${_pgo_data}")
endif()

# 导出编译命令（用于 IDE 和 clangd）
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ============================================================
# Link-Time Optimization (LTO)
# ============================================================
# LTO is a property of a target, not of the directory. A directory option
# follows the target options on the command line, so no target could opt out of
# add_compile_options(-flto=...), and every test executable repeated the
# whole-program optimization of gnfs_core. Those links dominated the Release
# CI builds. With GCC and Clang, LTO now covers the gnfs executable, the
# tests listed in GNFS_LTO_TEST_TARGETS, and the test executables that stamp
# the build type into their records; the remaining tests link the native code
# of the core libraries. With MSVC it covers the gnfs executable alone. The
# product keeps LTO because it is shipped. The end-to-end tests keep it so
# that each CI round still links and runs the product configuration, and the
# benchmarks and evidence probes keep it because their records must come
# from the product configuration. The remaining tests check behavior, and
# their outcome does not depend on cross-module optimization. The toolchain
# conditions are unchanged: Release builds only, ThinLTO for Clang on macOS,
# -flto=auto for GCC, and /GL with /LTCG for MSVC.
#
# With GCC and Apple Clang, the core libraries take part in LTO as well and
# receive exactly the options that the directory options gave them. The one
# addition, -ffat-lto-objects on gnfs_util and gnfs_core, is made at the end of
# the test block and only when tests are built, because only a test links these
# libraries without LTO. A fat object carries the native code next to the
# intermediate representation, so one archive member serves the LTO links and
# the native links.
#
# With MSVC, the static libraries never receive /GL. They consist of plain
# object files, so the installed gnfs_core.lib carries no /GL object, and
# every test executable links them natively: a test compiles without /GL,
# links without /LTCG, and does not link gnfs_lto_objects. Only the gnfs
# executable is optimized at link time. Its /GL code comes from the object
# library gnfs_lto_objects, which compiles the sources of both libraries with
# the same usage requirements. gnfs_enable_lto() adds it to the gnfs
# executable, and /LTCG optimizes their code together. The tests stay out
# because their /LTCG links cost time that the CI row never used. In a
# warm-cache run of the Windows CI build, where ccache answered 389 of 389
# compiles, about 36 /LTCG links of test executables took 40 to 84 seconds
# each and about nine tenths of the 14.9-minute build step (16.4 minutes for
# the job). The Windows CI row runs the instant and fast tiers. Of the test
# executables that keep LTO with GCC and Clang, only test_gnfs_progressive is
# in them, and it links plain objects on MSVC. The workflow therefore still
# runs the product configuration itself with scripts/release_smoke.py.
# Keeping /GL in the libraries and linking the tests with /LTCG:OFF is not an
# alternative. The MSVC linker processes /GL objects slowly in a link that
# does not run /LTCG, so a CI build with /LTCG:OFF linked about 1.4 test
# executables per minute (12 to 16 per 10 minutes) where /LTCG links about
# 10 per minute (268 in 31 minutes), and the Windows job hit its timeout.
set(_gnfs_lto_compile_flag "")
set(_gnfs_lto_link_flag "")
if(CMAKE_BUILD_TYPE STREQUAL "Release")
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND APPLE)
            set(_gnfs_lto_compile_flag -flto=thin)
            set(_gnfs_lto_link_flag -flto=thin)
        elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            set(_gnfs_lto_compile_flag -flto=auto)
            set(_gnfs_lto_link_flag -flto=auto)
        endif()
    elseif(MSVC)
        set(_gnfs_lto_compile_flag /GL)
        set(_gnfs_lto_link_flag /LTCG)
    endif()
endif()

# Enables LTO for one target. Other build types and toolchains without LTO
# support make the call a no-op.
function(gnfs_enable_lto target)
    if(NOT _gnfs_lto_compile_flag)
        return()
    endif()
    target_compile_options(${target} PRIVATE ${_gnfs_lto_compile_flag})
    # Static libraries have no link step, and target_link_options() does not
    # apply to them. Their consumers add the link option through this function.
    get_target_property(_type ${target} TYPE)
    if(_type STREQUAL "EXECUTABLE" OR _type STREQUAL "SHARED_LIBRARY"
        OR _type STREQUAL "MODULE_LIBRARY")
        target_link_options(${target} PRIVATE ${_gnfs_lto_link_flag})
        if(MSVC)
            # The static libraries of this project consist of plain objects on
            # MSVC, so the /GL objects come from gnfs_lto_objects. These
            # objects define every symbol of the libraries, and the linker
            # loads a library member only for a symbol that is still undefined
            # after it has read every object file.
            target_link_libraries(${target} PRIVATE gnfs_lto_objects)
        endif()
    endif()
endfunction()

# ============================================================
# 依赖查找
# ============================================================

# GMP - GNU Multiple Precision Arithmetic Library
# On Windows GMP is typically installed via vcpkg as "gmp" or via MPIR.
# When using vcpkg toolchain file, CONFIG-based find_package works for both.
# Falls back to plain find_library on POSIX where Homebrew/apt installs
# straight into prefix lib dirs.
if(MSVC OR DEFINED ENV{VCPKG_ROOT} OR DEFINED CMAKE_TOOLCHAIN_FILE)
    # Prefer vcpkg-style package first; many ports expose "GMP" or "gmp".
    find_package(unofficial-gmp CONFIG QUIET)
    if(TARGET unofficial::gmp::gmp)
        set(GMP_LIBRARY unofficial::gmp::gmp)
        get_target_property(GMP_INCLUDE_DIR unofficial::gmp::gmp
            INTERFACE_INCLUDE_DIRECTORIES)
        message(STATUS "Found GMP via vcpkg (unofficial-gmp)")
    else()
        find_library(GMP_LIBRARY NAMES gmp gmp-10 libgmp libgmp-10 REQUIRED)
        find_path(GMP_INCLUDE_DIR gmp.h REQUIRED)
    endif()
else()
    find_library(GMP_LIBRARY gmp REQUIRED)
    find_path(GMP_INCLUDE_DIR gmp.h REQUIRED)
endif()

# NTL - Number Theory Library (可选)
# NTL is harder to obtain on Windows; vcpkg has a port but it's experimental.
# Skip the heavy probing on MSVC.
option(GNFS_ENABLE_NTL "Enable optional NTL integration" ON)
if(GNFS_ENABLE_NTL AND NOT MSVC)
    find_library(NTL_LIBRARY ntl)
    find_path(NTL_INCLUDE_DIR NTL/ZZ.h)
endif()

if(NOT GNFS_ENABLE_NTL)
    set(HAVE_NTL OFF)
    message(STATUS "NTL integration disabled")
elseif(NTL_LIBRARY AND NTL_INCLUDE_DIR)
    set(HAVE_NTL ON)
    message(STATUS "Found NTL: ${NTL_LIBRARY}")
else()
    set(HAVE_NTL OFF)
    message(STATUS "NTL not found, some features will be disabled")
endif()

# 线程
find_package(Threads REQUIRED)

# Metal (macOS only)
if(APPLE)
    find_library(METAL_FRAMEWORK Metal)
    find_library(FOUNDATION_FRAMEWORK Foundation)
    find_library(METALKIT_FRAMEWORK MetalKit)
    if(METAL_FRAMEWORK)
        set(HAVE_METAL ON)
        message(STATUS "Found Metal framework")
    endif()
endif()

# ============================================================
# 核心库
# ============================================================

# gnfs_util - 工具库
add_library(gnfs_util STATIC
    src/util/authenticated_bounded_child_process.cpp
    src/util/durable_immutable_file.cpp
    src/util/durable_immutable_record.cpp
    src/util/native_random_access_file.cpp
    src/util/sha256.cpp
)
if(WIN32)
    target_sources(gnfs_util PRIVATE
        src/util/bounded_child_process_windows.cpp
    )
else()
    target_sources(gnfs_util PRIVATE
        src/util/bounded_child_process_posix.cpp
    )
endif()
target_include_directories(gnfs_util PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
if(WIN32)
    target_link_libraries(gnfs_util PUBLIC Psapi)
endif()
# The product takes part in LTO; see "Link-Time Optimization (LTO)". A build
# that includes tests adds -ffat-lto-objects at the end of the test block. On
# MSVC the library stays plain and gnfs_lto_objects, created after gnfs_core,
# supplies the /GL objects.
if(NOT MSVC)
    gnfs_enable_lto(gnfs_util)
endif()

# gnfs_core - 核心类型库
add_library(gnfs_core STATIC
    src/core/integer.cpp
    src/core/polynomial.cpp
    src/core/relation.cpp
    src/linalg/krylov_sequence_compressed.cpp
)

# 添加可选的源文件（如果存在）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/polynomial/base_m.cpp")
    target_sources(gnfs_core PRIVATE src/polynomial/base_m.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/polynomial/murphy_evaluator.cpp")
    target_sources(gnfs_core PRIVATE src/polynomial/murphy_evaluator.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/polynomial/kleinjung_selector.cpp")
    target_sources(gnfs_core PRIVATE src/polynomial/kleinjung_selector.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/factor_base/builder.cpp")
    target_sources(gnfs_core PRIVATE src/factor_base/builder.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/sieve/special_q.cpp")
    target_sources(gnfs_core PRIVATE src/sieve/special_q.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/sieve/lattice_sieve.cpp")
    target_sources(gnfs_core PRIVATE src/sieve/lattice_sieve.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/sieve/distributed_sieve.cpp")
    target_sources(gnfs_core PRIVATE
        src/sieve/distributed_sieve.cpp
        src/sieve/distributed_sieve_worker_process.cpp
    )
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/sieve/distributed_sieve_protocol.cpp")
    target_sources(gnfs_core PRIVATE
        src/sieve/distributed_sieve_protocol.cpp
        src/sieve/distributed_sieve_work_identity_codec.cpp
        src/sieve/distributed_sieve_work_package_codec.cpp
        src/sieve/distributed_sieve_worker_chunk.cpp
        src/sieve/distributed_sieve_worker_runtime.cpp
    )
    if(NOT WIN32)
        target_sources(gnfs_core PRIVATE
            src/sieve/distributed_sieve_worker_entry.cpp
            src/sieve/distributed_sieve_worker_execution.cpp
            src/sieve/distributed_sieve_worker_writer.cpp
            src/sieve/distributed_sieve_worker_work_package_file.cpp
        )
    endif()
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/sieve/distributed_sieve_seed_v2.cpp")
    target_sources(gnfs_core PRIVATE src/sieve/distributed_sieve_seed_v2.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/sieve/distributed_sieve_execution_policy.cpp")
    target_sources(gnfs_core PRIVATE
        src/sieve/distributed_sieve_execution_policy.cpp
        src/sieve/distributed_sieve_execution_policy_environment.cpp
        src/sieve/distributed_sieve_bound_work.cpp
        src/sieve/distributed_sieve_cofactor_runtime_config.cpp
        src/sieve/distributed_sieve_lattice_runtime_config.cpp
    )
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/sieve/distributed_sieve_wave_store.cpp")
    target_sources(gnfs_core PRIVATE
        src/sieve/distributed_sieve_wave_store_names.cpp
        src/sieve/distributed_sieve_merge_writer_internal.cpp
        src/sieve/distributed_sieve_merge_writer_codec_internal.cpp
        src/sieve/distributed_sieve_worker_cleanup_codec.cpp
    )
    if(WIN32)
        target_sources(gnfs_core PRIVATE
            src/sieve/distributed_sieve_wave_store_windows.cpp
            src/sieve/distributed_sieve_wave_result_windows.cpp
        )
    else()
        target_sources(gnfs_core PRIVATE
            src/sieve/distributed_sieve_wave_store.cpp
            src/sieve/distributed_sieve_worker_coordinator.cpp
            src/sieve/distributed_sieve_merge_coordinator.cpp
            src/sieve/distributed_sieve_merge_writer_authority.cpp
            src/sieve/distributed_sieve_merge_commit_authority.cpp
            src/sieve/distributed_sieve_worker_cleanup_authority.cpp
            src/sieve/distributed_sieve_worker_cleanup_orchestrator.cpp
            src/sieve/distributed_sieve_wave_result.cpp
        )
    endif()
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/cofactor/cofactorizer.cpp")
    target_sources(gnfs_core PRIVATE src/cofactor/cofactorizer.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/cofactor/candidate_batch.cpp")
    target_sources(gnfs_core PRIVATE src/cofactor/candidate_batch.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/cofactor/attempt_context.cpp")
    target_sources(gnfs_core PRIVATE src/cofactor/attempt_context.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/cofactor/seed_provider.cpp")
    target_sources(gnfs_core PRIVATE src/cofactor/seed_provider.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/relation/collector.cpp")
    target_sources(gnfs_core PRIVATE src/relation/collector.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/relation/ooc_durable_handoff.cpp")
    target_sources(gnfs_core PRIVATE src/relation/ooc_durable_handoff.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/relation/ooc_authorized_cleanup_intent.cpp")
    target_sources(gnfs_core PRIVATE src/relation/ooc_authorized_cleanup_intent.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/relation/ooc_private_cleanup_union.cpp")
    target_sources(gnfs_core PRIVATE src/relation/ooc_private_cleanup_union.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/relation/ooc_private_handoff_adoption.cpp")
    target_sources(gnfs_core PRIVATE src/relation/ooc_private_handoff_adoption.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/relation/filter.cpp")
    target_sources(gnfs_core PRIVATE src/relation/filter.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/relation/structured_reduction.cpp")
    target_sources(gnfs_core PRIVATE src/relation/structured_reduction.cpp)
    # The macro-gated failure test compiles a separately instrumented variant
    # and relies on the production object remaining an independently extractable
    # archive member. Unity inclusion would merge unrelated dependencies into
    # that member and produce duplicate symbols when the test links gnfs_core.
    set_source_files_properties(src/relation/structured_reduction.cpp
        PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON
    )
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/relation/structured_incidence_builder.cpp")
    target_sources(gnfs_core PRIVATE src/relation/structured_incidence_builder.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/relation/structured_batch.cpp")
    target_sources(gnfs_core PRIVATE src/relation/structured_batch.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/linalg/matrix_builder.cpp")
    target_sources(gnfs_core PRIVATE src/linalg/matrix_builder.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/linalg/block_lanczos.cpp")
    target_sources(gnfs_core PRIVATE src/linalg/block_lanczos.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/linalg/block_wiedemann.cpp")
    target_sources(gnfs_core PRIVATE src/linalg/block_wiedemann.cpp)
endif()

# Metal SpMV (macOS only). On other platforms compile the stub which
# returns false from is_available(), keeping the CPU fallback live.
if(HAVE_METAL)
    target_sources(gnfs_core PRIVATE src/linalg/metal_spmv.mm)
    # ObjC++ source compiled with the same -fno-objc-arc default; we
    # release-track manually inside the .mm to avoid imposing ARC on the
    # whole static library.
    set_source_files_properties(src/linalg/metal_spmv.mm
        PROPERTIES COMPILE_FLAGS "-fno-objc-arc -Wno-unused-parameter")
    target_link_libraries(gnfs_core PUBLIC
        ${METAL_FRAMEWORK}
        ${FOUNDATION_FRAMEWORK}
    )
    target_compile_definitions(gnfs_core PUBLIC GNFS_HAVE_METAL=1)
else()
    target_sources(gnfs_core PRIVATE src/linalg/metal_spmv_stub.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/sqrt/rational_sqrt.cpp")
    target_sources(gnfs_core PRIVATE src/sqrt/rational_sqrt.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/sqrt/algebraic_sqrt.cpp")
    target_sources(gnfs_core PRIVATE src/sqrt/algebraic_sqrt.cpp)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/util/thread_pool.cpp")
    target_sources(gnfs_core PRIVATE src/util/thread_pool.cpp)
endif()

# SIQS RSS campaign journal native lease and source-private execution
# boundary. The common source owns the closed production registry and public
# result/session state; exactly one platform loader supplies the native
# implementation. The controller, entry, authority-free reconciliation, and
# default-closed terminal gate transaction compile in production builds, but
# none is installed as a public entry point.
target_sources(gnfs_core PRIVATE
    src/siqs/shadow_proof_rss_campaign_journal_store.cpp
    src/siqs/shadow_proof_rss_campaign_slot_runner.cpp
    src/siqs/shadow_proof_rss_campaign_controller.cpp
    src/siqs/shadow_proof_rss_campaign_entry.cpp
    src/siqs/shadow_proof_rss_campaign_reconciliation.cpp
    src/siqs/shadow_proof_rss_terminal_gate.cpp
)
if(WIN32)
    target_sources(gnfs_core PRIVATE
        src/siqs/shadow_proof_rss_campaign_journal_store_windows.cpp
    )
else()
    target_sources(gnfs_core PRIVATE
        src/siqs/shadow_proof_rss_campaign_journal_store_posix.cpp
    )
endif()

# API 层
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/api/pipeline.cpp")
    target_sources(gnfs_core PRIVATE src/api/pipeline.cpp)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/api/factorizer.cpp")
    target_sources(gnfs_core PRIVATE src/api/factorizer.cpp)
endif()

target_include_directories(gnfs_core PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_include_directories(gnfs_core SYSTEM PUBLIC ${GMP_INCLUDE_DIR})
target_link_libraries(gnfs_core PUBLIC
    ${GMP_LIBRARY}
    gnfs_util
    Threads::Threads
)
# The product takes part in LTO; see "Link-Time Optimization (LTO)". The
# distributed-sieve policy checker accepts only listed CMake commands that name
# this target, so its option is literal instead of a gnfs_enable_lto() call.
# A static library has no link step. A build that includes tests adds
# -ffat-lto-objects at the end of the test block. On MSVC the library stays
# plain; see gnfs_lto_objects below.
if(_gnfs_lto_compile_flag AND NOT MSVC)
    target_compile_options(gnfs_core PRIVATE ${_gnfs_lto_compile_flag})
endif()

if(HAVE_NTL)
    target_include_directories(gnfs_core SYSTEM PUBLIC ${NTL_INCLUDE_DIR})
    target_link_libraries(gnfs_core PUBLIC ${NTL_LIBRARY})
    target_compile_definitions(gnfs_core PUBLIC GNFS_HAVE_NTL=1)
endif()

# MSVC: the /GL objects for the gnfs executable. Test executables link them
# only when every test executable takes part in LTO; see "Link-Time
# Optimization (LTO)". The sources are the sources of the two libraries, read
# back from the targets so that each list exists once. Linking gnfs_core gives
# the objects the usage requirements of both libraries, because the interface
# of gnfs_core carries its own settings and those of gnfs_util. The object
# library is not installed.
if(MSVC AND _gnfs_lto_compile_flag)
    get_target_property(GNFS_UTIL_SOURCES gnfs_util SOURCES)
    get_target_property(GNFS_CORE_SOURCES gnfs_core SOURCES)
    add_library(gnfs_lto_objects OBJECT
        ${GNFS_UTIL_SOURCES} ${GNFS_CORE_SOURCES}
    )
    target_link_libraries(gnfs_lto_objects PRIVATE gnfs_core)
    target_compile_options(gnfs_lto_objects PRIVATE ${_gnfs_lto_compile_flag})
endif()

# ============================================================
# 可执行文件
# ============================================================

# GNFS CLI 主程序
add_executable(gnfs
    src/cli/main.cpp
)
target_link_libraries(gnfs PRIVATE
    gnfs_core
    Threads::Threads
)
if(MINGW)
    # The CLI entry point is wmain, which converts the UTF-16 command line to
    # UTF-8 so that paths do not depend on the system code page. MinGW needs
    # the matching CRT startup; MSVC selects it on its own.
    target_link_options(gnfs PRIVATE -municode)
endif()
# The product takes part in LTO; see "Link-Time Optimization (LTO)".
gnfs_enable_lto(gnfs)

# ============================================================
# 测试
# ============================================================

option(GNFS_BUILD_TESTS "Build tests" ON)
# The shell host may be MSYS even when the target uses the POSIX MSYS runtime.
# Expose the exact condition used by the platform-specific test targets.
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/gnfs-test-platform.txt"
    CONTENT "WIN32=$<BOOL:${WIN32}>\n")
option(GNFS_BUILD_FUZZERS "Build libFuzzer fuzz targets" OFF)

if(GNFS_BUILD_TESTS)
    enable_testing()
    get_property(_targets_before_tests DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)

    function(add_siqs_rss_campaign_synthetic_child target_name behavior)
        add_executable(${target_name} EXCLUDE_FROM_ALL
            tests/support/siqs_shadow_proof_rss_campaign_slot_synthetic_child.cpp
        )
        target_include_directories(${target_name} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/siqs
        )
        target_compile_definitions(${target_name} PRIVATE
            GNFS_SIQS_RSS_SYNTHETIC_BEHAVIOR=${behavior}
        )
        target_link_libraries(${target_name} PRIVATE gnfs_core Threads::Threads)
    endfunction()

    add_siqs_rss_campaign_synthetic_child(
        siqs_rss_campaign_synthetic_success 0)
    add_siqs_rss_campaign_synthetic_child(
        siqs_rss_campaign_synthetic_nonzero 1)
    add_siqs_rss_campaign_synthetic_child(
        siqs_rss_campaign_synthetic_malformed 2)
    add_siqs_rss_campaign_synthetic_child(
        siqs_rss_campaign_synthetic_overflow 3)
    add_siqs_rss_campaign_synthetic_child(
        siqs_rss_campaign_synthetic_hang 4)

    find_program(BASH_EXECUTABLE bash)
    find_program(ZSH_EXECUTABLE zsh)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(BASH_EXECUTABLE AND Python3_Interpreter_FOUND)
        add_test(NAME HarnessHooks
            COMMAND ${CMAKE_COMMAND} -E env
                PYTHON=${Python3_EXECUTABLE}
                ${BASH_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_harness_hooks.sh)
        set_tests_properties(HarnessHooks PROPERTIES
            # The aggregate shell contracts launch many fresh interpreters.
            # Keep their CI selection while allowing for process startup cost.
            LABELS "instant" TIMEOUT 60
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    endif()

    if(Python3_Interpreter_FOUND)
        add_test(NAME StdoutContract
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_stdout_contract.py
                --root ${CMAKE_CURRENT_SOURCE_DIR})
        add_test(NAME StdoutContractSelfTest
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_stdout_contract.py
                --self-test)
        set_tests_properties(StdoutContract StdoutContractSelfTest PROPERTIES
            LABELS "instant" TIMEOUT 10
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

        add_test(NAME MarkdownLinkCheckerSelfTest
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/scripts/ci/check_markdown_links.py
                --self-test)
        set_tests_properties(MarkdownLinkCheckerSelfTest PROPERTIES
            LABELS "instant" TIMEOUT 10
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

        add_test(NAME HeaderReachabilityCheckerSelfTest
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/scripts/ci/check_header_reachability.py
                --self-test)
        set_tests_properties(HeaderReachabilityCheckerSelfTest PROPERTIES
            LABELS "instant" TIMEOUT 10
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

        add_test(NAME DistributedSievePolicyInventory
            COMMAND ${Python3_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_distributed_sieve_policy.py
                --self-test
                --root ${CMAKE_CURRENT_SOURCE_DIR})
        set_tests_properties(DistributedSievePolicyInventory PROPERTIES
            LABELS "slow" TIMEOUT 2400
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    endif()

    # 简单测试程序
    add_executable(test_small_vector
        tests/test_small_vector.cpp
    )
    target_link_libraries(test_small_vector PRIVATE gnfs_util)
    add_test(NAME SmallVector COMMAND test_small_vector)
    set_tests_properties(SmallVector PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_sha256
        tests/test_sha256.cpp
    )
    target_link_libraries(test_sha256 PRIVATE gnfs_util)
    add_test(NAME Sha256 COMMAND test_sha256)
    set_tests_properties(Sha256 PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_relation_corpus_sha256
        tests/test_relation_corpus_sha256.cpp
    )
    target_link_libraries(test_relation_corpus_sha256 PRIVATE gnfs_core)
    add_test(NAME RelationCorpusSha256 COMMAND test_relation_corpus_sha256)
    set_tests_properties(RelationCorpusSha256 PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_integer
        tests/test_integer.cpp
    )
    target_link_libraries(test_integer PRIVATE gnfs_core)
    add_test(NAME Integer COMMAND test_integer)
    set_tests_properties(Integer PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_thread_pool
        tests/test_thread_pool.cpp
    )
    target_link_libraries(test_thread_pool PRIVATE gnfs_util Threads::Threads)
    add_test(NAME ThreadPool COMMAND test_thread_pool)
    set_tests_properties(ThreadPool PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_joining_thread
        tests/test_joining_thread.cpp
    )
    target_link_libraries(test_joining_thread PRIVATE gnfs_util Threads::Threads)
    add_test(NAME JoiningThread COMMAND test_joining_thread)
    set_tests_properties(JoiningThread PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_ordered_parallel_map
        tests/test_ordered_parallel_map.cpp
    )
    target_link_libraries(test_ordered_parallel_map PRIVATE gnfs_util Threads::Threads)
    add_test(NAME OrderedParallelMap COMMAND test_ordered_parallel_map)
    set_tests_properties(OrderedParallelMap PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_fixed_slot_executor
        tests/test_fixed_slot_executor.cpp
    )
    target_link_libraries(test_fixed_slot_executor PRIVATE gnfs_util Threads::Threads)
    add_test(NAME FixedSlotExecutor COMMAND test_fixed_slot_executor)
    set_tests_properties(FixedSlotExecutor PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_logger
        tests/test_logger.cpp
    )
    target_link_libraries(test_logger PRIVATE gnfs_util Threads::Threads)
    add_test(NAME Logger COMMAND test_logger)
    set_tests_properties(Logger PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_primes
        tests/test_primes.cpp
    )
    target_link_libraries(test_primes PRIVATE gnfs_util)
    add_test(NAME Primes COMMAND test_primes)
    set_tests_properties(Primes PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_timer
        tests/test_timer.cpp
    )
    target_link_libraries(test_timer PRIVATE gnfs_util)
    add_test(NAME UtilTimer COMMAND test_timer)
    set_tests_properties(UtilTimer PROPERTIES LABELS "instant" TIMEOUT 10)

    # Cross-platform current/lifetime-peak process RSS normalization.
    add_executable(test_process_memory
        tests/test_process_memory.cpp
    )
    target_link_libraries(test_process_memory PRIVATE gnfs_util)
    add_test(NAME ProcessMemory COMMAND test_process_memory)
    set_tests_properties(ProcessMemory PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_durable_immutable_file
        tests/test_durable_immutable_file.cpp
    )
    target_link_libraries(test_durable_immutable_file PRIVATE gnfs_util Threads::Threads)
    add_test(NAME DurableImmutableFile COMMAND test_durable_immutable_file)
    set_tests_properties(DurableImmutableFile PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_durable_immutable_record
        tests/test_durable_immutable_record.cpp
    )
    target_link_libraries(test_durable_immutable_record PRIVATE gnfs_util Threads::Threads)
    add_test(NAME DurableImmutableRecord COMMAND test_durable_immutable_record)
    set_tests_properties(DurableImmutableRecord PROPERTIES LABELS "instant" TIMEOUT 20)

    add_executable(bounded_child_process_fake_child
        tests/support/bounded_child_process_fake_child.cpp
    )
    add_executable(test_bounded_child_process
        tests/test_bounded_child_process.cpp
    )
    add_executable(gnfs_test_process_supervisor
        tests/support/gnfs_test_process_supervisor.cpp
    )
    target_include_directories(test_bounded_child_process PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/util
    )
    if(MINGW)
        target_link_options(bounded_child_process_fake_child PRIVATE -municode)
        target_link_options(test_bounded_child_process PRIVATE -municode)
        target_link_options(gnfs_test_process_supervisor PRIVATE -municode)
    endif()
    target_link_libraries(bounded_child_process_fake_child PRIVATE Threads::Threads)
    target_link_libraries(test_bounded_child_process PRIVATE gnfs_util Threads::Threads)
    target_link_libraries(gnfs_test_process_supervisor PRIVATE gnfs_util Threads::Threads)
    add_dependencies(test_bounded_child_process bounded_child_process_fake_child)
    add_dependencies(gnfs_test_process_supervisor bounded_child_process_fake_child)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_executable(bounded_child_process_authenticated_supervisor EXCLUDE_FROM_ALL
            tests/support/bounded_child_process_authenticated_supervisor.cpp
        )
        target_include_directories(bounded_child_process_authenticated_supervisor PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/util
        )
        target_link_libraries(bounded_child_process_authenticated_supervisor
            PRIVATE gnfs_util Threads::Threads)
        add_dependencies(test_bounded_child_process
            bounded_child_process_authenticated_supervisor)
        add_test(NAME BoundedChildProcess
            COMMAND test_bounded_child_process
                $<TARGET_FILE:bounded_child_process_fake_child>
                $<TARGET_FILE:bounded_child_process_authenticated_supervisor>)
    else()
        add_test(NAME BoundedChildProcess
            COMMAND test_bounded_child_process $<TARGET_FILE:bounded_child_process_fake_child>)
    endif()
    set_tests_properties(BoundedChildProcess PROPERTIES LABELS "instant" TIMEOUT 30)

    add_test(NAME ProcessSupervisor
        COMMAND ${CMAKE_COMMAND}
            "-DSUPERVISOR=$<TARGET_FILE:gnfs_test_process_supervisor>"
            "-DFAKE_CHILD=$<TARGET_FILE:bounded_child_process_fake_child>"
            "-DTEST_DIRECTORY=${CMAKE_CURRENT_BINARY_DIR}/process_supervisor_contract/$<CONFIG>"
            "-DGNFS_TEST_UNIX=${UNIX}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_process_supervisor.cmake)
    set_tests_properties(ProcessSupervisor PROPERTIES LABELS "instant" TIMEOUT 15)
    if(UNIX AND ZSH_EXECUTABLE)
        add_test(NAME HarnessProcessTreeTimeout
            COMMAND ${ZSH_EXECUTABLE}
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_harness_process_tree_timeout.zsh
                $<TARGET_FILE:gnfs_test_process_supervisor>
                $<TARGET_FILE:bounded_child_process_fake_child>
                ${ZSH_EXECUTABLE})
        set_tests_properties(HarnessProcessTreeTimeout PROPERTIES
            LABELS "fast" TIMEOUT 20
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    endif()

    add_executable(test_mmap_file
        tests/test_mmap_file.cpp
    )
    target_link_libraries(test_mmap_file PRIVATE gnfs_util)
    add_test(NAME MmapFile COMMAND test_mmap_file)
    set_tests_properties(MmapFile PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_native_random_access_file
        tests/test_native_random_access_file.cpp
    )
    target_link_libraries(test_native_random_access_file PRIVATE gnfs_util)
    add_test(NAME NativeRandomAccessFile COMMAND test_native_random_access_file)
    set_tests_properties(NativeRandomAccessFile PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_resultant
        tests/test_resultant.cpp
    )
    target_link_libraries(test_resultant PRIVATE gnfs_core)
    add_test(NAME Resultant COMMAND test_resultant)
    set_tests_properties(Resultant PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_core_types
        tests/test_core_types.cpp
    )
    target_link_libraries(test_core_types PRIVATE gnfs_core)
    add_test(NAME CoreTypes COMMAND test_core_types)
    set_tests_properties(CoreTypes PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_safe_math
        tests/test_safe_math.cpp
    )
    target_link_libraries(test_safe_math PRIVATE gnfs_util)
    add_test(NAME SafeMath COMMAND test_safe_math)
    set_tests_properties(SafeMath PROPERTIES LABELS "instant" TIMEOUT 10)

    # Cross-compiler bit intrinsic + CPU hint wrappers (MSVC compatibility)
    add_executable(test_bit_intrin
        tests/test_bit_intrin.cpp
    )
    target_link_libraries(test_bit_intrin PRIVATE gnfs_util)
    add_test(NAME BitIntrin COMMAND test_bit_intrin)
    set_tests_properties(BitIntrin PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_ooc_policy
        tests/test_ooc_policy.cpp
    )
    target_link_libraries(test_ooc_policy PRIVATE gnfs_core)
    add_test(NAME OocPolicy COMMAND test_ooc_policy)
    set_tests_properties(OocPolicy PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_bw_rank_est
        tests/test_bw_rank_est.cpp
    )
    target_link_libraries(test_bw_rank_est PRIVATE gnfs_core)
    add_test(NAME BWRankEst COMMAND test_bw_rank_est)
    set_tests_properties(BWRankEst PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_matrix_diagnostics
        tests/test_matrix_diagnostics.cpp
    )
    target_link_libraries(test_matrix_diagnostics PRIVATE gnfs_core)
    add_test(NAME MatrixDiagnostics COMMAND test_matrix_diagnostics)
    set_tests_properties(MatrixDiagnostics PROPERTIES LABELS "instant" TIMEOUT 10)

    # SGE-OOC: streaming MatrixBuilder + SGE equivalence tests
    add_executable(test_sge_streaming
        tests/test_sge_streaming.cpp
    )
    target_link_libraries(test_sge_streaming PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SGEStreaming COMMAND test_sge_streaming)
    set_tests_properties(SGEStreaming PROPERTIES LABELS "instant" TIMEOUT 30)

    add_executable(test_v0_bfs_policy
        tests/test_v0_bfs_policy.cpp
    )
    target_link_libraries(test_v0_bfs_policy PRIVATE gnfs_core)
    add_test(NAME V0BfsPolicy COMMAND test_v0_bfs_policy)
    set_tests_properties(V0BfsPolicy PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_sieve_ecore_qos
        tests/test_sieve_ecore_qos.cpp
    )
    target_link_libraries(test_sieve_ecore_qos PRIVATE gnfs_core)
    add_test(NAME SieveEcoreQoS COMMAND test_sieve_ecore_qos)
    set_tests_properties(SieveEcoreQoS PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_local_sieve_thread_budget
        tests/test_local_sieve_thread_budget.cpp
    )
    target_link_libraries(test_local_sieve_thread_budget PRIVATE gnfs_core)
    add_test(NAME LocalSieveThreadBudget COMMAND test_local_sieve_thread_budget)
    set_tests_properties(LocalSieveThreadBudget PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_factor_base
        tests/test_factor_base.cpp
    )
    target_link_libraries(test_factor_base PRIVATE gnfs_core Threads::Threads)
    add_test(NAME FactorBase COMMAND test_factor_base)
    set_tests_properties(FactorBase PROPERTIES LABELS "instant" TIMEOUT 30)

    add_executable(test_factor_base_add_rollback tests/test_factor_base_add_rollback.cpp)
    target_link_libraries(test_factor_base_add_rollback PRIVATE gnfs_core)
    add_test(NAME FactorBaseAddRollback COMMAND test_factor_base_add_rollback)
    set_tests_properties(FactorBaseAddRollback PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_factor_base_sieve_launch_failure tests/test_factor_base_sieve_launch_failure.cpp)
    target_link_libraries(test_factor_base_sieve_launch_failure PRIVATE gnfs_core Threads::Threads)
    add_test(NAME FactorBaseSieveLaunchFailure COMMAND test_factor_base_sieve_launch_failure)
    set_tests_properties(FactorBaseSieveLaunchFailure PROPERTIES LABELS "fast" TIMEOUT 120)

    add_executable(test_special_q
        tests/test_special_q.cpp
    )
    target_link_libraries(test_special_q PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SpecialQ COMMAND test_special_q)
    set_tests_properties(SpecialQ PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_lattice_sieve
        tests/test_lattice_sieve.cpp
    )
    target_link_libraries(test_lattice_sieve PRIVATE gnfs_core Threads::Threads)
    add_test(NAME LatticeSieve COMMAND test_lattice_sieve)
    set_tests_properties(LatticeSieve PROPERTIES LABELS "slow" TIMEOUT 300)

    add_executable(test_lll_lattice
        tests/test_lll_lattice.cpp
    )
    target_link_libraries(test_lll_lattice PRIVATE gnfs_core Threads::Threads)
    add_test(NAME LLLLattice COMMAND test_lll_lattice)
    set_tests_properties(LLLLattice PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_adaptive_lattice
        tests/test_adaptive_lattice.cpp
    )
    target_link_libraries(test_adaptive_lattice PRIVATE gnfs_core Threads::Threads)
    add_test(NAME AdaptiveLattice COMMAND test_adaptive_lattice)
    set_tests_properties(AdaptiveLattice PROPERTIES LABELS "instant" TIMEOUT 30)

    add_executable(test_relation_collector
        tests/test_relation_collector.cpp
    )
    target_link_libraries(test_relation_collector PRIVATE gnfs_core Threads::Threads)
    add_test(NAME RelationCollector COMMAND test_relation_collector)
    set_tests_properties(RelationCollector PROPERTIES LABELS "instant" TIMEOUT 30)

    add_executable(test_relation_corpus
        tests/test_relation_corpus.cpp
    )
    target_link_libraries(test_relation_corpus PRIVATE gnfs_core Threads::Threads)
    add_test(NAME RelationCorpus COMMAND test_relation_corpus)
    set_tests_properties(RelationCorpus PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_relation_sink
        tests/test_relation_sink.cpp
    )
    target_link_libraries(test_relation_sink PRIVATE gnfs_core Threads::Threads)
    add_test(NAME RelationSink COMMAND test_relation_sink)
    set_tests_properties(RelationSink PROPERTIES LABELS "instant" TIMEOUT 20)

    add_executable(test_ooc_store_integrity
        tests/test_ooc_store_integrity.cpp
    )
    target_link_libraries(test_ooc_store_integrity PRIVATE gnfs_core Threads::Threads)
    add_test(NAME OOCStoreIntegrity COMMAND test_ooc_store_integrity)
    set_tests_properties(OOCStoreIntegrity PROPERTIES LABELS "instant" TIMEOUT 20)

    add_executable(test_ooc_durable_handoff
        tests/test_ooc_durable_handoff.cpp
    )
    target_link_libraries(test_ooc_durable_handoff PRIVATE gnfs_core Threads::Threads)
    add_test(
        NAME OOCPrivateHandoffProtocolCore
        COMMAND test_ooc_durable_handoff --suite core
    )
    set_tests_properties(
        OOCPrivateHandoffProtocolCore
        PROPERTIES LABELS "instant" TIMEOUT 10
    )
    add_test(
        NAME OOCPrivateHandoffProtocolNegative
        COMMAND test_ooc_durable_handoff --suite negative
    )
    set_tests_properties(
        OOCPrivateHandoffProtocolNegative
        PROPERTIES LABELS "instant" TIMEOUT 10
    )

    add_executable(test_ooc_cleanup_transaction
        tests/test_ooc_cleanup_transaction.cpp
    )
    target_include_directories(test_ooc_cleanup_transaction PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/relation
    )
    target_link_libraries(test_ooc_cleanup_transaction PRIVATE gnfs_core Threads::Threads)
    add_test(
        NAME OOCCleanupAuthorityUnion
        COMMAND test_ooc_cleanup_transaction --suite authority-union
    )
    set_tests_properties(
        OOCCleanupAuthorityUnion
        PROPERTIES LABELS "instant" TIMEOUT 20
    )
    add_test(
        NAME OOCCleanupAuthorityObserver
        COMMAND test_ooc_cleanup_transaction --suite authority-observer
    )
    set_tests_properties(
        OOCCleanupAuthorityObserver
        PROPERTIES LABELS "instant" TIMEOUT 30
    )
    if(APPLE)
        add_test(
            NAME OOCAuthorizedV2CleanupCore
            COMMAND test_ooc_cleanup_transaction --suite authorized-v2-core
        )
        set_tests_properties(
            OOCAuthorizedV2CleanupCore
            PROPERTIES LABELS "instant" TIMEOUT 30
        )
        add_test(
            NAME OOCAuthorizedV2CleanupArtifactCrash
            COMMAND test_ooc_cleanup_transaction --suite authorized-v2-artifact-crash
        )
        set_tests_properties(
            OOCAuthorizedV2CleanupArtifactCrash
            PROPERTIES LABELS "fast" TIMEOUT 90
        )
        add_test(
            NAME OOCAuthorizedV2CleanupLeaseCrash
            COMMAND test_ooc_cleanup_transaction --suite authorized-v2-lease-crash
        )
        set_tests_properties(
            OOCAuthorizedV2CleanupLeaseCrash
            PROPERTIES LABELS "fast" TIMEOUT 90
        )
    endif()
    add_test(
        NAME OOCCleanupTransactionCore
        COMMAND test_ooc_cleanup_transaction --suite core
    )
    set_tests_properties(
        OOCCleanupTransactionCore
        PROPERTIES LABELS "instant" TIMEOUT 20
    )
    add_test(
        NAME OOCCleanupTransactionCrash
        COMMAND test_ooc_cleanup_transaction --suite crash
    )
    set_tests_properties(
        OOCCleanupTransactionCrash
        PROPERTIES LABELS "fast" TIMEOUT 60
    )
    add_test(
        NAME OOCCleanupPrivateLeaseCrash
        COMMAND test_ooc_cleanup_transaction --suite lease-crash
    )
    set_tests_properties(
        OOCCleanupPrivateLeaseCrash
        PROPERTIES LABELS "fast" TIMEOUT 90
    )

    # ── W6 T4: relation collector memory pool ──
    add_executable(test_memory_pool
        tests/test_memory_pool.cpp
    )
    target_link_libraries(test_memory_pool PRIVATE gnfs_core Threads::Threads)
    add_test(NAME MemoryPool COMMAND test_memory_pool)
    set_tests_properties(MemoryPool PROPERTIES LABELS "instant" TIMEOUT 30)

    add_executable(test_relation_pool_integration
        tests/test_relation_pool_integration.cpp
    )
    target_link_libraries(test_relation_pool_integration PRIVATE gnfs_core Threads::Threads)
    add_test(NAME RelationPoolIntegration COMMAND test_relation_pool_integration)
    set_tests_properties(RelationPoolIntegration PROPERTIES LABELS "instant" TIMEOUT 60)

    # ── W8 T5: Integer thread-local scratch pool ──
    add_executable(test_integer_scratch_pool
        tests/test_integer_scratch_pool.cpp
    )
    target_link_libraries(test_integer_scratch_pool PRIVATE gnfs_core Threads::Threads)
    add_test(NAME IntegerScratchPool COMMAND test_integer_scratch_pool)
    set_tests_properties(IntegerScratchPool PROPERTIES LABELS "instant" TIMEOUT 60)

    # ── W11 T3: GMP mpz_powm batch parallel dispatcher (GNFS_MPZ_POWM_BATCH_THREADS) ──
    add_executable(test_mpz_powm_parallel
        tests/test_mpz_powm_parallel.cpp
    )
    target_link_libraries(test_mpz_powm_parallel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME MpzPowmParallel COMMAND test_mpz_powm_parallel)
    set_tests_properties(MpzPowmParallel PROPERTIES LABELS "instant" TIMEOUT 60)

    # ── W12 T3: GMP mpz_invert batch parallel dispatcher (GNFS_MPZ_INVERT_BATCH_THREADS) ──
    add_executable(test_mpz_invert_parallel
        tests/test_mpz_invert_parallel.cpp
    )
    target_link_libraries(test_mpz_invert_parallel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME MpzInvertParallel COMMAND test_mpz_invert_parallel)
    set_tests_properties(MpzInvertParallel PROPERTIES LABELS "instant" TIMEOUT 60)

    # ── W13 T5: GMP mpz_mod batch parallel dispatcher (GNFS_MPZ_MOD_BATCH_THREADS) ──
    add_executable(test_mpz_mod_parallel
        tests/test_mpz_mod_parallel.cpp
    )
    target_link_libraries(test_mpz_mod_parallel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME MpzModParallel COMMAND test_mpz_mod_parallel)
    set_tests_properties(MpzModParallel PROPERTIES LABELS "instant" TIMEOUT 60)

    # ── W14 T5: GMP mpz_gcd batch parallel dispatcher (GNFS_MPZ_GCD_BATCH_THREADS) ──
    add_executable(test_mpz_gcd_parallel
        tests/test_mpz_gcd_parallel.cpp
    )
    target_link_libraries(test_mpz_gcd_parallel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME MpzGcdParallel COMMAND test_mpz_gcd_parallel)
    set_tests_properties(MpzGcdParallel PROPERTIES LABELS "instant" TIMEOUT 60)

    # ── W15 T5: GMP mpz_mul batch parallel dispatcher (GNFS_MPZ_MUL_BATCH_THREADS) ──
    add_executable(test_mpz_mul_parallel
        tests/test_mpz_mul_parallel.cpp
    )
    target_link_libraries(test_mpz_mul_parallel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME MpzMulParallel COMMAND test_mpz_mul_parallel)
    set_tests_properties(MpzMulParallel PROPERTIES LABELS "instant" TIMEOUT 60)

    add_executable(test_sieve_basic
        tests/test_sieve_basic.cpp
    )
    target_link_libraries(test_sieve_basic PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SieveIntegration COMMAND test_sieve_basic)
    set_tests_properties(SieveIntegration PROPERTIES LABELS "fast" TIMEOUT 120)

    add_executable(test_sieve_checkpoint
        tests/test_sieve_checkpoint.cpp
    )
    target_link_libraries(test_sieve_checkpoint PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SieveCheckpoint COMMAND test_sieve_checkpoint)
    set_tests_properties(SieveCheckpoint PROPERTIES LABELS "instant" TIMEOUT 30)

    add_executable(test_bl_checkpoint
        tests/test_bl_checkpoint.cpp
    )
    target_link_libraries(test_bl_checkpoint PRIVATE gnfs_core Threads::Threads)
    add_test(NAME BlockLanczosCheckpoint COMMAND test_bl_checkpoint)
    set_tests_properties(BlockLanczosCheckpoint PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_bl_checkpoint_stream_failure
        tests/test_bl_checkpoint_stream_failure.cpp
    )
    target_link_libraries(test_bl_checkpoint_stream_failure PRIVATE gnfs_core Threads::Threads)
    add_test(NAME BlockLanczosCheckpointStreamFailure COMMAND test_bl_checkpoint_stream_failure)
    set_tests_properties(BlockLanczosCheckpointStreamFailure
        PROPERTIES LABELS "fast" TIMEOUT 60 SKIP_RETURN_CODE 77)

    add_executable(test_bl_resume_integration
        tests/test_bl_resume_integration.cpp
    )
    target_link_libraries(test_bl_resume_integration PRIVATE gnfs_core Threads::Threads)
    add_test(NAME BlockLanczosResumeIntegration COMMAND test_bl_resume_integration)
    set_tests_properties(BlockLanczosResumeIntegration PROPERTIES LABELS "fast" TIMEOUT 60)

    add_executable(test_distributed_sieve
        tests/test_distributed_sieve.cpp
    )
    target_link_libraries(test_distributed_sieve PRIVATE gnfs_core Threads::Threads)
    add_test(NAME DistributedSieve COMMAND test_distributed_sieve)
    set_tests_properties(DistributedSieve PROPERTIES LABELS "fast" TIMEOUT 180)

    add_executable(test_distributed_sieve_worker_process
        tests/test_distributed_sieve_worker_process.cpp
    )
    add_executable(distributed_sieve_worker_process_fake_child
        tests/support/distributed_sieve_worker_process_fake_child.cpp
    )
    target_include_directories(test_distributed_sieve_worker_process PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(test_distributed_sieve_worker_process
        PRIVATE gnfs_core Threads::Threads)
    add_dependencies(
        test_distributed_sieve_worker_process
        distributed_sieve_worker_process_fake_child
    )
    add_test(
        NAME DistributedSieveWorkerProcess
        COMMAND test_distributed_sieve_worker_process
                $<TARGET_FILE:distributed_sieve_worker_process_fake_child>
    )
    set_tests_properties(
        DistributedSieveWorkerProcess
        PROPERTIES LABELS "instant" TIMEOUT 20
    )

    add_executable(test_distributed_sieve_wave_store_windows
        tests/test_distributed_sieve_wave_store_windows.cpp
    )
    target_include_directories(test_distributed_sieve_wave_store_windows PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(test_distributed_sieve_wave_store_windows PRIVATE
        gnfs_core Threads::Threads)
    add_test(
        NAME DistributedSieveWaveStoreWindows
        COMMAND test_distributed_sieve_wave_store_windows
    )
    set_tests_properties(
        DistributedSieveWaveStoreWindows
        PROPERTIES LABELS "instant" TIMEOUT 10 SKIP_RETURN_CODE 77
    )

    if(NOT WIN32)
    add_executable(test_distributed_sieve_worker_entry
        tests/test_distributed_sieve_worker_entry.cpp
    )
    target_include_directories(test_distributed_sieve_worker_entry PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(test_distributed_sieve_worker_entry
        PRIVATE gnfs_core Threads::Threads)
    add_test(
        NAME DistributedSieveWorkerEntry
        COMMAND test_distributed_sieve_worker_entry
    )
    set_tests_properties(
        DistributedSieveWorkerEntry
        PROPERTIES LABELS "fast" TIMEOUT 60
    )

    add_executable(test_distributed_sieve_worker_writer_authority
        tests/test_distributed_sieve_worker_writer_authority.cpp
    )
    target_include_directories(test_distributed_sieve_worker_writer_authority PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(test_distributed_sieve_worker_writer_authority
        PRIVATE gnfs_core Threads::Threads)
    add_test(
        NAME DistributedSieveWorkerWriterAuthority
        COMMAND test_distributed_sieve_worker_writer_authority
    )
    set_tests_properties(
        DistributedSieveWorkerWriterAuthority
        PROPERTIES LABELS "fast" TIMEOUT 60
    )

    add_executable(test_distributed_sieve_worker_execution
        tests/test_distributed_sieve_worker_execution.cpp
    )
    target_include_directories(test_distributed_sieve_worker_execution PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(test_distributed_sieve_worker_execution
        PRIVATE gnfs_core Threads::Threads)
    add_test(
        NAME DistributedSieveWorkerExecution
        COMMAND test_distributed_sieve_worker_execution
    )
    set_tests_properties(
        DistributedSieveWorkerExecution
        PROPERTIES LABELS "fast" TIMEOUT 180
    )
    endif()

    add_executable(test_distributed_sieve_work_identity_codec
        tests/test_distributed_sieve_work_identity_codec.cpp
    )
    target_include_directories(test_distributed_sieve_work_identity_codec PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(test_distributed_sieve_work_identity_codec PRIVATE gnfs_core)
    add_test(
        NAME DistributedSieveWorkIdentityCodec
        COMMAND test_distributed_sieve_work_identity_codec
    )
    set_tests_properties(
        DistributedSieveWorkIdentityCodec
        PROPERTIES LABELS "instant" TIMEOUT 10
    )

    add_executable(test_distributed_sieve_work_package_codec
        tests/test_distributed_sieve_work_package_codec.cpp
    )
    target_include_directories(test_distributed_sieve_work_package_codec PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(test_distributed_sieve_work_package_codec PRIVATE gnfs_core)
    add_test(
        NAME DistributedSieveWorkPackageCodec
        COMMAND test_distributed_sieve_work_package_codec
    )
    set_tests_properties(
        DistributedSieveWorkPackageCodec
        PROPERTIES LABELS "instant" TIMEOUT 10
    )

    add_executable(test_distributed_sieve_worker_cleanup_codec
        tests/test_distributed_sieve_worker_cleanup_codec.cpp
    )
    target_include_directories(test_distributed_sieve_worker_cleanup_codec PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/relation
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(test_distributed_sieve_worker_cleanup_codec PRIVATE gnfs_core)
    add_test(
        NAME DistributedSieveWorkerCleanupCodec
        COMMAND test_distributed_sieve_worker_cleanup_codec
    )
    set_tests_properties(
        DistributedSieveWorkerCleanupCodec
        PROPERTIES LABELS "instant" TIMEOUT 10
    )

    add_executable(test_distributed_sieve_merge_writer_codec
        tests/test_distributed_sieve_merge_writer_codec.cpp
    )
    target_include_directories(test_distributed_sieve_merge_writer_codec PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(test_distributed_sieve_merge_writer_codec PRIVATE gnfs_core)
    add_test(
        NAME DistributedSieveMergeWriterCodec
        COMMAND test_distributed_sieve_merge_writer_codec
    )
    set_tests_properties(
        DistributedSieveMergeWriterCodec
        PROPERTIES LABELS "instant" TIMEOUT 10
    )

    add_executable(test_distributed_sieve_merge_writer
        tests/test_distributed_sieve_merge_writer.cpp
    )
    target_include_directories(test_distributed_sieve_merge_writer PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(test_distributed_sieve_merge_writer PRIVATE gnfs_core)
    add_test(
        NAME DistributedSieveMergeWriter
        COMMAND test_distributed_sieve_merge_writer
    )
    set_tests_properties(
        DistributedSieveMergeWriter
        PROPERTIES LABELS "instant" TIMEOUT 10
    )

    if(NOT WIN32)
    add_executable(test_distributed_sieve_merge_writer_authority
        tests/test_distributed_sieve_merge_writer_authority.cpp
    )
    target_include_directories(test_distributed_sieve_merge_writer_authority PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(test_distributed_sieve_merge_writer_authority PRIVATE
        gnfs_core Threads::Threads)
    add_test(
        NAME DistributedSieveMergeWriterAuthority
        COMMAND test_distributed_sieve_merge_writer_authority
    )
    set_tests_properties(
        DistributedSieveMergeWriterAuthority
        PROPERTIES LABELS "fast" TIMEOUT 120
    )

    add_executable(test_distributed_sieve_wave_merge_commit
        tests/test_distributed_sieve_wave_merge_commit.cpp
    )
    target_include_directories(test_distributed_sieve_wave_merge_commit PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/relation
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(test_distributed_sieve_wave_merge_commit PRIVATE
        gnfs_core Threads::Threads)
    if(APPLE)
        add_test(
            NAME DistributedSieveWaveMergeCommitCore
            COMMAND test_distributed_sieve_wave_merge_commit --suite core
        )
        add_test(
            NAME DistributedSieveWaveMergeCommitCrash
            COMMAND test_distributed_sieve_wave_merge_commit --suite commit-crash
        )
        add_test(
            NAME DistributedSieveWaveMergeCommitProtection
            COMMAND test_distributed_sieve_wave_merge_commit --suite protection
        )
        set_tests_properties(
            DistributedSieveWaveMergeCommitCore
            DistributedSieveWaveMergeCommitCrash
            PROPERTIES LABELS "slow" TIMEOUT 60
        )
        set_tests_properties(
            DistributedSieveWaveMergeCommitProtection
            PROPERTIES LABELS "slow" TIMEOUT 90
        )
    else()
        add_test(
            NAME DistributedSieveWaveMergeCommitPlatform
            COMMAND test_distributed_sieve_wave_merge_commit --suite platform
        )
        set_tests_properties(
            DistributedSieveWaveMergeCommitPlatform
            PROPERTIES LABELS "instant" TIMEOUT 10
        )
    endif()

    add_executable(test_distributed_sieve_worker_cleanup_tail
        tests/test_distributed_sieve_worker_cleanup_tail.cpp
    )
    target_include_directories(test_distributed_sieve_worker_cleanup_tail PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/relation
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(test_distributed_sieve_worker_cleanup_tail PRIVATE
        gnfs_core Threads::Threads)
    add_test(
        NAME DistributedSieveWorkerCleanupTail
        COMMAND test_distributed_sieve_worker_cleanup_tail
    )
    if(APPLE)
        set_tests_properties(
            DistributedSieveWorkerCleanupTail
            PROPERTIES LABELS "slow" TIMEOUT 120
        )
    else()
        set_tests_properties(
            DistributedSieveWorkerCleanupTail
            PROPERTIES LABELS "instant" TIMEOUT 10
        )
    endif()

    add_executable(test_distributed_sieve_worker_cleanup_authorization_publisher
        tests/test_distributed_sieve_worker_cleanup_authorization_publisher.cpp
    )
    target_include_directories(
        test_distributed_sieve_worker_cleanup_authorization_publisher PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/relation
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(
        test_distributed_sieve_worker_cleanup_authorization_publisher PRIVATE
        gnfs_core Threads::Threads
    )
    if(APPLE)
        add_test(
            NAME DistributedSieveWorkerCleanupAuthorizationPublisherCore
            COMMAND test_distributed_sieve_worker_cleanup_authorization_publisher --suite core
        )
        add_test(
            NAME DistributedSieveWorkerCleanupAuthorizationPublisherPublicationCrash
            COMMAND test_distributed_sieve_worker_cleanup_authorization_publisher
                --suite publication-crash
        )
        add_test(
            NAME DistributedSieveWorkerCleanupAuthorizationPublisherProtection
            COMMAND test_distributed_sieve_worker_cleanup_authorization_publisher
                --suite protection
        )
        set_tests_properties(
            DistributedSieveWorkerCleanupAuthorizationPublisherCore
            DistributedSieveWorkerCleanupAuthorizationPublisherPublicationCrash
            DistributedSieveWorkerCleanupAuthorizationPublisherProtection
            PROPERTIES LABELS "slow" TIMEOUT 120
        )
    else()
        add_test(
            NAME DistributedSieveWorkerCleanupAuthorizationPublisherPlatform
            COMMAND test_distributed_sieve_worker_cleanup_authorization_publisher --suite platform
        )
        set_tests_properties(
            DistributedSieveWorkerCleanupAuthorizationPublisherPlatform
            PROPERTIES LABELS "instant" TIMEOUT 10
        )
    endif()

    add_executable(test_distributed_sieve_worker_cleanup_orchestrator
        tests/test_distributed_sieve_worker_cleanup_orchestrator.cpp
    )
    target_include_directories(
        test_distributed_sieve_worker_cleanup_orchestrator PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/relation
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(
        test_distributed_sieve_worker_cleanup_orchestrator PRIVATE
        gnfs_core Threads::Threads
    )
    if(APPLE)
        add_test(
            NAME DistributedSieveWorkerCleanupOrchestratorCore
            COMMAND test_distributed_sieve_worker_cleanup_orchestrator --suite core
        )
        add_test(
            NAME DistributedSieveWorkerCleanupOrchestratorFaultPropagation
            COMMAND test_distributed_sieve_worker_cleanup_orchestrator --suite fault-propagation
        )
        add_test(
            NAME DistributedSieveWorkerCleanupOrchestratorProtection
            COMMAND test_distributed_sieve_worker_cleanup_orchestrator --suite protection
        )
        set_tests_properties(
            DistributedSieveWorkerCleanupOrchestratorCore
            DistributedSieveWorkerCleanupOrchestratorFaultPropagation
            DistributedSieveWorkerCleanupOrchestratorProtection
            PROPERTIES LABELS "slow" TIMEOUT 240
        )
    else()
        add_test(
            NAME DistributedSieveWorkerCleanupOrchestratorPlatform
            COMMAND test_distributed_sieve_worker_cleanup_orchestrator --suite platform
        )
        set_tests_properties(
            DistributedSieveWorkerCleanupOrchestratorPlatform
            PROPERTIES LABELS "instant" TIMEOUT 10
        )
    endif()

    endif()

    add_executable(test_distributed_sieve_wave_result
        tests/test_distributed_sieve_wave_result.cpp
    )
    target_include_directories(
        test_distributed_sieve_wave_result PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/relation
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(
        test_distributed_sieve_wave_result PRIVATE
        gnfs_core Threads::Threads
    )
    if(APPLE)
        add_test(
            NAME DistributedSieveWaveResultCore
            COMMAND test_distributed_sieve_wave_result --suite core
        )
        add_test(
            NAME DistributedSieveWaveResultProtection
            COMMAND test_distributed_sieve_wave_result --suite protection
        )
        set_tests_properties(
            DistributedSieveWaveResultCore
            DistributedSieveWaveResultProtection
            PROPERTIES LABELS "slow" TIMEOUT 180
        )
    else()
        add_test(
            NAME DistributedSieveWaveResultPlatform
            COMMAND test_distributed_sieve_wave_result --suite platform
        )
        set_tests_properties(
            DistributedSieveWaveResultPlatform
            PROPERTIES LABELS "instant" TIMEOUT 10
        )
    endif()

    if(NOT WIN32)
    add_executable(test_distributed_sieve_worker_work_package_file
        tests/test_distributed_sieve_worker_work_package_file.cpp
    )
    target_include_directories(test_distributed_sieve_worker_work_package_file PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(test_distributed_sieve_worker_work_package_file PRIVATE gnfs_core)
    add_test(
        NAME DistributedSieveWorkerWorkPackageFile
        COMMAND test_distributed_sieve_worker_work_package_file
    )
    set_tests_properties(
        DistributedSieveWorkerWorkPackageFile
        PROPERTIES LABELS "instant" TIMEOUT 20
    )
    endif()

    add_executable(test_distributed_sieve_execution_policy
        tests/test_distributed_sieve_execution_policy.cpp
    )
    target_include_directories(test_distributed_sieve_execution_policy PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(test_distributed_sieve_execution_policy
        PRIVATE gnfs_core Threads::Threads)
    add_test(
        NAME DistributedSieveExecutionPolicy
        COMMAND test_distributed_sieve_execution_policy
    )
    set_tests_properties(
        DistributedSieveExecutionPolicy
        PROPERTIES LABELS "instant" TIMEOUT 20
    )

    add_executable(test_distributed_sieve_seed_v2
        tests/test_distributed_sieve_seed_v2.cpp
    )
    target_link_libraries(test_distributed_sieve_seed_v2 PRIVATE gnfs_core)
    add_test(NAME DistributedSieveSeedV2 COMMAND test_distributed_sieve_seed_v2)
    set_tests_properties(DistributedSieveSeedV2 PROPERTIES LABELS "instant" TIMEOUT 10)

    if(NOT WIN32)
    add_executable(test_distributed_sieve_resume
        tests/test_distributed_sieve_resume.cpp
    )
    target_include_directories(test_distributed_sieve_resume PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/relation
        ${CMAKE_CURRENT_SOURCE_DIR}/src/sieve
    )
    target_link_libraries(test_distributed_sieve_resume PRIVATE gnfs_core Threads::Threads)
    add_test(
        NAME DistributedSieveResumeCore
        COMMAND test_distributed_sieve_resume --suite core
    )
    set_tests_properties(
        DistributedSieveResumeCore
        PROPERTIES LABELS "instant" TIMEOUT 20
    )
    add_test(
        NAME DistributedSieveWaveStoreOpenRecovery
        COMMAND test_distributed_sieve_resume --suite wave-store-open-recovery
    )
    if(WIN32)
        set_tests_properties(
            DistributedSieveWaveStoreOpenRecovery
            PROPERTIES LABELS "instant" TIMEOUT 10
        )
    else()
        add_test(
            NAME DistributedSieveWaveStoreNamespaceLocks
            COMMAND test_distributed_sieve_resume --suite wave-store-namespace-locks
        )
        add_test(
            NAME DistributedSieveWaveStorePrivateLeaseLifecycle
            COMMAND test_distributed_sieve_resume --suite wave-store-private-lease-lifecycle
        )
        add_test(
            NAME DistributedSieveWaveStorePrivateLeaseAdversarial
            COMMAND test_distributed_sieve_resume --suite wave-store-private-lease-adversarial
        )
        add_test(
            NAME DistributedSieveWaveStoreAttemptLockLifecycle
            COMMAND test_distributed_sieve_resume --suite wave-store-attempt-lock-lifecycle
        )
        add_test(
            NAME DistributedSieveWaveStoreAttemptLockAdversarial
            COMMAND test_distributed_sieve_resume --suite wave-store-attempt-lock-adversarial
        )
        add_test(
            NAME DistributedSieveWaveStoreAttemptInventory
            COMMAND test_distributed_sieve_resume --suite wave-store-attempt-inventory
        )
        add_test(
            NAME DistributedSieveWaveStoreAttemptStart
            COMMAND test_distributed_sieve_resume --suite wave-store-attempt-start
        )
        add_test(
            NAME DistributedSieveWaveStoreMergeReservation
            COMMAND test_distributed_sieve_resume --suite wave-store-merge-reservation
        )
        add_test(
            NAME DistributedSieveWaveStoreMergeStartPublication
            COMMAND test_distributed_sieve_resume --suite wave-store-merge-start-publication
        )
        add_test(
            NAME DistributedSieveWaveStoreMergeStartReconcileP8
            COMMAND test_distributed_sieve_resume --suite wave-store-merge-start-reconcile-p8
        )
        add_test(
            NAME DistributedSieveWaveStoreMergeStartReconcileCanonical
            COMMAND test_distributed_sieve_resume --suite wave-store-merge-start-reconcile-canonical
        )
        add_test(
            NAME DistributedSieveWaveStoreMergeStartReconcileInvalid
            COMMAND test_distributed_sieve_resume --suite wave-store-merge-start-reconcile-invalid
        )
        add_test(
            NAME DistributedSieveWaveStoreMergeCursor
            COMMAND test_distributed_sieve_resume --suite wave-store-merge-cursor
        )
        add_test(
            NAME DistributedSieveWaveStoreAttemptReconcileReplay
            COMMAND test_distributed_sieve_resume --suite wave-store-attempt-reconcile-replay
        )
        add_test(
            NAME DistributedSieveWaveStoreAttemptReconcileAuthority
            COMMAND test_distributed_sieve_resume --suite wave-store-attempt-reconcile-authority
        )
        add_test(
            NAME DistributedSieveWaveStoreTerminalRecords
            COMMAND test_distributed_sieve_resume --suite wave-store-terminal-records
        )
        add_test(
            NAME DistributedSieveWaveStoreWorkerHandoff
            COMMAND test_distributed_sieve_resume --suite wave-store-worker-handoff
        )
        add_test(
            NAME DistributedSieveWaveStoreWorkerPackageReplay
            COMMAND test_distributed_sieve_resume --suite wave-store-worker-package-replay
        )
        add_test(
            NAME DistributedSieveWaveStoreWorkerPackageValidation
            COMMAND test_distributed_sieve_resume --suite wave-store-worker-package-validation
        )
        add_test(
            NAME DistributedSieveWaveStoreWorkerLauncher
            COMMAND test_distributed_sieve_resume --suite wave-store-worker-launcher
        )
        set_tests_properties(
            DistributedSieveWaveStoreOpenRecovery
            DistributedSieveWaveStoreNamespaceLocks
            DistributedSieveWaveStorePrivateLeaseLifecycle
            DistributedSieveWaveStorePrivateLeaseAdversarial
            DistributedSieveWaveStoreAttemptLockLifecycle
            DistributedSieveWaveStoreAttemptLockAdversarial
            DistributedSieveWaveStoreAttemptInventory
            DistributedSieveWaveStoreAttemptStart
            DistributedSieveWaveStoreMergeReservation
            DistributedSieveWaveStoreMergeStartPublication
            DistributedSieveWaveStoreMergeStartReconcileP8
            DistributedSieveWaveStoreMergeStartReconcileCanonical
            DistributedSieveWaveStoreMergeStartReconcileInvalid
            DistributedSieveWaveStoreMergeCursor
            DistributedSieveWaveStoreAttemptReconcileReplay
            DistributedSieveWaveStoreAttemptReconcileAuthority
            DistributedSieveWaveStoreTerminalRecords
            DistributedSieveWaveStoreWorkerHandoff
            DistributedSieveWaveStoreWorkerPackageReplay
            DistributedSieveWaveStoreWorkerPackageValidation
            PROPERTIES LABELS "fast" TIMEOUT 60
        )
        set_tests_properties(
            DistributedSieveWaveStoreWorkerLauncher
            PROPERTIES LABELS "fast" TIMEOUT 90
        )
    endif()
    add_test(
        NAME DistributedSieveWorkerCoordinator
        COMMAND test_distributed_sieve_resume --suite coordinator
    )
    set_tests_properties(
        DistributedSieveWorkerCoordinator
        PROPERTIES LABELS "fast" TIMEOUT 180
    )
    add_test(
        NAME DistributedSieveMergePreparedProtection
        COMMAND test_distributed_sieve_resume --suite merge-prepared-protection
    )
    set_tests_properties(
        DistributedSieveMergePreparedProtection
        PROPERTIES LABELS "fast" TIMEOUT 60
    )
    endif()

    add_executable(test_poly_checkpoint
        tests/test_poly_checkpoint.cpp
    )
    target_link_libraries(test_poly_checkpoint PRIVATE gnfs_core Threads::Threads)
    add_test(NAME PolyCheckpoint COMMAND test_poly_checkpoint)
    set_tests_properties(PolyCheckpoint PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_fb_checkpoint
        tests/test_fb_checkpoint.cpp
    )
    target_link_libraries(test_fb_checkpoint PRIVATE gnfs_core Threads::Threads)
    add_test(NAME FbCheckpoint COMMAND test_fb_checkpoint)
    set_tests_properties(FbCheckpoint PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_full_resume
        tests/test_full_resume.cpp
    )
    target_link_libraries(test_full_resume PRIVATE gnfs_core Threads::Threads)
    add_test(NAME FullResume COMMAND test_full_resume)
    set_tests_properties(FullResume PROPERTIES LABELS "slow" TIMEOUT 120)

    add_executable(test_krylov_sequence_mmap
        tests/test_krylov_sequence_mmap.cpp
    )
    target_link_libraries(test_krylov_sequence_mmap PRIVATE gnfs_core Threads::Threads)
    add_test(NAME KrylovSequenceMmap COMMAND test_krylov_sequence_mmap)
    set_tests_properties(KrylovSequenceMmap PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_bw_krylov_mmap_integration
        tests/test_bw_krylov_mmap_integration.cpp
    )
    target_link_libraries(test_bw_krylov_mmap_integration PRIVATE gnfs_core Threads::Threads)
    add_test(NAME BWKrylovMmapIntegration COMMAND test_bw_krylov_mmap_integration)
    set_tests_properties(BWKrylovMmapIntegration PROPERTIES LABELS "fast" TIMEOUT 60)

    add_executable(test_bw_krylov_parallel
        tests/test_bw_krylov_parallel.cpp
    )
    target_link_libraries(test_bw_krylov_parallel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME BWKrylovParallel COMMAND test_bw_krylov_parallel)
    set_tests_properties(BWKrylovParallel PROPERTIES LABELS "fast" TIMEOUT 120)

    add_executable(test_krylov_compress
        tests/test_krylov_compress.cpp
    )
    target_link_libraries(test_krylov_compress PRIVATE gnfs_core Threads::Threads)
    add_test(NAME KrylovCompress COMMAND test_krylov_compress)
    set_tests_properties(KrylovCompress PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_krylov_compression
        tests/test_krylov_compression.cpp
    )
    target_link_libraries(test_krylov_compression PRIVATE gnfs_core Threads::Threads)
    add_test(NAME KrylovCompression COMMAND test_krylov_compression)
    set_tests_properties(KrylovCompression PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_cofactor
        tests/test_cofactor.cpp
    )
    target_link_libraries(test_cofactor PRIVATE gnfs_core Threads::Threads)
    add_test(NAME Cofactor COMMAND test_cofactor)
    set_tests_properties(Cofactor PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_cofactor_attempt_context
        tests/test_cofactor_attempt_context.cpp
    )
    target_link_libraries(test_cofactor_attempt_context PRIVATE gnfs_core Threads::Threads)
    add_test(NAME CofactorAttemptContext COMMAND test_cofactor_attempt_context)
    set_tests_properties(CofactorAttemptContext PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_cofactor_seed_provider
        tests/test_cofactor_seed_provider.cpp
    )
    target_link_libraries(test_cofactor_seed_provider PRIVATE gnfs_core Threads::Threads)
    add_test(NAME CofactorSeedProvider COMMAND test_cofactor_seed_provider)
    set_tests_properties(CofactorSeedProvider PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_candidate_chunk_plan
        tests/test_candidate_chunk_plan.cpp
    )
    target_link_libraries(test_candidate_chunk_plan PRIVATE gnfs_core)
    add_test(NAME CandidateChunkPlan COMMAND test_candidate_chunk_plan)
    set_tests_properties(CandidateChunkPlan PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_candidate_batch
        tests/test_candidate_batch.cpp
    )
    target_link_libraries(test_candidate_batch PRIVATE gnfs_core)
    add_test(NAME CandidateBatch COMMAND test_candidate_batch)
    set_tests_properties(CandidateBatch PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_trial_wheel
        tests/test_trial_wheel.cpp
    )
    target_link_libraries(test_trial_wheel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME TrialWheel COMMAND test_trial_wheel)
    set_tests_properties(TrialWheel PROPERTIES LABELS "instant" TIMEOUT 10)

    # Reciprocal pre-check of TrialDivider against `%`: the remainder helper,
    # then the rational and the algebraic path against a norm-first reference.
    add_executable(test_trial_division_reciprocal
        tests/test_trial_division_reciprocal.cpp
    )
    target_link_libraries(test_trial_division_reciprocal PRIVATE gnfs_core)
    add_test(NAME TrialDivisionReciprocal COMMAND test_trial_division_reciprocal)
    set_tests_properties(TrialDivisionReciprocal PROPERTIES LABELS "instant" TIMEOUT 30)

    # Micro-benchmark: not run by default test suites (label "bench")
    # Invoke manually:  ./build-release/test_trial_wheel_bench [count] [seed]
    add_executable(test_trial_wheel_bench
        tests/test_trial_wheel_bench.cpp
    )
    target_link_libraries(test_trial_wheel_bench PRIVATE gnfs_core Threads::Threads)
    add_test(NAME TrialWheelBench COMMAND test_trial_wheel_bench 100000)
    set_tests_properties(TrialWheelBench PROPERTIES LABELS "bench" TIMEOUT 120)

    add_executable(test_squfof
        tests/test_squfof.cpp
    )
    target_link_libraries(test_squfof PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SQUFOF COMMAND test_squfof)
    set_tests_properties(SQUFOF PROPERTIES LABELS "instant" TIMEOUT 10)

    # Deterministic 192-case x production-multiplier counterfactual matrix and
    # exact subset-DP policy oracle. It asserts identities and work counts, not wall time.
    add_executable(test_squfof_strategy_oracle
        tests/test_squfof_strategy_oracle.cpp
    )
    target_link_libraries(test_squfof_strategy_oracle PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SQUFOFStrategyOracle COMMAND test_squfof_strategy_oracle)
    set_tests_properties(SQUFOFStrategyOracle PROPERTIES LABELS "fast" TIMEOUT 60)

    # Outcome-blind prospective corpus and split contract for SQUFOF budget work.
    add_executable(test_squfof_budget_corpus
        tests/test_squfof_budget_corpus.cpp
    )
    add_test(NAME SQUFOFBudgetCorpus COMMAND test_squfof_budget_corpus)
    set_tests_properties(SQUFOFBudgetCorpus PROPERTIES LABELS "instant" TIMEOUT 10)

    # Outcome-blind factor-balance challenge corpus sealed before its first probe.
    add_executable(test_squfof_success_challenge_corpus
        tests/test_squfof_success_challenge_corpus.cpp
    )
    add_test(NAME SQUFOFSuccessChallengeCorpus COMMAND test_squfof_success_challenge_corpus)
    set_tests_properties(SQUFOFSuccessChallengeCorpus PROPERTIES LABELS "instant" TIMEOUT 10)

    # Sealed two-cap success challenge with raw-factor and deterministic work gates.
    add_executable(test_squfof_success_challenge_oracle
        tests/test_squfof_success_challenge_oracle.cpp
    )
    target_link_libraries(test_squfof_success_challenge_oracle PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SQUFOFSuccessChallengeOracle COMMAND test_squfof_success_challenge_oracle)
    set_tests_properties(SQUFOFSuccessChallengeOracle PROPERTIES LABELS "fast" TIMEOUT 120)

    # Deterministic case-by-slot-by-cap matrix and offline budget policy gates.
    add_executable(test_squfof_budget_oracle
        tests/test_squfof_budget_oracle.cpp
    )
    target_link_libraries(test_squfof_budget_oracle PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SQUFOFBudgetOracle COMMAND test_squfof_budget_oracle)
    set_tests_properties(SQUFOFBudgetOracle PROPERTIES LABELS "fast" TIMEOUT 120)

    # Fixed production-derived SQUFOF strategy corpus. Timings are manual
    # comparison evidence, so this Release-only target stays out of routine CTest lanes.
    add_executable(test_squfof_bench
        tests/test_squfof_bench.cpp
    )
    target_compile_definitions(test_squfof_bench PRIVATE
        GNFS_SQUFOF_BENCH_BUILD_TYPE="$<CONFIG>")
    target_link_libraries(test_squfof_bench PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SQUFOFBench COMMAND test_squfof_bench)
    set_tests_properties(SQUFOFBench PROPERTIES DISABLED TRUE
        LABELS "bench" TIMEOUT 120)

    add_executable(test_brent_pollard_rho
        tests/test_brent_pollard_rho.cpp
    )
    target_link_libraries(test_brent_pollard_rho PRIVATE gnfs_core Threads::Threads)
    add_test(NAME BrentPollardRho COMMAND test_brent_pollard_rho)
    set_tests_properties(BrentPollardRho PROPERTIES LABELS "instant" TIMEOUT 60)

    add_executable(test_survival_predictor
        tests/test_survival_predictor.cpp
    )
    target_link_libraries(test_survival_predictor PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SurvivalPredictor COMMAND test_survival_predictor)
    set_tests_properties(SurvivalPredictor PROPERTIES LABELS "instant" TIMEOUT 30)

    add_executable(test_batch_ecm
        tests/test_batch_ecm.cpp
    )
    target_link_libraries(test_batch_ecm PRIVATE gnfs_core Threads::Threads)
    add_test(NAME BatchECM COMMAND test_batch_ecm)
    # Debug build runs ECM Stage 1/Stage 2 inside test_batch_vs_factor_success_parity,
    # which can take ~5-30s under sanitizers (mont_mul + mont_double inner loop slow).
    # Marked as fast (60s budget) to accommodate Debug+sanitizers.
    set_tests_properties(BatchECM PROPERTIES LABELS "fast" TIMEOUT 60)

    add_executable(test_ecm_curve_plan
        tests/test_ecm_curve_plan.cpp
    )
    target_link_libraries(test_ecm_curve_plan PRIVATE gnfs_core Threads::Threads)
    add_test(NAME EcmCurvePlan COMMAND test_ecm_curve_plan)
    set_tests_properties(EcmCurvePlan PROPERTIES LABELS "fast" TIMEOUT 60)

    # Micro-benchmark: not run by default test suites (label "bench")
    # Invoke manually:  ./build-release/test_batch_ecm_bench [count] [seed]
    add_executable(test_batch_ecm_bench
        tests/test_batch_ecm_bench.cpp
    )
    target_link_libraries(test_batch_ecm_bench PRIVATE gnfs_core Threads::Threads)
    add_test(NAME BatchECMBench COMMAND test_batch_ecm_bench 500)
    set_tests_properties(BatchECMBench PROPERTIES LABELS "bench" TIMEOUT 300)

    # ECM Stage 3 (Brent-Suyama polynomial extension) -- unit tests
    add_executable(test_ecm_brent_suyama
        tests/test_ecm_brent_suyama.cpp
    )
    target_link_libraries(test_ecm_brent_suyama PRIVATE gnfs_core Threads::Threads)
    add_test(NAME EcmBrentSuyama COMMAND test_ecm_brent_suyama)
    set_tests_properties(EcmBrentSuyama PROPERTIES LABELS "instant" TIMEOUT 30)

    # ECM Stage 3 benchmark -- Brent-Suyama vs classical BSGS
    # Slow tier (60s) -- not run by smoke; run via `./scripts/test.sh module cofactor --slow`
    add_executable(test_ecm_brent_suyama_bench
        tests/test_ecm_brent_suyama_bench.cpp
    )
    target_link_libraries(test_ecm_brent_suyama_bench PRIVATE gnfs_core Threads::Threads)
    add_test(NAME EcmBrentSuyamaBench COMMAND test_ecm_brent_suyama_bench 100)
    set_tests_properties(EcmBrentSuyamaBench PROPERTIES LABELS "slow" TIMEOUT 120)

    add_executable(test_linalg
        tests/test_linalg.cpp
    )
    target_link_libraries(test_linalg PRIVATE gnfs_core Threads::Threads)
    add_test(NAME LinearAlgebra COMMAND test_linalg)
    set_tests_properties(LinearAlgebra PROPERTIES LABELS "instant" TIMEOUT 10)

    # SGE batch-pivot ENV gate + canonical-form parity tests.
    # Verifies GNFS_SGE_BATCH_PIVOTS=N produces equivalent SGE-reduced matrix
    # for N in {1, 2, 4, 8, 16, 32, 64}. See
    # include/gnfs/linalg/sge_batch_pivots.hpp for the equivalence invariant.
    add_executable(test_sge_batch_pivots
        tests/test_sge_batch_pivots.cpp
    )
    target_link_libraries(test_sge_batch_pivots PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SGEBatchPivots COMMAND test_sge_batch_pivots)
    set_tests_properties(SGEBatchPivots PROPERTIES LABELS "instant" TIMEOUT 60)

    # SGE stage accounting: SGE::preprocess() records the time of its
    # weight-1 cascade and weight-2 merge stages and the merge counts that
    # Pipeline::matrix_phase() logs as `SGE timings`.
    add_executable(test_sge_timings
        tests/test_sge_timings.cpp
    )
    target_link_libraries(test_sge_timings PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SGETimings COMMAND test_sge_timings)
    set_tests_properties(SGETimings PROPERTIES LABELS "instant" TIMEOUT 10)

    # SGE column-to-row index: the linked lists of preprocess() give the same
    # reduced matrix, row compositions, column map, and counters as the vector
    # index they replaced, which the test keeps as its reference. See
    # include/gnfs/linalg/sge_column_row_lists.hpp.
    add_executable(test_sge_column_row_lists
        tests/test_sge_column_row_lists.cpp
    )
    target_link_libraries(test_sge_column_row_lists PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SGEColumnRowLists COMMAND test_sge_column_row_lists)
    set_tests_properties(SGEColumnRowLists PROPERTIES LABELS "instant" TIMEOUT 30)

    add_executable(test_sqrt
        tests/test_sqrt.cpp
    )
    target_link_libraries(test_sqrt PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SquareRoot COMMAND test_sqrt)
    set_tests_properties(SquareRoot PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_gnfs_e2e
        tests/test_gnfs_e2e.cpp
    )
    target_link_libraries(test_gnfs_e2e PRIVATE gnfs_core Threads::Threads)
    add_test(NAME GNFS_E2E COMMAND test_gnfs_e2e)
    set_tests_properties(GNFS_E2E PROPERTIES LABELS "slow" TIMEOUT 600)

    # Kleinjung 多项式选择测试
    add_executable(test_murphy
        tests/test_murphy.cpp
    )
    target_link_libraries(test_murphy PRIVATE gnfs_core Threads::Threads)
    add_test(NAME Murphy COMMAND test_murphy)
    set_tests_properties(Murphy PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_root_property_cache
        tests/test_root_property_cache.cpp
    )
    target_link_libraries(test_root_property_cache PRIVATE gnfs_core Threads::Threads)
    add_test(NAME RootPropertyCache COMMAND test_root_property_cache)
    set_tests_properties(RootPropertyCache PROPERTIES LABELS "instant" TIMEOUT 60)

    add_executable(test_rotation_incremental
        tests/test_rotation_incremental.cpp
    )
    target_link_libraries(test_rotation_incremental PRIVATE gnfs_core Threads::Threads)
    add_test(NAME RotationIncremental COMMAND test_rotation_incremental)
    set_tests_properties(RotationIncremental PROPERTIES LABELS "instant" TIMEOUT 30)

    add_executable(test_kleinjung
        tests/test_kleinjung.cpp
    )
    target_link_libraries(test_kleinjung PRIVATE gnfs_core Threads::Threads)
    add_test(NAME Kleinjung COMMAND test_kleinjung)
    set_tests_properties(Kleinjung PROPERTIES LABELS "slow" TIMEOUT 300)

    add_executable(test_kleinjung_large
        tests/test_kleinjung_large.cpp
    )
    target_link_libraries(test_kleinjung_large PRIVATE gnfs_core Threads::Threads)
    add_test(NAME KleinjungLarge COMMAND test_kleinjung_large)
    set_tests_properties(KleinjungLarge PROPERTIES LABELS "heavy" TIMEOUT 1800)

    add_executable(test_bai_brent_poly
        tests/test_bai_brent_poly.cpp
    )
    target_link_libraries(test_bai_brent_poly PRIVATE gnfs_core Threads::Threads)
    add_test(NAME BaiBrentPoly COMMAND test_bai_brent_poly)
    set_tests_properties(BaiBrentPoly PROPERTIES LABELS "fast" TIMEOUT 60)

    add_executable(test_bai_brent_benchmark
        tests/test_bai_brent_benchmark.cpp
    )
    target_link_libraries(test_bai_brent_benchmark PRIVATE gnfs_core Threads::Threads)
    # Not added to CTest -- standalone diagnostic, run manually for Murphy E A/B.

    add_executable(test_factor_with_kleinjung
        tests/test_factor_with_kleinjung.cpp
    )
    target_link_libraries(test_factor_with_kleinjung PRIVATE gnfs_core Threads::Threads)
    add_test(NAME FactorWithKleinjung COMMAND test_factor_with_kleinjung)
    # 27/40/50-bit semiprime end-to-end; routinely takes > 5 minutes on CI runners.
    set_tests_properties(FactorWithKleinjung PROPERTIES LABELS "slow" TIMEOUT 900)

    add_executable(test_sqrt_debug
        tests/test_sqrt_debug.cpp
    )
    target_link_libraries(test_sqrt_debug PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SqrtDebug COMMAND test_sqrt_debug)
    set_tests_properties(SqrtDebug PROPERTIES LABELS "instant" TIMEOUT 10)

    # Nguyen hybrid Hensel lift parallel dispatch (GNFS_SQRT_HENSEL_THREADS)
    add_executable(test_hensel_product_worker_failure tests/test_hensel_product_worker_failure.cpp)
    target_link_libraries(test_hensel_product_worker_failure PRIVATE gnfs_core Threads::Threads)
    add_test(NAME HenselProductWorkerFailure COMMAND test_hensel_product_worker_failure)
    set_tests_properties(HenselProductWorkerFailure PROPERTIES LABELS "fast" TIMEOUT 120)

    add_executable(test_hensel_parallel
        tests/test_hensel_parallel.cpp
    )
    target_link_libraries(test_hensel_parallel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME HenselParallel COMMAND test_hensel_parallel)
    set_tests_properties(HenselParallel PROPERTIES LABELS "instant" TIMEOUT 60)

    # Balanced product tree matches the sequential accumulation bit for bit
    add_executable(test_hensel_product_tree
        tests/test_hensel_product_tree.cpp
    )
    target_link_libraries(test_hensel_product_tree PRIVATE gnfs_core Threads::Threads)
    add_test(NAME HenselProductTree COMMAND test_hensel_product_tree)
    set_tests_properties(HenselProductTree PROPERTIES LABELS "instant" TIMEOUT 60)

    # Improved Couveignes for large class groups (2026-05-21)
    add_executable(test_couveignes_large_class_group
        tests/test_couveignes_large_class_group.cpp
    )
    target_link_libraries(test_couveignes_large_class_group PRIVATE gnfs_core Threads::Threads)
    add_test(NAME CouveignesLargeClassGroup COMMAND test_couveignes_large_class_group)
    set_tests_properties(CouveignesLargeClassGroup PROPERTIES LABELS "instant" TIMEOUT 60)

    # Couveignes sign-pattern parallel search (GNFS_COUVEIGNES_PARALLEL_THREADS)
    add_executable(test_couveignes_parallel
        tests/test_couveignes_parallel.cpp
    )
    target_link_libraries(test_couveignes_parallel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME CouveignesParallel COMMAND test_couveignes_parallel)
    set_tests_properties(CouveignesParallel PROPERTIES LABELS "instant" TIMEOUT 60)

    # 渐进式测试 — 支持命令行参数选择级别
    add_executable(test_gnfs_progressive
        tests/test_gnfs_progressive.cpp
    )
    target_link_libraries(test_gnfs_progressive PRIVATE gnfs_core Threads::Threads)
    add_test(NAME GNFS_Progressive_L1 COMMAND test_gnfs_progressive 1 1)
    add_test(NAME GNFS_Progressive_L2 COMMAND test_gnfs_progressive 2 2)
    set_tests_properties(GNFS_Progressive_L1 PROPERTIES LABELS "fast" TIMEOUT 60)
    set_tests_properties(GNFS_Progressive_L2 PROPERTIES LABELS "fast" TIMEOUT 120)
    # Level 3+ 不加入 ctest — 手动运行: ./test_gnfs_progressive 3

    # 参数计算器测试
    add_executable(test_params
        tests/test_params.cpp
    )
    target_link_libraries(test_params PRIVATE gnfs_core Threads::Threads)
    add_test(NAME Params COMMAND test_params)
    set_tests_properties(Params PROPERTIES LABELS "instant" TIMEOUT 10)

    # 整系数多项式测试
    add_executable(test_int_polynomial
        tests/test_int_polynomial.cpp
    )
    target_link_libraries(test_int_polynomial PRIVATE gnfs_core Threads::Threads)
    add_test(NAME IntPolynomial COMMAND test_int_polynomial)
    set_tests_properties(IntPolynomial PROPERTIES LABELS "instant" TIMEOUT 10)

    # Polynomial Half-GCD (Knuth-Schönhage HGCD over F_p[x])
    add_executable(test_half_gcd
        tests/test_half_gcd.cpp
    )
    target_link_libraries(test_half_gcd PRIVATE gnfs_core Threads::Threads)
    add_test(NAME HalfGCD COMMAND test_half_gcd)
    set_tests_properties(HalfGCD PROPERTIES LABELS "instant" TIMEOUT 60)

    # Polynomial Karatsuba multiplication helper (sub-quadratic primitive
    # backing Half-GCD; ENV-gated threshold dispatch to schoolbook)
    add_executable(test_poly_karatsuba
        tests/test_poly_karatsuba.cpp
    )
    target_link_libraries(test_poly_karatsuba PRIVATE gnfs_core Threads::Threads)
    add_test(NAME PolyKaratsuba COMMAND test_poly_karatsuba)
    set_tests_properties(PolyKaratsuba PROPERTIES LABELS "instant" TIMEOUT 60)

    # Polynomial multi-point Horner batched evaluation SIMD helper
    # (NEON 2-lane / AVX2 4-lane; ENV-gated; bit-for-bit parity vs scalar)
    add_executable(test_horner_batch_simd
        tests/test_horner_batch_simd.cpp
    )
    target_link_libraries(test_horner_batch_simd PRIVATE gnfs_core)
    add_test(NAME HornerBatchSIMD COMMAND test_horner_batch_simd)
    set_tests_properties(HornerBatchSIMD PROPERTIES LABELS "instant" TIMEOUT 60)

    # Polynomial Newton-reciprocal divrem helper (sub-quadratic primitive,
    # bit-for-bit parity with schoolbook reference; ENV-gated three-state
    # dispatch with default-OFF Auto routing)
    add_executable(test_divrem_subquadratic
        tests/test_divrem_subquadratic.cpp
    )
    target_link_libraries(test_divrem_subquadratic PRIVATE gnfs_core Threads::Threads)
    add_test(NAME DivremSubquadratic COMMAND test_divrem_subquadratic)
    set_tests_properties(DivremSubquadratic PROPERTIES LABELS "instant" TIMEOUT 60)

    # Polynomial 3-prime NTT multiplication helper (O(n log n) primitive
    # via Schönhage-friendly NTT primes + Garner CRT reconstruction;
    # ENV-gated three-state dispatch, schoolbook parity invariant)
    add_executable(test_poly_ntt
        tests/test_poly_ntt.cpp
    )
    target_link_libraries(test_poly_ntt PRIVATE gnfs_core Threads::Threads)
    add_test(NAME PolyNTT COMMAND test_poly_ntt)
    set_tests_properties(PolyNTT PROPERTIES LABELS "instant" TIMEOUT 60)

    # Polynomial modular squaring helper (work-halved schoolbook square +
    # Karatsuba squaring above threshold; bit-for-bit parity with W9
    # karatsuba_mul_mod(a, a, p, out); ENV-gated three-state dispatch)
    add_executable(test_poly_square
        tests/test_poly_square.cpp
    )
    target_link_libraries(test_poly_square PRIVATE gnfs_core Threads::Threads)
    add_test(NAME PolySquare COMMAND test_poly_square)
    set_tests_properties(PolySquare PROPERTIES LABELS "instant" TIMEOUT 60)

    # F_p[x] coefficient batch add / sub mod-p SIMD helper (W14 T2):
    # NEON 4-lane + AVX2 8-lane wide add/sub with conditional reduce
    # against p. ENV-gated three-state dispatch (GNFS_POLY_ADD_MOD_SIMD).
    # SIMD-acceleration window p <= 2^31; falls back to scalar (uint64
    # widening) for larger p.
    add_executable(test_poly_add_mod_simd
        tests/test_poly_add_mod_simd.cpp
    )
    target_link_libraries(test_poly_add_mod_simd PRIVATE gnfs_core)
    add_test(NAME PolyAddModSimd COMMAND test_poly_add_mod_simd)
    set_tests_properties(PolyAddModSimd PROPERTIES LABELS "instant" TIMEOUT 60)

    # F_p[x] batched modular Horner evaluation SIMD helper (W15 T2):
    # NEON 2-lane + AVX2 4-lane consolidated loads of evaluation points
    # with inner uint64 mul-add-reduce per lane. Sibling of W10 T2 (int64
    # Horner) and W14 T2 (F_p[x] add/sub). ENV-gated three-state dispatch
    # (GNFS_POLY_HORNER_MOD_SIMD). SIMD-acceleration window p <= 2^31;
    # falls back to scalar reference for larger p (scalar path supports
    # the full p < 2^32 range via uint64 widening).
    add_executable(test_poly_horner_mod_simd
        tests/test_poly_horner_mod_simd.cpp
    )
    target_link_libraries(test_poly_horner_mod_simd PRIVATE gnfs_core)
    add_test(NAME PolyHornerModSimd COMMAND test_poly_horner_mod_simd)
    set_tests_properties(PolyHornerModSimd PROPERTIES LABELS "instant" TIMEOUT 60)

    # 关系过滤器测试
    add_executable(test_filter
        tests/test_filter.cpp
    )
    target_link_libraries(test_filter PRIVATE gnfs_core Threads::Threads)
    add_test(NAME Filter COMMAND test_filter)
    set_tests_properties(Filter PROPERTIES LABELS "instant" TIMEOUT 10)

    # Canonical full-width odd-large-prime contract and consumer agreement.
    add_executable(test_lp_key_contract
        tests/test_lp_key_contract.cpp
    )
    target_link_libraries(test_lp_key_contract PRIVATE gnfs_core Threads::Threads)
    add_test(NAME LPKeyContract COMMAND test_lp_key_contract)
    set_tests_properties(LPKeyContract PROPERTIES LABELS "instant" TIMEOUT 10)

    # Exact raw (a,b) and merged-source identity regressions.
    add_executable(test_relation_identity
        tests/test_relation_identity.cpp
    )
    target_link_libraries(test_relation_identity PRIVATE gnfs_core Threads::Threads)
    add_test(NAME RelationIdentity COMMAND test_relation_identity)
    set_tests_properties(RelationIdentity PROPERTIES LABELS "instant" TIMEOUT 10)

    # Shared relation-reduction engine, storage boundaries, and strategy contract.
    add_executable(test_relation_reduction_engine
        tests/test_relation_reduction_engine.cpp
    )
    target_link_libraries(test_relation_reduction_engine PRIVATE gnfs_core Threads::Threads)
    add_test(NAME RelationReductionEngine COMMAND test_relation_reduction_engine)
    set_tests_properties(RelationReductionEngine PROPERTIES LABELS "fast" TIMEOUT 30)

    # Multi-size finalized-OOC structured source and cross-worker determinism gate.
    add_executable(test_structured_ooc_scale
        tests/test_structured_ooc_scale.cpp
    )
    target_compile_definitions(test_structured_ooc_scale PRIVATE
        GNFS_STRUCTURED_OOC_SCALE_BUILD_TYPE="$<CONFIG>")
    target_link_libraries(test_structured_ooc_scale PRIVATE gnfs_core Threads::Threads)
    add_test(NAME StructuredOOCScale COMMAND test_structured_ooc_scale)
    set_tests_properties(StructuredOOCScale PROPERTIES LABELS "gate" TIMEOUT 180)
    add_test(NAME StructuredOOCDenseStage
        COMMAND test_structured_ooc_scale --dense-stage-case 4)
    set_tests_properties(StructuredOOCDenseStage PROPERTIES DISABLED TRUE
        LABELS "bench;stress" TIMEOUT 600)

    # Real 120-bit sieve-to-reduction transition. The fixed prefix compares a
    # one-lane legacy route with the bounded multi-lane structured route and
    # carries both results through full matrix construction.
    add_executable(test_structured_filter_pipeline_120bit
        tests/test_structured_filter_pipeline_120bit.cpp
    )
    target_link_libraries(test_structured_filter_pipeline_120bit PRIVATE gnfs_core Threads::Threads)
    add_test(NAME StructuredFilterPipeline120bit COMMAND test_structured_filter_pipeline_120bit)
    set_tests_properties(StructuredFilterPipeline120bit PROPERTIES LABELS "heavy" TIMEOUT 600)

    # Real 50-digit Pipeline prefix probe. Disabled by default because even the
    # four-special-Q bound exercises the production sieve and factor-base path.
    add_executable(test_structured_ooc_50d_probe
        tests/test_structured_ooc_50d_probe.cpp
    )
    target_link_libraries(test_structured_ooc_50d_probe PRIVATE gnfs_core Threads::Threads)
    add_test(NAME StructuredOOC50dProbe
        COMMAND test_structured_ooc_50d_probe --strategy structured --max-special-q 4)
    set_tests_properties(StructuredOOC50dProbe PROPERTIES DISABLED TRUE
        LABELS "stress" TIMEOUT 3600)
    if(ZSH_EXECUTABLE AND Python3_Interpreter_FOUND)
        add_test(NAME StructuredOOC50dContract
            COMMAND ${CMAKE_COMMAND} -E env
                "GNFS_50D_PROBE_EXECUTABLE=$<TARGET_FILE:test_structured_ooc_50d_probe>"
                "GNFS_PYTHON_EXECUTABLE=${Python3_EXECUTABLE}"
                "${ZSH_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/scripts/test.sh"
                --no-build --no-color check-50d-contracts)
        set_tests_properties(StructuredOOC50dContract PROPERTIES
            LABELS "fast"
            TIMEOUT 30
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    endif()

    # Fixed real 50-digit candidate corpus. The executable checks every
    # worker/chunk case against a serial oracle, but timings remain manual
    # measurement evidence and never enter routine CTest lanes.
    add_executable(test_candidate_batch_50d_sweep
        tests/test_candidate_batch_50d_sweep.cpp
    )
    target_compile_definitions(test_candidate_batch_50d_sweep PRIVATE
        GNFS_CANDIDATE_SWEEP_BUILD_TYPE="$<CONFIG>")
    target_link_libraries(test_candidate_batch_50d_sweep PRIVATE gnfs_core Threads::Threads)
    add_test(NAME CandidateBatch50dSweep COMMAND test_candidate_batch_50d_sweep)
    set_tests_properties(CandidateBatch50dSweep PROPERTIES DISABLED TRUE
        LABELS "bench;stress" TIMEOUT 900)

    # Sequential structured relation reduction and exact GF(2) oracle.
    add_executable(test_structured_filter
        tests/test_structured_filter.cpp
    )
    target_link_libraries(test_structured_filter PRIVATE gnfs_core Threads::Threads)
    add_test(NAME StructuredFilter COMMAND test_structured_filter)
    set_tests_properties(StructuredFilter PROPERTIES LABELS "instant" TIMEOUT 10)

    # Strict opt-in policy parsing and pre-snapshot strategy-family selection.
    add_executable(test_structured_filter_policy
        tests/test_structured_filter_policy.cpp
    )
    target_link_libraries(test_structured_filter_policy PRIVATE gnfs_core)
    add_test(NAME StructuredFilterPolicy COMMAND test_structured_filter_policy)
    set_tests_properties(StructuredFilterPolicy PROPERTIES LABELS "instant" TIMEOUT 10)

    # Deterministic weight-[3,8] tree bases and exact dependency-space oracle.
    add_executable(test_structured_tree_basis
        tests/test_structured_tree_basis.cpp
    )
    target_link_libraries(test_structured_tree_basis PRIVATE gnfs_core Threads::Threads)
    add_test(NAME StructuredTreeBasis COMMAND test_structured_tree_basis)
    set_tests_properties(StructuredTreeBasis PROPERTIES LABELS "instant" TIMEOUT 10)

    # Exhaustive/property coverage for structured tree-basis planning.
    add_executable(test_structured_tree_basis_property
        tests/test_structured_tree_basis_property.cpp
    )
    target_link_libraries(test_structured_tree_basis_property PRIVATE gnfs_core Threads::Threads)
    add_test(NAME StructuredTreeBasisProperty COMMAND test_structured_tree_basis_property)
    set_tests_properties(StructuredTreeBasisProperty PROPERTIES LABELS "instant" TIMEOUT 10)

    # Budgeted vector-backed structured driver limits and stop semantics.
    add_executable(test_structured_budgeted_driver
        tests/test_structured_budgeted_driver.cpp
    )
    target_link_libraries(test_structured_budgeted_driver PRIVATE gnfs_core Threads::Threads)
    add_test(NAME StructuredBudgetedDriver COMMAND test_structured_budgeted_driver)
    set_tests_properties(StructuredBudgetedDriver PROPERTIES LABELS "instant" TIMEOUT 10)

    # Immutable-snapshot candidate ordering and conflict-free batch selection.
    add_executable(test_structured_conflict_batch
        tests/test_structured_conflict_batch.cpp
    )
    target_link_libraries(test_structured_conflict_batch PRIVATE gnfs_core Threads::Threads)
    add_test(NAME StructuredConflictBatch COMMAND test_structured_conflict_batch)
    set_tests_properties(StructuredConflictBatch PROPERTIES LABELS "instant" TIMEOUT 10)

    # Drain-all parallel materialization over one immutable conflict-free batch.
    add_executable(test_structured_parallel_prepare
        tests/test_structured_parallel_prepare.cpp
    )
    target_link_libraries(test_structured_parallel_prepare PRIVATE gnfs_core Threads::Threads)
    add_test(NAME StructuredParallelPrepare COMMAND test_structured_parallel_prepare)
    set_tests_properties(StructuredParallelPrepare PROPERTIES LABELS "instant" TIMEOUT 10)

    # Atomic publication of prepared structured batches.
    add_executable(test_structured_batch_commit
        tests/test_structured_batch_commit.cpp
    )
    target_link_libraries(test_structured_batch_commit PRIVATE gnfs_core Threads::Threads)
    add_test(NAME StructuredBatchCommit COMMAND test_structured_batch_commit)
    set_tests_properties(StructuredBatchCommit PROPERTIES LABELS "instant" TIMEOUT 10)

    # Budgeted deterministic parallel structured-reduction driver.
    add_executable(test_structured_parallel_driver
        tests/test_structured_parallel_driver.cpp
    )
    target_link_libraries(test_structured_parallel_driver PRIVATE gnfs_core Threads::Threads)
    add_test(NAME StructuredParallelDriver COMMAND test_structured_parallel_driver)
    set_tests_properties(StructuredParallelDriver PROPERTIES LABELS "instant" TIMEOUT 10)

    # Macro-gated fatal-barrier and publication-boundary fault injection. The
    # implementation is compiled directly so production gnfs_core stays clean.
    add_executable(test_structured_parallel_failures
        tests/test_structured_parallel_failures.cpp
        src/relation/structured_reduction.cpp
    )
    target_compile_definitions(test_structured_parallel_failures
        PRIVATE GNFS_STRUCTURED_REDUCTION_TEST_HOOKS=1
    )
    target_link_libraries(test_structured_parallel_failures PRIVATE gnfs_core Threads::Threads)
    add_test(NAME StructuredParallelFailures COMMAND test_structured_parallel_failures)
    set_tests_properties(StructuredParallelFailures PROPERTIES LABELS "instant" TIMEOUT 10)

    # Incremental candidate enumeration of the parallel driver against its
    # per-pass full rebuild. The implementation is compiled directly so the
    # reference schedule stays behind the test hooks and out of gnfs_core.
    add_executable(test_structured_candidate_index
        tests/test_structured_candidate_index.cpp
        src/relation/structured_reduction.cpp
    )
    target_compile_definitions(test_structured_candidate_index
        PRIVATE GNFS_STRUCTURED_REDUCTION_TEST_HOOKS=1
    )
    target_link_libraries(test_structured_candidate_index PRIVATE gnfs_core Threads::Threads)
    add_test(NAME StructuredCandidateIndex COMMAND test_structured_candidate_index)
    set_tests_properties(StructuredCandidateIndex PROPERTIES LABELS "instant" TIMEOUT 10)

    # Deterministic bounded-shard construction of structured LP incidence.
    add_executable(test_structured_incidence_builder
        tests/test_structured_incidence_builder.cpp
    )
    target_link_libraries(test_structured_incidence_builder PRIVATE gnfs_core Threads::Threads)
    add_test(NAME StructuredIncidenceBuilder COMMAND test_structured_incidence_builder)
    set_tests_properties(StructuredIncidenceBuilder PROPERTIES LABELS "instant" TIMEOUT 10)

    # Structured source-XOR materialization and persistence contracts.
    add_executable(test_structured_materialization
        tests/test_structured_materialization.cpp
    )
    target_link_libraries(test_structured_materialization PRIVATE gnfs_core Threads::Threads)
    add_test(NAME StructuredMaterialization COMMAND test_structured_materialization)
    set_tests_properties(StructuredMaterialization PROPERTIES LABELS "instant" TIMEOUT 10)

    # Per-stage wall-clock record of the budgeted parallel reduction driver.
    add_executable(test_structured_reduction_timing
        tests/test_structured_reduction_timing.cpp
    )
    target_link_libraries(test_structured_reduction_timing PRIVATE gnfs_core Threads::Threads)
    add_test(NAME StructuredReductionTiming COMMAND test_structured_reduction_timing)
    set_tests_properties(StructuredReductionTiming PROPERTIES LABELS "instant" TIMEOUT 10)

    # Phase 0 radix-sort ENV gate + bit-for-bit parity with std::sort path
    add_executable(test_filter_radix_sort
        tests/test_filter_radix_sort.cpp
    )
    target_link_libraries(test_filter_radix_sort PRIVATE gnfs_core Threads::Threads)
    add_test(NAME FilterRadixSort COMMAND test_filter_radix_sort)
    set_tests_properties(FilterRadixSort PROPERTIES LABELS "instant" TIMEOUT 60)

    # LP key Bloom pre-screen helper (W9 T5)
    add_executable(test_lp_bloom
        tests/test_lp_bloom.cpp
    )
    target_link_libraries(test_lp_bloom PRIVATE gnfs_core)
    add_test(NAME LPBloom COMMAND test_lp_bloom)
    set_tests_properties(LPBloom PROPERTIES LABELS "instant" TIMEOUT 60)

    # LP key splitmix64 hash mixing helper (W11 T5)
    add_executable(test_lp_key_hash
        tests/test_lp_key_hash.cpp
    )
    target_link_libraries(test_lp_key_hash PRIVATE gnfs_core)
    add_test(NAME LPKeyHash COMMAND test_lp_key_hash)
    set_tests_properties(LPKeyHash PROPERTIES LABELS "instant" TIMEOUT 60)

    # Partial relation merger worker-pool dispatcher (GNFS_FILTER_MERGE_THREADS)
    add_executable(test_merger_parallel
        tests/test_merger_parallel.cpp
    )
    target_link_libraries(test_merger_parallel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME MergerParallel COMMAND test_merger_parallel)
    set_tests_properties(MergerParallel PROPERTIES LABELS "instant" TIMEOUT 60)

    # V3 Clique Merge backup (header-only, in include/gnfs/relation/clique_merger.hpp)
    add_executable(test_clique_merger
        tests/test_clique_merger.cpp
    )
    target_link_libraries(test_clique_merger PRIVATE gnfs_core Threads::Threads)
    add_test(NAME CliqueMerger COMMAND test_clique_merger)
    set_tests_properties(CliqueMerger PROPERTIES LABELS "instant" TIMEOUT 10)

    # V3 50d-like synthetic LP distribution test
    add_executable(test_clique_merger_50d_synthetic
        tests/test_clique_merger_50d_synthetic.cpp
    )
    target_link_libraries(test_clique_merger_50d_synthetic PRIVATE gnfs_core Threads::Threads)
    add_test(NAME CliqueMerger50dSynthetic COMMAND test_clique_merger_50d_synthetic)
    set_tests_properties(CliqueMerger50dSynthetic PROPERTIES LABELS "fast" TIMEOUT 60)

    # 3LP cofactor classification + decomposition (GNFS_3LP opt-in path)
    add_executable(test_3lp_cofactor
        tests/test_3lp_cofactor.cpp
    )
    target_link_libraries(test_3lp_cofactor PRIVATE gnfs_core Threads::Threads)
    add_test(NAME ThreeLpCofactor COMMAND test_3lp_cofactor)
    set_tests_properties(ThreeLpCofactor PROPERTIES LABELS "instant" TIMEOUT 30)

    # 3LP merger admission (V0 + V3 cascade BFS handle 3LP relations)
    add_executable(test_3lp_merge
        tests/test_3lp_merge.cpp
    )
    target_link_libraries(test_3lp_merge PRIVATE gnfs_core Threads::Threads)
    add_test(NAME ThreeLpMerge COMMAND test_3lp_merge)
    set_tests_properties(ThreeLpMerge PROPERTIES LABELS "instant" TIMEOUT 10)

    # Batch trial division (T5 Stage 1) — shared small-primes table sweep
    add_executable(test_batch_trial
        tests/test_batch_trial.cpp
    )
    target_link_libraries(test_batch_trial PRIVATE gnfs_core Threads::Threads)
    add_test(NAME BatchTrial COMMAND test_batch_trial)
    set_tests_properties(BatchTrial PROPERTIES LABELS "instant" TIMEOUT 20)

    # ECM Montgomery curve warm-pool (T5 Stage 2) — pre-generated Suyama curves
    add_executable(test_ecm_curve_pool
        tests/test_ecm_curve_pool.cpp
    )
    target_link_libraries(test_ecm_curve_pool PRIVATE gnfs_core Threads::Threads)
    add_test(NAME EcmCurvePool COMMAND test_ecm_curve_pool)
    set_tests_properties(EcmCurvePool PROPERTIES LABELS "instant" TIMEOUT 30)

    # ECM sigma seed warm pool (W10 T3, GNFS_ECM_SIGMA_POOL_SIZE)
    add_executable(test_sigma_seed_pool
        tests/test_sigma_seed_pool.cpp
    )
    target_link_libraries(test_sigma_seed_pool PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SigmaSeedPool COMMAND test_sigma_seed_pool)
    set_tests_properties(SigmaSeedPool PROPERTIES LABELS "instant" TIMEOUT 60)

    # ECM Stage 2 multi-curve parallel dispatcher (GNFS_ECM_STAGE2_PARALLEL)
    add_executable(test_ecm_stage2_parallel
        tests/test_ecm_stage2_parallel.cpp
    )
    target_link_libraries(test_ecm_stage2_parallel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME EcmStage2Parallel COMMAND test_ecm_stage2_parallel)
    set_tests_properties(EcmStage2Parallel PROPERTIES LABELS "fast" TIMEOUT 60)

    # ECM Stage 1 multi-curve parallel dispatcher (GNFS_ECM_STAGE1_PARALLEL_THREADS)
    add_executable(test_ecm_stage1_parallel
        tests/test_ecm_stage1_parallel.cpp
    )
    target_link_libraries(test_ecm_stage1_parallel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME EcmStage1Parallel COMMAND test_ecm_stage1_parallel)
    set_tests_properties(EcmStage1Parallel PROPERTIES LABELS "instant" TIMEOUT 60)

    # Lattice basis reduction multi-basis parallel dispatcher
    # (GNFS_LATTICE_BASIS_PARALLEL_THREADS)
    add_executable(test_lattice_basis_parallel
        tests/test_lattice_basis_parallel.cpp
    )
    target_link_libraries(test_lattice_basis_parallel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME LatticeBasisParallel COMMAND test_lattice_basis_parallel)
    set_tests_properties(LatticeBasisParallel PROPERTIES LABELS "instant" TIMEOUT 60)

    # Sieve apply-tile parallel dispatcher
    # (GNFS_SIEVE_APPLY_TILE_THREADS). Orthogonal to W6
    # GNFS_SIEVE_REGION_TILE_BITS: that gate handles sequential
    # cache-blocking by tile size, this dispatcher handles parallel
    # work distribution across whatever tiles the caller produces.
    add_executable(test_sieve_apply_tile_parallel
        tests/test_sieve_apply_tile_parallel.cpp
    )
    target_link_libraries(test_sieve_apply_tile_parallel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SieveApplyTileParallel COMMAND test_sieve_apply_tile_parallel)
    set_tests_properties(SieveApplyTileParallel PROPERTIES LABELS "instant" TIMEOUT 60)

    # Lattice coordinate SIMD batch helper (GNFS_LATTICE_COORDS_SIMD).
    # NEON 2-lane / AVX2 4-lane batched (i, j) -> (a, b) projection for
    # the lattice sieve. Helper-only future infrastructure; the bucket
    # sieve main loop does not currently call into it.
    add_executable(test_lattice_coords_simd
        tests/test_lattice_coords_simd.cpp
    )
    target_link_libraries(test_lattice_coords_simd PRIVATE gnfs_core)
    add_test(NAME LatticeCoordsSimd COMMAND test_lattice_coords_simd)
    set_tests_properties(LatticeCoordsSimd PROPERTIES LABELS "instant" TIMEOUT 60)

    # Sieve uint8_t threshold count SIMD helper
    # (GNFS_SIEVE_COUNT_ABOVE_THRESHOLD_SIMD). NEON 16-lane / AVX2 32-lane
    # `count(values[i] >= threshold)` over a uint8 span — typical sieve
    # apply-phase candidate count primitive. Helper-only future
    # infrastructure; the bucket sieve main loop does not currently
    # call into it.
    add_executable(test_threshold_scan_simd
        tests/test_threshold_scan_simd.cpp
    )
    target_link_libraries(test_threshold_scan_simd PRIVATE gnfs_core)
    add_test(NAME ThresholdScanSimd COMMAND test_threshold_scan_simd)
    set_tests_properties(ThresholdScanSimd PROPERTIES LABELS "instant" TIMEOUT 60)

    # Sieve uint8_t saturated subtract SIMD helper
    # (GNFS_SIEVE_SATURATED_SUB_SIMD). NEON 16-lane `vqsubq_u8` /
    # AVX2 32-lane `_mm256_subs_epu8` in-place saturating subtract over
    # a uint8 span — typical sieve uniform-bias adjustment primitive
    # (`values[i] = max(0, int(values[i]) - bias)`). Helper-only
    # future infrastructure; the bucket sieve main loop does not
    # currently call into it.
    add_executable(test_saturated_sub_simd
        tests/test_saturated_sub_simd.cpp
    )
    target_link_libraries(test_saturated_sub_simd PRIVATE gnfs_core)
    add_test(NAME SaturatedSubSimd COMMAND test_saturated_sub_simd)
    set_tests_properties(SaturatedSubSimd PROPERTIES LABELS "instant" TIMEOUT 60)

    # Montgomery batch modular inversion helper (GNFS_ECM_BATCH_INV)
    add_executable(test_batch_inversion
        tests/test_batch_inversion.cpp
    )
    target_link_libraries(test_batch_inversion PRIVATE gnfs_core)
    add_test(NAME BatchInversion COMMAND test_batch_inversion)
    set_tests_properties(BatchInversion PROPERTIES LABELS "instant" TIMEOUT 60)

    # Trial division SIMD batch helper (GNFS_TRIAL_DIV_SIMD)
    add_executable(test_trial_div_simd
        tests/test_trial_div_simd.cpp
    )
    target_link_libraries(test_trial_div_simd PRIVATE gnfs_core)
    add_test(NAME TrialDivSimd COMMAND test_trial_div_simd)
    set_tests_properties(TrialDivSimd PROPERTIES LABELS "instant" TIMEOUT 60)

    # Cofactor per-stage timing telemetry helper (GNFS_COFACTOR_TIMING_ENABLE)
    add_executable(test_cofactor_stage_timing
        tests/test_cofactor_stage_timing.cpp
    )
    target_link_libraries(test_cofactor_stage_timing PRIVATE gnfs_core Threads::Threads)
    add_test(NAME CofactorStageTiming COMMAND test_cofactor_stage_timing)
    set_tests_properties(CofactorStageTiming PROPERTIES LABELS "instant" TIMEOUT 60)

    # ECM B1 prime-power expansion cache (W13 T3, GNFS_ECM_B1_CACHE_SIZE)
    add_executable(test_ecm_prime_cache
        tests/test_ecm_prime_cache.cpp
    )
    target_link_libraries(test_ecm_prime_cache PRIVATE gnfs_core Threads::Threads)
    add_test(NAME EcmPrimeCache COMMAND test_ecm_prime_cache)
    set_tests_properties(EcmPrimeCache PROPERTIES LABELS "instant" TIMEOUT 60)

    # Cofactor classification LRU result cache (W14 T3, GNFS_COFACTOR_RESULT_CACHE_SIZE)
    add_executable(test_cofactor_result_cache
        tests/test_cofactor_result_cache.cpp
    )
    target_link_libraries(test_cofactor_result_cache PRIVATE gnfs_core Threads::Threads)
    add_test(NAME CofactorResultCache COMMAND test_cofactor_result_cache)
    set_tests_properties(CofactorResultCache PROPERTIES LABELS "instant" TIMEOUT 60)

    # Brent-Pollard rho multi-config parallel dispatcher
    # (W15 T3, GNFS_BRENT_POLLARD_RHO_THREADS) — opt-in parallel fan-out
    # across independent (c, x0) rho configurations. Helper-only future
    # infrastructure; cofactorizer dispatch does not currently call into it.
    add_executable(test_brent_pollard_rho_parallel
        tests/test_brent_pollard_rho_parallel.cpp
    )
    target_link_libraries(test_brent_pollard_rho_parallel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME BrentPollardRhoParallel COMMAND test_brent_pollard_rho_parallel)
    set_tests_properties(BrentPollardRhoParallel PROPERTIES LABELS "instant" TIMEOUT 60)

    # Cofactor batch micro-benchmark (T5 Stage 4) — invoke manually
    # ./build/test_cofactor_batch_bench [count] [seed]
    add_executable(test_cofactor_batch_bench
        tests/test_cofactor_batch_bench.cpp
    )
    target_link_libraries(test_cofactor_batch_bench PRIVATE gnfs_core Threads::Threads)
    add_test(NAME CofactorBatchBench COMMAND test_cofactor_batch_bench 1000)
    set_tests_properties(CofactorBatchBench PROPERTIES LABELS "bench" TIMEOUT 120)

    # 回归测试
    add_executable(test_regressions
        tests/test_regressions.cpp
    )
    target_link_libraries(test_regressions PRIVATE gnfs_core Threads::Threads)
    add_test(NAME Regressions COMMAND test_regressions)
    set_tests_properties(Regressions PROPERTIES LABELS "instant" TIMEOUT 10)

    # PolynomialContext 单元测试
    add_executable(test_polynomial_context
        tests/test_polynomial_context.cpp
    )
    target_link_libraries(test_polynomial_context PRIVATE gnfs_core Threads::Threads)
    add_test(NAME PolynomialContext COMMAND test_polynomial_context)
    set_tests_properties(PolynomialContext PROPERTIES LABELS "instant" TIMEOUT 10)

    # BaseMSelector 单元测试
    add_executable(test_base_m
        tests/test_base_m.cpp
    )
    target_link_libraries(test_base_m PRIVATE gnfs_core Threads::Threads)
    add_test(NAME BaseM COMMAND test_base_m)
    set_tests_properties(BaseM PROPERTIES LABELS "instant" TIMEOUT 10)

    # PolynomialOptimizer 单元测试
    add_executable(test_polynomial_optimizer
        tests/test_polynomial_optimizer.cpp
    )
    target_link_libraries(test_polynomial_optimizer PRIVATE gnfs_core Threads::Threads)
    add_test(NAME PolynomialOptimizer COMMAND test_polynomial_optimizer)
    set_tests_properties(PolynomialOptimizer PROPERTIES LABELS "instant" TIMEOUT 10)

    # ClassGroup 单元测试
    add_executable(test_class_group
        tests/test_class_group.cpp
    )
    target_link_libraries(test_class_group PRIVATE gnfs_core Threads::Threads)
    add_test(NAME ClassGroup COMMAND test_class_group)
    set_tests_properties(ClassGroup PROPERTIES LABELS "instant" TIMEOUT 10)

    # 边界/极端情况测试
    add_executable(test_edge_cases
        tests/test_edge_cases.cpp
    )
    target_link_libraries(test_edge_cases PRIVATE gnfs_core Threads::Threads)
    add_test(NAME EdgeCases COMMAND test_edge_cases)
    set_tests_properties(EdgeCases PROPERTIES LABELS "instant" TIMEOUT 10)

    # Schirokauer degree-4 diagnostic
    add_executable(test_schirokauer_deg4
        tests/test_schirokauer_deg4.cpp
    )
    target_link_libraries(test_schirokauer_deg4 PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SchirokaureDeg4 COMMAND test_schirokauer_deg4)
    set_tests_properties(SchirokaureDeg4 PROPERTIES LABELS "instant" TIMEOUT 10)

    # FastPoly high-degree convolution regression
    add_executable(test_schirokauer_fastpoly
        tests/test_schirokauer_fastpoly.cpp
    )
    target_link_libraries(test_schirokauer_fastpoly PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SchirokauerFastPoly COMMAND test_schirokauer_fastpoly)
    set_tests_properties(SchirokauerFastPoly PROPERTIES LABELS "instant" TIMEOUT 10)

    # Schirokauer strip-ℓ math regression (instant)
    add_executable(test_schirokauer_strip
        tests/test_schirokauer_strip.cpp
    )
    target_link_libraries(test_schirokauer_strip PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SchirokauerStrip COMMAND test_schirokauer_strip)
    set_tests_properties(SchirokauerStrip PROPERTIES LABELS "instant" TIMEOUT 10)

    # Schirokauer per-relation parallel dispatch (GNFS_SCHIROKAUER_THREADS)
    add_executable(test_schirokauer_parallel
        tests/test_schirokauer_parallel.cpp
    )
    target_link_libraries(test_schirokauer_parallel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SchirokauerParallel COMMAND test_schirokauer_parallel)
    set_tests_properties(SchirokauerParallel PROPERTIES LABELS "instant" TIMEOUT 60)

    # Schirokauer columns against exact references at the default exponent: the
    # linear-factor column against a Newton-lifted root, and the unsplit,
    # quadratic, and cubic paths against a companion-matrix reference. The
    # default exponent is exact up to valuation 38 and falls back from 39, and
    # k = 8 falls back from 7 on; columns without a fallback do not depend on
    # k.
    add_executable(test_schirokauer_precision
        tests/test_schirokauer_precision.cpp
    )
    target_link_libraries(test_schirokauer_precision PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SchirokauerPrecision COMMAND test_schirokauer_precision)
    set_tests_properties(SchirokauerPrecision PROPERTIES LABELS "instant" TIMEOUT 10)

    # Factor base CZ root-finding per-prime parallel dispatcher (GNFS_FB_ROOTS_THREADS)
    add_executable(test_fb_roots_parallel
        tests/test_fb_roots_parallel.cpp
    )
    target_link_libraries(test_fb_roots_parallel PRIVATE gnfs_core Threads::Threads)
    add_test(NAME FbRootsParallel COMMAND test_fb_roots_parallel)
    set_tests_properties(FbRootsParallel PROPERTIES LABELS "instant" TIMEOUT 60)

    # 跨模块集成测试
    add_executable(test_integration
        tests/test_integration.cpp
    )
    target_link_libraries(test_integration PRIVATE gnfs_core Threads::Threads)
    add_test(NAME Integration COMMAND test_integration)
    set_tests_properties(Integration PROPERTIES LABELS "fast" TIMEOUT 120)

    # 25-digit 性能测试
    add_executable(test_25digit
        tests/test_25digit.cpp
    )
    target_link_libraries(test_25digit PRIVATE gnfs_core Threads::Threads)
    add_test(NAME 25Digit COMMAND test_25digit)
    set_tests_properties(25Digit PROPERTIES DISABLED TRUE
        LABELS "heavy" TIMEOUT 600)

    # Work-stealing ThreadPool 测试
    add_executable(test_work_stealing
        tests/test_work_stealing.cpp
    )
    target_link_libraries(test_work_stealing PRIVATE gnfs_util Threads::Threads)
    add_test(NAME WorkStealing COMMAND test_work_stealing)
    set_tests_properties(WorkStealing PROPERTIES LABELS "instant" TIMEOUT 10)

    # Bucket sieve 单元测试
    add_executable(test_bucket_sieve
        tests/test_bucket_sieve.cpp
    )
    target_link_libraries(test_bucket_sieve PRIVATE gnfs_core Threads::Threads)
    add_test(NAME BucketSieve COMMAND test_bucket_sieve)
    set_tests_properties(BucketSieve PROPERTIES LABELS "fast" TIMEOUT 120)

    # Sieve tiny-prime SIMD / loop-fusion parity + micro-bench
    add_executable(test_sieve_tiny_simd
        tests/test_sieve_tiny_simd.cpp
    )
    target_link_libraries(test_sieve_tiny_simd PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SieveTinySIMD COMMAND test_sieve_tiny_simd)
    set_tests_properties(SieveTinySIMD PROPERTIES LABELS "instant" TIMEOUT 10)

    # Bucket prefetch ENV gate + bit-for-bit parity tests
    add_executable(test_bucket_prefetch
        tests/test_bucket_prefetch.cpp
    )
    target_link_libraries(test_bucket_prefetch PRIVATE gnfs_core Threads::Threads)
    add_test(NAME BucketPrefetch COMMAND test_bucket_prefetch)
    set_tests_properties(BucketPrefetch PROPERTIES LABELS "fast" TIMEOUT 120)

    # Sieve row-tile ENV gate (`GNFS_SIEVE_REGION_TILE_BITS`). Header-only
    # helper, so the test exercises the cached env parser and clamp
    # behaviour in isolation; no sieve fixture needed at this stage.
    add_executable(test_sieve_region_tile
        tests/test_sieve_region_tile.cpp
    )
    target_link_libraries(test_sieve_region_tile PRIVATE gnfs_core)
    add_test(NAME SieveRegionTile COMMAND test_sieve_region_tile)
    set_tests_properties(SieveRegionTile PROPERTIES LABELS "instant" TIMEOUT 60)

    # Sieve norm-precompute row-tile ENV gate (`GNFS_SIEVE_NORM_TILE_BITS`).
    # Header-only helper complementary to the region_tile gate above; this
    # one tiles the norm precomputation phase rather than the apply scan.
    # No sieve fixture needed - the test exercises the cached env parser
    # and clamp behaviour in isolation, matching the region_tile harness.
    add_executable(test_sieve_norm_tile
        tests/test_sieve_norm_tile.cpp
    )
    target_link_libraries(test_sieve_norm_tile PRIVATE gnfs_core)
    add_test(NAME SieveNormTile COMMAND test_sieve_norm_tile)
    set_tests_properties(SieveNormTile PROPERTIES LABELS "instant" TIMEOUT 60)

    # Mmap CSR Matrix 单元测试
    add_executable(test_mmap_csr
        tests/test_mmap_csr.cpp
    )
    target_link_libraries(test_mmap_csr PRIVATE gnfs_core Threads::Threads)
    add_test(NAME MmapCSR COMMAND test_mmap_csr)
    set_tests_properties(MmapCSR PROPERTIES LABELS "instant" TIMEOUT 10)

    # MatrixView concept compile-time + run-time conformance tests.
    # Locks in CSRMatrix / MmapCSRMatrix accessor parity so SpMV
    # templated kernels can stay devirtualised.
    add_executable(test_matrix_view_concept
        tests/test_matrix_view_concept.cpp
    )
    target_link_libraries(test_matrix_view_concept PRIVATE gnfs_core Threads::Threads)
    add_test(NAME MatrixViewConcept COMMAND test_matrix_view_concept)
    set_tests_properties(MatrixViewConcept PROPERTIES LABELS "instant" TIMEOUT 10)

    # save_sparse_as_mmap helper (Phase 5 dual-path entrypoint).
    # Verifies the helper is byte-identical to the explicit
    # SparseMatrix → CSRMatrix → save → MmapCSRMatrix sequence.
    add_executable(test_save_sparse_as_mmap
        tests/test_save_sparse_as_mmap.cpp
    )
    target_link_libraries(test_save_sparse_as_mmap PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SaveSparseAsMmap COMMAND test_save_sparse_as_mmap)
    set_tests_properties(SaveSparseAsMmap PROPERTIES LABELS "instant" TIMEOUT 10)

    # GNFS_LINALG_MMAP three-state policy parser.
    add_executable(test_linalg_mmap_policy
        tests/test_linalg_mmap_policy.cpp
    )
    target_link_libraries(test_linalg_mmap_policy PRIVATE gnfs_core)
    add_test(NAME LinalgMmapPolicy COMMAND test_linalg_mmap_policy)
    set_tests_properties(LinalgMmapPolicy PROPERTIES LABELS "instant" TIMEOUT 10)

    # GNFS_LINALG_SOLVER parser and dispatch, and both dependency solvers on
    # one small matrix with v^T * M = 0 checked for every returned vector.
    add_executable(test_linalg_solver_choice
        tests/test_linalg_solver_choice.cpp
    )
    target_link_libraries(test_linalg_solver_choice PRIVATE gnfs_core Threads::Threads)
    add_test(NAME LinalgSolverChoice COMMAND test_linalg_solver_choice)
    set_tests_properties(LinalgSolverChoice PROPERTIES LABELS "instant" TIMEOUT 60)

    # Metal SpMV (correctness) — runs on every platform. The test itself
    # short-circuits the "Metal unavailable" path on non-Apple/Linux CI,
    # so the binary stays green either way. Tagged "instant" so it joins
    # the smoke set.
    add_executable(test_metal_spmv
        tests/test_metal_spmv.cpp
    )
    target_link_libraries(test_metal_spmv PRIVATE gnfs_core Threads::Threads)
    add_test(NAME MetalSpMV COMMAND test_metal_spmv)
    set_tests_properties(MetalSpMV PROPERTIES LABELS "instant" TIMEOUT 30)

    # SIMD SpMV (correctness) — exercises the NEON / AVX2 inner kernels
    # added in feat(linalg) SIMD SpMV dispatch. The test compares the
    # SIMD helper output to the verbatim scalar kernel bit-for-bit on a
    # battery of matrices and edge cases. On hosts without NEON or AVX2
    # the SIMD helper transparently falls back to scalar, so the binary
    # stays green either way. Tagged "instant" so it joins the smoke set.
    add_executable(test_spmv_simd
        tests/test_spmv_simd.cpp
    )
    target_link_libraries(test_spmv_simd PRIVATE gnfs_core Threads::Threads)
    add_test(NAME LinalgSpmvSimd COMMAND test_spmv_simd)
    set_tests_properties(LinalgSpmvSimd PROPERTIES LABELS "instant" TIMEOUT 60)

    # Launch failure in the hand-written submit loops of Gaussian elimination
    # and SpMV transpose. The binary replaces operator new and fails allocations
    # of the calling thread; a parked MatrixView task shows whether transpose
    # returns before the tasks it already submitted have finished.
    add_executable(test_linalg_launch_failure
        tests/test_linalg_launch_failure.cpp
    )
    target_link_libraries(test_linalg_launch_failure PRIVATE gnfs_core Threads::Threads)
    add_test(NAME LinalgLaunchFailure COMMAND test_linalg_launch_failure)
    set_tests_properties(LinalgLaunchFailure PROPERTIES LABELS "instant" TIMEOUT 60)

    # Cache-blocked GF(2) matrix transpose helper (correctness).
    # Exercises the naive scalar reference path, the 64x64 tile-blocked
    # path, and the ENV-gated dispatcher across a battery of edge sizes
    # (empty, 1x1, 7x3, 63x127, 64x64, 128x64, 1000x1000, 500x800) plus
    # double-transpose round-trip identity. Header-only helper, no extra
    # link dependencies beyond the core library.
    add_executable(test_transpose_blocked
        tests/test_transpose_blocked.cpp
    )
    target_link_libraries(test_transpose_blocked PRIVATE gnfs_core)
    add_test(NAME LinalgTransposeBlocked COMMAND test_transpose_blocked)
    set_tests_properties(LinalgTransposeBlocked PROPERTIES LABELS "instant" TIMEOUT 60)

    # SIMD GF(2) word popcount batch helper (correctness).
    # Exercises the scalar reference, the NEON 2-lane / AVX2 4-lane batch
    # path, and the ENV-gated dispatcher across a battery of edge sizes
    # (empty, single word patterns, aligned/unaligned batches, 1M perf
    # probe). Header-only helper, no extra link dependencies beyond the
    # core library.
    add_executable(test_popcount_simd
        tests/test_popcount_simd.cpp
    )
    target_link_libraries(test_popcount_simd PRIVATE gnfs_core)
    add_test(NAME LinalgPopcountSimd COMMAND test_popcount_simd)
    set_tests_properties(LinalgPopcountSimd PROPERTIES LABELS "instant" TIMEOUT 60)

    # SIMD GF(2) batch "popcount(a & b)" helper (correctness).
    # AND-fused counterpart of test_popcount_simd: exercises the scalar
    # reference, the NEON 2-lane / AVX2 4-lane batch path, and the
    # ENV-gated dispatcher across a battery of edge sizes (empty,
    # single-word bit patterns, aligned/unaligned batches, 1M perf
    # probe). Useful for Block Lanczos / Block Wiedemann orthogonality
    # checks and GF(2) inner-product reductions. Header-only helper,
    # no extra link dependencies beyond the core library.
    add_executable(test_and_popcnt_simd
        tests/test_and_popcnt_simd.cpp
    )
    target_link_libraries(test_and_popcnt_simd PRIVATE gnfs_core)
    add_test(NAME AndPopcntSIMD COMMAND test_and_popcnt_simd)
    set_tests_properties(AndPopcntSIMD PROPERTIES LABELS "instant" TIMEOUT 60)

    # SIMD GF(2) batch row-word XOR helper (correctness).
    # Third SIMD primitive in the popcount / and-popcount family:
    # exercises the scalar reference (`dst[i] ^= src[i]` loop), the
    # NEON 2-lane (`veorq_u64`) / AVX2 4-lane (`_mm256_xor_si256`)
    # batch path, and the ENV-gated dispatcher across edge sizes
    # (empty, single-word patterns, aligned/unaligned batches, length
    # mismatch clamping, 1M perf probe). Useful for Block Lanczos /
    # Block Wiedemann row-block updates, Krylov vector recurrences,
    # and parity sweep hot sites. Header-only helper, no extra link
    # dependencies beyond the core library.
    add_executable(test_xor_words_simd
        tests/test_xor_words_simd.cpp
    )
    target_link_libraries(test_xor_words_simd PRIVATE gnfs_core)
    add_test(NAME RowXorSIMD COMMAND test_xor_words_simd)
    set_tests_properties(RowXorSIMD PROPERTIES LABELS "instant" TIMEOUT 60)

    # SIMD GF(2) batch word-AND helper (correctness, W13 T1).
    # Fourth SIMD primitive in the popcount / and-popcount / xor-words
    # family: exercises the scalar reference (`out[i] = a[i] & b[i]`),
    # the NEON 2-lane (`vandq_u64`) / AVX2 4-lane (`_mm256_and_si256`)
    # batch path, and the ENV-gated dispatcher across edge sizes
    # (empty, single-word patterns, aligned/unaligned batches, length
    # mismatch clamping, identity check via `a == b`, 1M perf probe).
    # Three-argument variant: AND of two `const uint64_t` spans into a
    # third mutable output span (cf. xor_words_simd.hpp's in-place
    # XOR and and_popcnt_simd.hpp's fused AND-then-popcount reduction).
    # Useful for Block Lanczos / Block Wiedemann mask applications,
    # GF(2) row intersection caches, and structured Gaussian elimination
    # active-column projections. Header-only helper, no extra link
    # dependencies beyond the core library.
    add_executable(test_and_words_simd
        tests/test_and_words_simd.cpp
    )
    target_link_libraries(test_and_words_simd PRIVATE gnfs_core)
    add_test(NAME AndWordsSIMD COMMAND test_and_words_simd)
    set_tests_properties(AndWordsSIMD PROPERTIES LABELS "instant" TIMEOUT 60)

    # SIMD GF(2) batch XOR-then-popcount helper (correctness, W14 T1).
    # Fifth SIMD primitive in the popcount / and-popcount / xor-words /
    # and-words family: exercises the scalar reference
    # (`__builtin_popcountll(a ^ b)`), the NEON 2-lane (`veorq_u64 +
    # vcntq_u8 + vaddv_u8`) / AVX2 4-lane (`_mm256_xor_si256 +
    # _mm256_popcnt_epi64` or `_mm_popcnt_u64` fallback) batch path,
    # and the ENV-gated dispatcher across edge sizes (empty,
    # single-word Hamming distance patterns, aligned/unaligned batches,
    # length mismatch clamping, a==b self-XOR zero identity, 1M perf
    # probe). Two reduction entry points: per-word `uint32_t` weights
    # and a `uint64_t` total Hamming distance. Counts differing bits
    # between two packed GF(2) word arrays (sibling of AND-popcount,
    # which counts shared bits). Useful for Block Lanczos / Block
    # Wiedemann dependency drift metrics, GF(2) basis vector distance
    # checks, and parity-difference reductions. Header-only helper, no
    # extra link dependencies beyond the core library.
    add_executable(test_xor_popcnt_simd
        tests/test_xor_popcnt_simd.cpp
    )
    target_link_libraries(test_xor_popcnt_simd PRIVATE gnfs_core)
    add_test(NAME XorPopcntSIMD COMMAND test_xor_popcnt_simd)
    set_tests_properties(XorPopcntSIMD PROPERTIES LABELS "instant" TIMEOUT 60)

    # GF(2) per-row popcount SIMD helper (W15 T1).
    # Per-row Hamming weight over a row-major packed GF(2) matrix laid
    # out as `row_count * row_words` contiguous uint64_t words. NEON
    # 2-word stride (ARM64) or AVX2 4-word stride (x86_64) per row with
    # scalar `__builtin_popcountll` tail. Sixth helper in the linalg
    # SIMD primitive family (joins W9 popcount / W10 and_popcnt / W11
    # xor_words / W13 T1 and_words / W14 T1 xor_popcnt). First family
    # member that respects a 2-D matrix layout rather than a flat span.
    # Useful for column-weight tallies, dependency vector parity,
    # sparsity profiling, and any caller that needs per-row weights as
    # a primitive. Header-only helper, no extra link dependencies
    # beyond the core library.
    add_executable(test_row_popcount_simd
        tests/test_row_popcount_simd.cpp
    )
    target_link_libraries(test_row_popcount_simd PRIVATE gnfs_core)
    add_test(NAME RowPopcountSIMD COMMAND test_row_popcount_simd)
    set_tests_properties(RowPopcountSIMD PROPERTIES LABELS "instant" TIMEOUT 60)

    # Linalg iteration progress telemetry helper (W12 T1).
    # ENV-gated, header-only logger that callers can opt-in wire into
    # Block Lanczos / Block Wiedemann SpMV loops to print iteration
    # progress (iter / total, elapsed wall, throughput rate, ETA) to
    # stderr. Default-off (GNFS_LINALG_PROGRESS_INTERVAL=0 / unset)
    # short-circuits all tick() / finish() calls to no-ops; no clock
    # samples, no string formatting, no stderr writes. Validates ENV
    # parsing matrix, disabled silence, enabled tick gating, finish()
    # DONE summary, multi-logger coexistence, total/iter clamping, rate
    # underflow handling, and move semantics. Header-only helper, no
    # extra link dependencies beyond the core library.
    add_executable(test_linalg_progress
        tests/test_linalg_progress.cpp
    )
    target_link_libraries(test_linalg_progress PRIVATE gnfs_core)
    add_test(NAME LinalgProgress COMMAND test_linalg_progress)
    set_tests_properties(LinalgProgress PROPERTIES LABELS "instant" TIMEOUT 60)

    # Out-of-core Relations 单元测试
    add_executable(test_ooc_relations
        tests/test_ooc_relations.cpp
    )
    target_link_libraries(test_ooc_relations PRIVATE gnfs_core Threads::Threads)
    add_test(NAME OOCRelations COMMAND test_ooc_relations)
    set_tests_properties(OOCRelations PROPERTIES LABELS "instant" TIMEOUT 10)

    # Block Wiedemann 单元测试
    add_executable(test_block_wiedemann
        tests/test_block_wiedemann.cpp
    )
    target_link_libraries(test_block_wiedemann PRIVATE gnfs_core Threads::Threads)
    add_test(NAME BlockWiedemann COMMAND test_block_wiedemann)
    set_tests_properties(BlockWiedemann PROPERTIES LABELS "fast" TIMEOUT 60)

    # 回归门禁测试 (10/15/20/25-digit full pipeline)
    add_executable(test_regression_gate
        tests/test_regression_gate.cpp
    )
    target_link_libraries(test_regression_gate PRIVATE gnfs_core Threads::Threads)
    add_test(NAME RegressionGate COMMAND test_regression_gate)
    set_tests_properties(RegressionGate PROPERTIES LABELS "gate" TIMEOUT 240)

    # Pure helpers behind the diagnostics of the ladder record. The ladder
    # CTests below are heavy and run only nightly, so this instant CTest is
    # what checks their classification on every pull request.
    add_executable(test_ladder_diagnostics
        tests/test_ladder_diagnostics.cpp
    )
    target_link_libraries(test_ladder_diagnostics PRIVATE gnfs_core Threads::Threads)
    add_test(NAME LadderDiagnostics COMMAND test_ladder_diagnostics)
    set_tests_properties(LadderDiagnostics PROPERTIES LABELS "instant" TIMEOUT 10)

    # Digit-banded evidence ladder. Each CTest forces one complete GNFS
    # factorization through Pipeline::run() above the 25-digit regression
    # level. The heavy and stress labels keep them out of pull-request CI.
    # The ladder label keeps them out of "ctest -R .*", which the unit and
    # full runner modes run; the Nightly workflow selects them by name.
    add_executable(test_gnfs_e2e_ladder
        tests/test_gnfs_e2e_ladder.cpp
    )
    target_link_libraries(test_gnfs_e2e_ladder PRIVATE gnfs_core Threads::Threads)
    add_test(NAME GNFS_E2E_Ladder30 COMMAND test_gnfs_e2e_ladder
        --digits 30 --route default
        --expect 448956057488011 427415244035077)
    add_test(NAME GNFS_E2E_Ladder35 COMMAND test_gnfs_e2e_ladder
        --digits 35 --route default
        --expect 508252685067849079 76762190200241549)
    add_test(NAME GNFS_E2E_Ladder40 COMMAND test_gnfs_e2e_ladder
        --digits 40 --route default
        --expect 82171657662667870721 77484034867236456113)
    add_test(NAME GNFS_E2E_50d COMMAND test_gnfs_e2e_ladder
        --digits 50 --route structured
        --expect 9428841820209577086544469 5036760558219709199288957)
    set_tests_properties(GNFS_E2E_Ladder30 GNFS_E2E_Ladder35 GNFS_E2E_Ladder40
        PROPERTIES LABELS "heavy;ladder" TIMEOUT 1800)
    set_tests_properties(GNFS_E2E_50d PROPERTIES LABELS "stress;ladder" TIMEOUT 14400)

    # Schirokauer end-to-end with non-monic polynomials (leading coefficient
    # congruent to 3 mod 4): the 27-bit pipeline on an unsplit and a split
    # (linear times quadratic) fixture, each required to find a factor of N.
    add_executable(test_schirokauer_non_monic_e2e
        tests/test_schirokauer_non_monic_e2e.cpp
    )
    target_link_libraries(test_schirokauer_non_monic_e2e PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SchirokauerNonMonicE2E COMMAND test_schirokauer_non_monic_e2e)
    set_tests_properties(SchirokauerNonMonicE2E PROPERTIES LABELS "slow" TIMEOUT 300)

    # Production Pipeline::run() on a 25-digit semiprime whose selected
    # polynomial has a linear factor modulo 2. The factors must be recovered
    # with zero Schirokauer precision fallbacks. The fast label is a documented
    # exception to the tier rules in docs/testing-ci-policy.md.
    add_executable(test_schirokauer_precision_e2e
        tests/test_schirokauer_precision_e2e.cpp
    )
    target_link_libraries(test_schirokauer_precision_e2e PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SchirokauerPrecisionE2E COMMAND test_schirokauer_precision_e2e)
    set_tests_properties(SchirokauerPrecisionE2E PROPERTIES LABELS "fast" TIMEOUT 180)

    # Non-monic matrix constraints end to end: one pair-parity column when the
    # leading coefficient is not a square, and no Schirokauer column when 2
    # divides it. The even 2x^2 + x + 1 fixture factors 407 and the odd
    # non-square 7x^3 fixture factors the 27-bit semiprime 100160063.
    add_executable(test_non_monic_matrix_constraints_e2e
        tests/test_non_monic_matrix_constraints_e2e.cpp
    )
    target_link_libraries(test_non_monic_matrix_constraints_e2e PRIVATE gnfs_core Threads::Threads)
    add_test(NAME NonMonicMatrixConstraintsE2E COMMAND test_non_monic_matrix_constraints_e2e)
    set_tests_properties(NonMonicMatrixConstraintsE2E PROPERTIES LABELS "slow" TIMEOUT 300)

    # API 层测试
    add_executable(test_api
        tests/test_api.cpp
    )
    target_link_libraries(test_api PRIVATE gnfs_core Threads::Threads)
    add_test(NAME API COMMAND test_api)
    set_tests_properties(API PROPERTIES LABELS "slow" TIMEOUT 300)

    # GUI/automation-safe JSON Lines event protocol
    add_executable(test_event_stream
        tests/test_event_stream.cpp
    )
    target_link_libraries(test_event_stream PRIVATE gnfs_core Threads::Threads)
    add_test(NAME EventStream COMMAND test_event_stream)
    set_tests_properties(EventStream PROPERTIES LABELS "instant" TIMEOUT 10)

    # Real-process contract test for the CLI JSON Lines protocol.
    add_executable(test_cli_event_stream
        tests/test_cli_event_stream.cpp
    )
    target_link_libraries(test_cli_event_stream PRIVATE gnfs_util Threads::Threads)
    add_dependencies(test_cli_event_stream gnfs)
    add_test(NAME CLIEventStream
        COMMAND test_cli_event_stream $<TARGET_FILE:gnfs>)
    set_tests_properties(CLIEventStream PROPERTIES LABELS "instant" TIMEOUT 60)
    add_test(NAME CLIReplConfig
        COMMAND ${CMAKE_COMMAND} "-DCLI=$<TARGET_FILE:gnfs>"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cli_repl_config.cmake)
    set_tests_properties(CLIReplConfig PROPERTIES LABELS "instant" TIMEOUT 20)

    # Method selection 测试
    add_executable(test_method_selection
        tests/test_method_selection.cpp
    )
    target_link_libraries(test_method_selection PRIVATE gnfs_core Threads::Threads)
    add_test(NAME MethodSelection COMMAND test_method_selection)
    set_tests_properties(MethodSelection PROPERTIES LABELS "instant" TIMEOUT 60)

    # i18n 测试
    add_executable(test_i18n
        tests/test_i18n.cpp
    )
    target_link_libraries(test_i18n PRIVATE gnfs_core Threads::Threads)
    add_test(NAME I18N COMMAND test_i18n)
    set_tests_properties(I18N PROPERTIES LABELS "instant" TIMEOUT 10)

    # Matrix-phase failure diagnostics: rejected solver dependencies and
    # square-root failure logs.
    add_executable(test_dependency_diagnostics
        tests/test_dependency_diagnostics.cpp
    )
    target_link_libraries(test_dependency_diagnostics PRIVATE gnfs_core Threads::Threads)
    add_test(NAME DependencyDiagnostics COMMAND test_dependency_diagnostics)
    set_tests_properties(DependencyDiagnostics PROPERTIES LABELS "instant" TIMEOUT 30)

    # SIQS (Self-Initializing Quadratic Sieve) 测试
    add_executable(test_siqs
        tests/test_siqs.cpp
    )
    target_link_libraries(test_siqs PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SIQS COMMAND test_siqs)
    set_tests_properties(SIQS PROPERTIES LABELS "fast" TIMEOUT 180)

    add_executable(test_siqs_budget_admission tests/test_siqs_budget_admission.cpp)
    target_link_libraries(test_siqs_budget_admission PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SiqsBudgetAdmission COMMAND test_siqs_budget_admission)
    set_tests_properties(SiqsBudgetAdmission PROPERTIES LABELS "fast" TIMEOUT 60)

    add_executable(test_siqs_multiplier_coordinator
        tests/test_siqs_multiplier_coordinator.cpp
    )
    target_link_libraries(test_siqs_multiplier_coordinator PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SiqsMultiplierCoordinator COMMAND test_siqs_multiplier_coordinator)
    set_tests_properties(SiqsMultiplierCoordinator PROPERTIES LABELS "fast" TIMEOUT 30)

    add_executable(test_siqs_2lp
        tests/test_siqs_2lp.cpp
    )
    target_link_libraries(test_siqs_2lp PRIVATE gnfs_core Threads::Threads)
    add_test(NAME Siqs2LP COMMAND test_siqs_2lp)
    set_tests_properties(Siqs2LP PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_live_sieve_capture
        tests/test_siqs_live_sieve_capture.cpp
    )
    target_link_libraries(test_siqs_live_sieve_capture PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SiqsLiveSieveCapture COMMAND test_siqs_live_sieve_capture)
    set_tests_properties(SiqsLiveSieveCapture PROPERTIES LABELS "instant" TIMEOUT 10)

    # Bounded live-sieve evidence probe. This Release-only bench/stress target
    # stays out of CTest and every routine test catalog. The executable checks
    # this configure-time contract together with NDEBUG at runtime.
    add_executable(test_siqs_live_sieve_probe
        tests/test_siqs_live_sieve_probe.cpp
    )
    target_compile_definitions(test_siqs_live_sieve_probe PRIVATE
        GNFS_SIQS_LIVE_SIEVE_PROBE_BUILD_TYPE="$<CONFIG>")
    target_link_libraries(test_siqs_live_sieve_probe PRIVATE gnfs_core Threads::Threads)

    # Fresh-process production factor probe for the opt-in shadow-proof
    # telemetry seam. This Release-only measurement target stays outside CTest
    # and every routine test catalog.
    add_executable(test_siqs_shadow_proof_observe_probe
        tests/test_siqs_shadow_proof_observe_probe.cpp
    )
    target_compile_definitions(test_siqs_shadow_proof_observe_probe PRIVATE
        GNFS_SIQS_SHADOW_PROOF_OBSERVE_PROBE_BUILD_TYPE="$<CONFIG>")
    target_link_libraries(test_siqs_shadow_proof_observe_probe PRIVATE
        gnfs_core Threads::Threads)

    # Single-sample sealed-holdout evidence probe. This Release-only production
    # target is excluded from default builds, CTest, and every runner catalog.
    add_executable(test_siqs_shadow_proof_rss_holdout_probe EXCLUDE_FROM_ALL
        tests/test_siqs_shadow_proof_rss_holdout_probe.cpp
    )
    target_include_directories(test_siqs_shadow_proof_rss_holdout_probe PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/siqs
    )
    target_compile_definitions(test_siqs_shadow_proof_rss_holdout_probe PRIVATE
        GNFS_SIQS_SHADOW_PROOF_RSS_HOLDOUT_PROBE_BUILD_TYPE="$<CONFIG>")
    target_link_libraries(test_siqs_shadow_proof_rss_holdout_probe PRIVATE
        gnfs_core Threads::Threads)

    # Fixed 50-digit multi-A cycle-density profile. This Release-only manual
    # evidence target deliberately stays outside CTest and routine catalogs.
    add_executable(test_siqs_multi_a_cycle_profile
        tests/test_siqs_multi_a_cycle_profile.cpp
    )
    target_compile_definitions(test_siqs_multi_a_cycle_profile PRIVATE
        GNFS_SIQS_MULTI_A_PROFILE_BUILD_TYPE="$<CONFIG>")
    target_link_libraries(test_siqs_multi_a_cycle_profile PRIVATE gnfs_core Threads::Threads)

    # The same source is compiled under a closed V3 schema for the bounded
    # 256-A Release-only scale gate. It remains outside CTest and routine tiers.
    add_executable(test_siqs_256a_scale_profile
        tests/test_siqs_multi_a_cycle_profile.cpp
    )
    target_compile_definitions(test_siqs_256a_scale_profile PRIVATE
        GNFS_SIQS_MULTI_A_PROFILE_BUILD_TYPE="$<CONFIG>"
        GNFS_SIQS_MULTI_A_PROFILE_SCHEMA=3)
    target_link_libraries(test_siqs_256a_scale_profile PRIVATE gnfs_core Threads::Threads)

    # Closed V4 proof-shadow path over the same frozen 256-A gate. This
    # Release-only manual target runs the bounded dense solver and proof-gated
    # factor extraction without enabling the production 2LP path.
    add_executable(test_siqs_256a_proof_shadow
        tests/test_siqs_multi_a_cycle_profile.cpp
    )
    target_compile_definitions(test_siqs_256a_proof_shadow PRIVATE
        GNFS_SIQS_MULTI_A_PROFILE_BUILD_TYPE="$<CONFIG>"
        GNFS_SIQS_MULTI_A_PROFILE_SCHEMA=4)
    target_link_libraries(test_siqs_256a_proof_shadow PRIVATE gnfs_core Threads::Threads)

    add_executable(test_siqs_2lp_graph
        tests/test_siqs_2lp_graph.cpp
    )
    target_link_libraries(test_siqs_2lp_graph PRIVATE gnfs_core Threads::Threads)
    add_test(NAME Siqs2LPGraph COMMAND test_siqs_2lp_graph)
    set_tests_properties(Siqs2LPGraph PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_2lp_materializer
        tests/test_siqs_2lp_materializer.cpp
    )
    target_link_libraries(test_siqs_2lp_materializer PRIVATE gnfs_core Threads::Threads)
    add_test(NAME Siqs2LPMaterializer COMMAND test_siqs_2lp_materializer)
    set_tests_properties(Siqs2LPMaterializer PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_2lp_adapter
        tests/test_siqs_2lp_adapter.cpp
    )
    target_link_libraries(test_siqs_2lp_adapter PRIVATE gnfs_core Threads::Threads)
    add_test(NAME Siqs2LPAdapter COMMAND test_siqs_2lp_adapter)
    set_tests_properties(Siqs2LPAdapter PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_2lp_congruence
        tests/test_siqs_2lp_congruence.cpp
    )
    target_link_libraries(test_siqs_2lp_congruence PRIVATE gnfs_core Threads::Threads)
    add_test(NAME Siqs2LPCongruence COMMAND test_siqs_2lp_congruence)
    set_tests_properties(Siqs2LPCongruence PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_post_merge_row
        tests/test_siqs_post_merge_row.cpp
    )
    target_link_libraries(test_siqs_post_merge_row PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SiqsPostMergeRow COMMAND test_siqs_post_merge_row)
    set_tests_properties(SiqsPostMergeRow PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_post_merge_row_wire
        tests/test_siqs_post_merge_row_wire.cpp
    )
    target_link_libraries(test_siqs_post_merge_row_wire PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SiqsPostMergeRowWire COMMAND test_siqs_post_merge_row_wire)
    set_tests_properties(SiqsPostMergeRowWire PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_assembly
        tests/test_siqs_shadow_assembly.cpp
    )
    target_link_libraries(test_siqs_shadow_assembly PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SiqsShadowAssembly COMMAND test_siqs_shadow_assembly)
    set_tests_properties(SiqsShadowAssembly PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_linear_algebra
        tests/test_siqs_shadow_linear_algebra.cpp
    )
    target_link_libraries(test_siqs_shadow_linear_algebra PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SiqsShadowLinearAlgebra COMMAND test_siqs_shadow_linear_algebra)
    set_tests_properties(SiqsShadowLinearAlgebra PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_sparse_backend
        tests/test_siqs_shadow_sparse_backend.cpp
    )
    target_link_libraries(test_siqs_shadow_sparse_backend PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SiqsShadowSparseBackend COMMAND test_siqs_shadow_sparse_backend)
    set_tests_properties(SiqsShadowSparseBackend PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_runner
        tests/test_siqs_shadow_proof_runner.cpp
    )
    target_link_libraries(test_siqs_shadow_proof_runner PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SiqsShadowProofRunner COMMAND test_siqs_shadow_proof_runner)
    set_tests_properties(SiqsShadowProofRunner PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_observe
        tests/test_siqs_shadow_proof_observe.cpp
    )
    target_link_libraries(test_siqs_shadow_proof_observe PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SiqsShadowProofObserve COMMAND test_siqs_shadow_proof_observe)
    set_tests_properties(SiqsShadowProofObserve PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_observe_record_codec
        tests/test_siqs_shadow_proof_observe_record_codec.cpp
    )
    target_link_libraries(test_siqs_shadow_proof_observe_record_codec PRIVATE
        gnfs_core Threads::Threads)
    add_test(NAME SiqsShadowProofObserveRecordCodec
        COMMAND test_siqs_shadow_proof_observe_record_codec)
    set_tests_properties(SiqsShadowProofObserveRecordCodec
        PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_runtime_facts
        tests/test_siqs_runtime_facts.cpp
    )
    target_link_libraries(test_siqs_runtime_facts PRIVATE gnfs_core)
    add_test(NAME SiqsRuntimeFacts COMMAND test_siqs_runtime_facts)
    set_tests_properties(SiqsRuntimeFacts PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_rss_probe_execution_identity
        tests/test_siqs_shadow_proof_rss_probe_execution_identity.cpp
    )
    target_include_directories(test_siqs_shadow_proof_rss_probe_execution_identity PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/siqs
    )
    target_link_libraries(test_siqs_shadow_proof_rss_probe_execution_identity PRIVATE gnfs_util)
    add_test(NAME SiqsShadowProofRssProbeExecutionIdentity
        COMMAND test_siqs_shadow_proof_rss_probe_execution_identity)
    set_tests_properties(SiqsShadowProofRssProbeExecutionIdentity
        PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_observe_rss_holdouts
        tests/test_siqs_shadow_observe_rss_holdouts.cpp
    )
    target_include_directories(test_siqs_shadow_observe_rss_holdouts PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/siqs
    )
    target_link_libraries(test_siqs_shadow_observe_rss_holdouts PRIVATE gnfs_core)
    add_test(NAME SiqsShadowObserveRssHoldouts COMMAND test_siqs_shadow_observe_rss_holdouts)
    set_tests_properties(SiqsShadowObserveRssHoldouts PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_rss_gate
        tests/test_siqs_shadow_proof_rss_gate.cpp
    )
    target_include_directories(test_siqs_shadow_proof_rss_gate PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/siqs
    )
    target_link_libraries(test_siqs_shadow_proof_rss_gate PRIVATE gnfs_core)
    add_test(NAME SiqsShadowProofRssGate COMMAND test_siqs_shadow_proof_rss_gate)
    set_tests_properties(SiqsShadowProofRssGate PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_rss_terminal_gate_record
        tests/test_siqs_shadow_proof_rss_terminal_gate_record.cpp
    )
    target_include_directories(test_siqs_shadow_proof_rss_terminal_gate_record PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/siqs
    )
    target_link_libraries(test_siqs_shadow_proof_rss_terminal_gate_record PRIVATE gnfs_core)
    add_test(NAME SiqsShadowProofRssTerminalGateRecord
        COMMAND test_siqs_shadow_proof_rss_terminal_gate_record)
    set_tests_properties(SiqsShadowProofRssTerminalGateRecord
        PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_rss_policy_record
        tests/test_siqs_shadow_proof_rss_policy_record.cpp
    )
    target_link_libraries(test_siqs_shadow_proof_rss_policy_record PRIVATE gnfs_core)
    add_test(NAME SiqsShadowProofRssPolicyRecord COMMAND test_siqs_shadow_proof_rss_policy_record)
    set_tests_properties(SiqsShadowProofRssPolicyRecord PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_rss_campaign
        tests/test_siqs_shadow_proof_rss_campaign.cpp
    )
    target_link_libraries(test_siqs_shadow_proof_rss_campaign PRIVATE gnfs_core)
    add_test(NAME SiqsShadowProofRssCampaign COMMAND test_siqs_shadow_proof_rss_campaign)
    set_tests_properties(SiqsShadowProofRssCampaign PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_rss_campaign_journal
        tests/test_siqs_shadow_proof_rss_campaign_journal.cpp
    )
    target_link_libraries(test_siqs_shadow_proof_rss_campaign_journal PRIVATE gnfs_core)
    add_test(NAME SiqsShadowProofRssCampaignJournal
        COMMAND test_siqs_shadow_proof_rss_campaign_journal)
    set_tests_properties(SiqsShadowProofRssCampaignJournal
        PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_rss_campaign_journal_codec
        tests/test_siqs_shadow_proof_rss_campaign_journal_codec.cpp
    )
    target_link_libraries(test_siqs_shadow_proof_rss_campaign_journal_codec PRIVATE gnfs_core)
    add_test(NAME SiqsShadowProofRssCampaignJournalCodec
        COMMAND test_siqs_shadow_proof_rss_campaign_journal_codec)
    set_tests_properties(SiqsShadowProofRssCampaignJournalCodec
        PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_rss_campaign_journal_layout
        tests/test_siqs_shadow_proof_rss_campaign_journal_layout.cpp
    )
    target_link_libraries(test_siqs_shadow_proof_rss_campaign_journal_layout PRIVATE gnfs_core)
    add_test(NAME SiqsShadowProofRssCampaignJournalLayout
        COMMAND test_siqs_shadow_proof_rss_campaign_journal_layout)
    set_tests_properties(SiqsShadowProofRssCampaignJournalLayout
        PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_rss_campaign_artifact_layout
        tests/test_siqs_shadow_proof_rss_campaign_artifact_layout.cpp
    )
    target_link_libraries(test_siqs_shadow_proof_rss_campaign_artifact_layout PRIVATE gnfs_core)
    add_test(NAME SiqsShadowProofRssCampaignArtifactLayout
        COMMAND test_siqs_shadow_proof_rss_campaign_artifact_layout)
    set_tests_properties(SiqsShadowProofRssCampaignArtifactLayout
        PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_rss_campaign_journal_store
        tests/test_siqs_shadow_proof_rss_campaign_journal_store.cpp
        tests/support/siqs_shadow_proof_rss_campaign_reconciliation_test_peer.cpp
        tests/support/siqs_shadow_proof_rss_terminal_gate_test_peer.cpp
    )
    target_include_directories(test_siqs_shadow_proof_rss_campaign_journal_store PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/siqs
        ${CMAKE_CURRENT_SOURCE_DIR}/src/util
    )
    target_link_libraries(test_siqs_shadow_proof_rss_campaign_journal_store PRIVATE
        gnfs_core
    )
    add_dependencies(test_siqs_shadow_proof_rss_campaign_journal_store
        siqs_rss_campaign_synthetic_success
        siqs_rss_campaign_synthetic_nonzero
        siqs_rss_campaign_synthetic_malformed
        siqs_rss_campaign_synthetic_overflow
        siqs_rss_campaign_synthetic_hang
    )
    add_test(NAME SiqsShadowProofRssCampaignJournalStore
        COMMAND test_siqs_shadow_proof_rss_campaign_journal_store
            $<TARGET_FILE:siqs_rss_campaign_synthetic_success>
            $<TARGET_FILE:siqs_rss_campaign_synthetic_nonzero>
            $<TARGET_FILE:siqs_rss_campaign_synthetic_malformed>
            $<TARGET_FILE:siqs_rss_campaign_synthetic_overflow>
            $<TARGET_FILE:siqs_rss_campaign_synthetic_hang>
    )
    if(WIN32)
        set_tests_properties(SiqsShadowProofRssCampaignJournalStore
            PROPERTIES LABELS "instant" TIMEOUT 20)
    else()
        set_tests_properties(SiqsShadowProofRssCampaignJournalStore
            PROPERTIES LABELS "fast" TIMEOUT 240)
    endif()
    set_tests_properties(SiqsShadowProofRssCampaignJournalStore
        PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

    add_executable(test_siqs_shadow_proof_rss_campaign_entry
        tests/test_siqs_shadow_proof_rss_campaign_entry.cpp
    )
    target_include_directories(test_siqs_shadow_proof_rss_campaign_entry PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/siqs
    )
    target_link_libraries(test_siqs_shadow_proof_rss_campaign_entry PRIVATE
        gnfs_core
    )
    add_test(NAME SiqsShadowProofRssCampaignEntry
        COMMAND test_siqs_shadow_proof_rss_campaign_entry)
    set_tests_properties(SiqsShadowProofRssCampaignEntry
        PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_rss_holdout_probe_contract
        tests/test_siqs_shadow_proof_rss_holdout_probe_contract.cpp
    )
    target_include_directories(test_siqs_shadow_proof_rss_holdout_probe_contract PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/siqs
    )
    target_link_libraries(test_siqs_shadow_proof_rss_holdout_probe_contract PRIVATE gnfs_core)
    add_test(NAME SiqsShadowProofRssHoldoutProbeContract
        COMMAND test_siqs_shadow_proof_rss_holdout_probe_contract)
    set_tests_properties(SiqsShadowProofRssHoldoutProbeContract
        PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_rss_holdout_probe_record_codec
        tests/test_siqs_shadow_proof_rss_holdout_probe_record_codec.cpp
    )
    target_include_directories(test_siqs_shadow_proof_rss_holdout_probe_record_codec PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/siqs
    )
    target_link_libraries(test_siqs_shadow_proof_rss_holdout_probe_record_codec PRIVATE gnfs_core)
    add_test(NAME SiqsShadowProofRssHoldoutProbeRecordCodec
        COMMAND test_siqs_shadow_proof_rss_holdout_probe_record_codec)
    set_tests_properties(SiqsShadowProofRssHoldoutProbeRecordCodec
        PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_rss_holdout_stream_join
        tests/test_siqs_shadow_proof_rss_holdout_stream_join.cpp
    )
    target_include_directories(test_siqs_shadow_proof_rss_holdout_stream_join PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/siqs
    )
    target_link_libraries(test_siqs_shadow_proof_rss_holdout_stream_join PRIVATE
        gnfs_core Threads::Threads)
    add_test(NAME SiqsShadowProofRssHoldoutStreamJoin
        COMMAND test_siqs_shadow_proof_rss_holdout_stream_join)
    set_tests_properties(SiqsShadowProofRssHoldoutStreamJoin
        PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_proof_prefer
        tests/test_siqs_shadow_proof_prefer.cpp
    )
    target_link_libraries(test_siqs_shadow_proof_prefer PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SiqsShadowProofPrefer COMMAND test_siqs_shadow_proof_prefer)
    set_tests_properties(SiqsShadowProofPrefer PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_prefer_route
        tests/test_siqs_shadow_prefer_route.cpp
    )
    target_link_libraries(test_siqs_shadow_prefer_route PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SiqsShadowPreferRoute COMMAND test_siqs_shadow_prefer_route)
    set_tests_properties(SiqsShadowPreferRoute PROPERTIES LABELS "instant" TIMEOUT 10)

    add_executable(test_siqs_shadow_cross_size
        tests/test_siqs_shadow_cross_size.cpp
    )
    target_link_libraries(test_siqs_shadow_cross_size PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SiqsShadowCrossSize COMMAND test_siqs_shadow_cross_size)
    set_tests_properties(SiqsShadowCrossSize PROPERTIES LABELS "fast" TIMEOUT 60)

    # Fixed synthetic shadow-matrix corpus. Timings are manual comparison
    # evidence, so this Release-only target stays out of routine CTest lanes.
    add_executable(test_siqs_shadow_matrix_bench
        tests/test_siqs_shadow_matrix_bench.cpp
    )
    target_compile_definitions(test_siqs_shadow_matrix_bench PRIVATE
        GNFS_SIQS_SHADOW_BENCH_BUILD_TYPE="$<CONFIG>")
    target_link_libraries(test_siqs_shadow_matrix_bench PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SiqsShadowMatrixBench
        COMMAND test_siqs_shadow_matrix_bench solve --workers 1 --warmups 0 --reps 1)
    set_tests_properties(SiqsShadowMatrixBench PROPERTIES DISABLED TRUE
        LABELS "bench" TIMEOUT 600)

    # SIQS 端到端：100-bit + 180-bit 实测分解
    add_executable(test_siqs_e2e
        tests/test_siqs_e2e.cpp
    )
    target_link_libraries(test_siqs_e2e PRIVATE gnfs_core Threads::Threads)
    add_test(NAME SiqsE2E COMMAND test_siqs_e2e)
    set_tests_properties(SiqsE2E PROPERTIES LABELS "slow" TIMEOUT 700)

    # GNFS 流水线基准测试 (20-35 digit)
    add_executable(test_gnfs_bench
        tests/test_gnfs_bench.cpp
    )
    target_link_libraries(test_gnfs_bench PRIVATE gnfs_core Threads::Threads)
    # 不加入 ctest — 手动运行: ./test_gnfs_bench

    # 性能目标基准测试 (10-70 digit)
    add_executable(test_perf_targets
        tests/test_perf_targets.cpp
    )
    target_link_libraries(test_perf_targets PRIVATE gnfs_core Threads::Threads)
    # 不加入 ctest — 手动运行: ./test_perf_targets

    # ECM 快速诊断测试
    add_executable(test_ecm_quick
        tests/test_ecm_quick.cpp
    )
    target_link_libraries(test_ecm_quick PRIVATE gnfs_core Threads::Threads)

    # 压力测试 (50/80/100-digit)
    add_executable(test_stress
        tests/test_stress.cpp
    )
    target_link_libraries(test_stress PRIVATE gnfs_core Threads::Threads)
    add_test(NAME Stress COMMAND test_stress 1 1)
    set_tests_properties(Stress PROPERTIES DISABLED TRUE
        LABELS "stress" TIMEOUT 43200)

    # ────────────────────────────────────────────────────────────
    # Instrumentation / platform-aware test timeout scaling. Sanitizers and
    # coverage builds instrument hot integer paths heavily, and hosted MSVC
    # runners are slower on several polynomial-selection tests.
    # set_tests_properties TIMEOUT 是 hard limit (优先于 ctest --timeout), 因此
    # CI 下必须放大 TIMEOUT 否则 instant/fast 测试会被 spurious 超时.
    # ────────────────────────────────────────────────────────────
    set(_GNFS_TEST_TIMEOUT_MULT 1)
    if(GNFS_ENABLE_ASAN OR GNFS_ENABLE_TSAN OR GNFS_ENABLE_UBSAN OR
       CMAKE_CXX_FLAGS MATCHES "fsanitize=(address|thread|memory|undefined|leak)")
        set(_GNFS_TEST_TIMEOUT_MULT 10)
        message(STATUS "Sanitizer detected — multiplying test TIMEOUTs by ${_GNFS_TEST_TIMEOUT_MULT}")
    elseif(CMAKE_CXX_FLAGS MATCHES "(^|[ ;])-(-coverage|fprofile-arcs|ftest-coverage)" OR
           CMAKE_EXE_LINKER_FLAGS MATCHES "(^|[ ;])-(-coverage|fprofile-arcs|ftest-coverage)")
        set(_GNFS_TEST_TIMEOUT_MULT 10)
        message(STATUS "Coverage instrumentation detected — multiplying test TIMEOUTs by ${_GNFS_TEST_TIMEOUT_MULT}")
    endif()
    if(MSVC AND _GNFS_TEST_TIMEOUT_MULT LESS 3)
        set(_GNFS_TEST_TIMEOUT_MULT 3)
        message(STATUS "MSVC runner detected — multiplying test TIMEOUTs by ${_GNFS_TEST_TIMEOUT_MULT}")
    endif()
    if(_GNFS_TEST_TIMEOUT_MULT GREATER 1)
        get_property(_all_tests DIRECTORY PROPERTY TESTS)
        foreach(_tn ${_all_tests})
            get_test_property(${_tn} TIMEOUT _curr_to)
            if(_curr_to AND NOT _curr_to STREQUAL "NOTFOUND")
                math(EXPR _new_to "${_curr_to} * ${_GNFS_TEST_TIMEOUT_MULT}")
                set_tests_properties(${_tn} PROPERTIES TIMEOUT ${_new_to})
            endif()
        endforeach()
    endif()

    # One build target lets Make share dependencies across all selected tests.
    set(_gate_catalog_dir "${CMAKE_CURRENT_SOURCE_DIR}/scripts/test-catalog")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${_gate_catalog_dir}/smoke.txt" "${_gate_catalog_dir}/windows-unavailable.txt")
    file(STRINGS "${_gate_catalog_dir}/smoke.txt" _gate_tests)
    if(WIN32)
        file(STRINGS "${_gate_catalog_dir}/windows-unavailable.txt" _gate_exclusions)
        list(REMOVE_ITEM _gate_tests ${_gate_exclusions})
    endif()
    add_custom_target(gnfs_local_gate_quick)
    add_dependencies(gnfs_local_gate_quick gnfs_test_process_supervisor ${_gate_tests})
    add_custom_target(gnfs_local_gate)
    add_dependencies(gnfs_local_gate gnfs_local_gate_quick test_regression_gate)

    function(gnfs_add_local_module_targets catalog)
        # The runner uses the same module|tests|downstream-modules catalog to
        # select what to run. Aggregate targets share compilation work under Make.
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${catalog}")
        file(STRINGS "${catalog}" _modules)
        foreach(_row IN LISTS _modules)
            string(REPLACE "|" ";" _fields "${_row}")
            list(LENGTH _fields _field_count)
            if(NOT _field_count EQUAL 3)
                message(FATAL_ERROR "Invalid module catalog entry: ${_row}")
            endif()
            list(GET _fields 0 _module)
            list(GET _fields 1 _tests)
            list(GET _fields 2 _downstream)
            separate_arguments(_tests UNIX_COMMAND "${_tests}")
            if(WIN32)
                list(REMOVE_ITEM _tests ${ARGN})
            endif()
            add_custom_target(gnfs_local_module_${_module})
            add_dependencies(gnfs_local_module_${_module} gnfs_test_process_supervisor ${_tests})
            add_custom_target(gnfs_local_deep_${_module})
            separate_arguments(_downstream UNIX_COMMAND "${_downstream}")
            foreach(_dependency IN ITEMS ${_module} ${_downstream})
                add_dependencies(gnfs_local_deep_${_module} gnfs_local_module_${_dependency})
            endforeach()
        endforeach()
        add_dependencies(gnfs_local_module_api gnfs) # CLI companion binary
    endfunction()
    gnfs_add_local_module_targets("${_gate_catalog_dir}/modules.txt" ${_gate_exclusions})

    # LTO policy of the test executables, applied after every test target
    # exists so that new tests inherit the default without an edit here. See
    # "Link-Time Optimization (LTO)".
    #
    # A test that leaves LTO links gnfs_util and gnfs_core without the LTO
    # option, so it needs the native code of both libraries.
    #
    # GCC and Apple Clang compile both libraries as fat LTO objects in a build
    # with tests. A fat object carries the native code next to the
    # intermediate representation, so one object file serves the LTO links
    # and the native links. This is the only compile option that the two
    # libraries gain over the directory options they had, and a build with
    # GNFS_BUILD_TESTS off does not get it, because nothing links their
    # objects natively there.
    #
    # MSVC needs no option. The static libraries consist of plain object
    # files there, so a test that leaves LTO links their native code.
    # gnfs_lto_objects holds the /GL code for the gnfs executable. A test
    # executable links it only in a build where every test executable takes
    # part in LTO. An earlier version of this policy kept /GL in the
    # libraries and linked the other tests with /LTCG:OFF. That was slower
    # than /LTCG: the MSVC linker processes /GL objects slowly in a link that
    # does not run /LTCG. A CI build with /LTCG:OFF linked 12 to 16 test
    # executables per 10 minutes, against 268 in 31 minutes with /LTCG, and
    # the Windows job hit its timeout. cl.exe is not probed because it needs
    # the Visual Studio environment that execute_process() cannot provide.
    #
    # The capability is probed at configure time because the linker takes part
    # in it: compile one function with the LTO and fat options, then link its
    # object with a plain object and without any LTO option. Both steps must
    # succeed. A failed probe, for example under a cross toolchain, falls back
    # to LTO for every test executable, which is the behavior before LTO became
    # a per-target property.
    #
    # GNFS_TESTS_LINK_NATIVE is TRUE when a test that leaves LTO can link the
    # core libraries without the LTO option.
    set(GNFS_TESTS_LINK_NATIVE FALSE)
    set(_gnfs_fat_lto_flag "")
    if(NOT _gnfs_lto_compile_flag)
        # No LTO in this configuration, so no fat LTO objects either.
    elseif(GNFS_ENABLE_PGO_GEN OR GNFS_ENABLE_PGO_USE)
        # PGO trains with test executables, and scripts/pgo-train.sh documents
        # them as LTO builds. PGO builds therefore keep LTO on every test
        # executable and need no fat LTO objects.
    elseif(MSVC)
        # The static libraries are plain objects on MSVC; see above.
        set(GNFS_TESTS_LINK_NATIVE TRUE)
    else()
        set(_gnfs_probe_dir "${CMAKE_BINARY_DIR}/gnfs-lto-probe")
        set(_gnfs_probe_obj "${_gnfs_probe_dir}/probe${CMAKE_CXX_OUTPUT_EXTENSION}")
        set(_gnfs_probe_exe "${_gnfs_probe_dir}/probe${CMAKE_EXECUTABLE_SUFFIX}")
        file(MAKE_DIRECTORY "${_gnfs_probe_dir}")
        file(WRITE "${_gnfs_probe_dir}/probe.cpp"
            "int gnfs_lto_probe();\n"
            "int gnfs_lto_probe() { return 7; }\n")
        file(WRITE "${_gnfs_probe_dir}/main.cpp"
            "int gnfs_lto_probe();\n"
            "int main() { return gnfs_lto_probe(); }\n")
        # Remove the artifacts of an earlier configure so that a failed step
        # cannot pass on a stale file.
        file(REMOVE "${_gnfs_probe_obj}" "${_gnfs_probe_exe}")
        execute_process(
            COMMAND "${CMAKE_CXX_COMPILER}" ${CMAKE_CXX_COMPILER_ARG1}
                ${_gnfs_lto_compile_flag} -ffat-lto-objects
                -c "${_gnfs_probe_dir}/probe.cpp" -o "${_gnfs_probe_obj}"
            RESULT_VARIABLE _gnfs_probe_compile_result
            OUTPUT_QUIET
            ERROR_VARIABLE _gnfs_probe_compile_output
            TIMEOUT 60)
        execute_process(
            COMMAND "${CMAKE_CXX_COMPILER}" ${CMAKE_CXX_COMPILER_ARG1}
                "${_gnfs_probe_dir}/main.cpp" "${_gnfs_probe_obj}"
                -o "${_gnfs_probe_exe}"
            RESULT_VARIABLE _gnfs_probe_link_result
            OUTPUT_QUIET
            ERROR_VARIABLE _gnfs_probe_link_output
            TIMEOUT 60)
        if(_gnfs_probe_compile_result STREQUAL "0"
            AND _gnfs_probe_link_result STREQUAL "0"
            AND EXISTS "${_gnfs_probe_exe}")
            set(GNFS_TESTS_LINK_NATIVE TRUE)
            set(_gnfs_fat_lto_flag -ffat-lto-objects)
        else()
            if(NOT (_gnfs_probe_compile_result STREQUAL "0"))
                message(STATUS "GNFS fat LTO probe: the compile step failed with "
                    "result ${_gnfs_probe_compile_result}\n${_gnfs_probe_compile_output}")
            else()
                message(STATUS "GNFS fat LTO probe: the link step failed with "
                    "result ${_gnfs_probe_link_result}\n${_gnfs_probe_link_output}")
            endif()
        endif()
    endif()
    if(_gnfs_fat_lto_flag)
        # Both names are literal: the distributed-sieve policy checker accepts
        # only listed CMake commands that name gnfs_core.
        target_compile_options(gnfs_util PRIVATE ${_gnfs_fat_lto_flag})
        target_compile_options(gnfs_core PRIVATE ${_gnfs_fat_lto_flag})
    endif()
    if(_gnfs_lto_compile_flag)
        if(NOT GNFS_TESTS_LINK_NATIVE)
            message(STATUS "GNFS LTO: tests participate in LTO (fat LTO objects unavailable)")
        elseif(MSVC)
            message(STATUS "GNFS LTO: tests link native objects (plain libraries); "
                "only the gnfs executable is optimized at link time")
        else()
            message(STATUS "GNFS LTO: tests link native objects (fat LTO objects)")
        endif()
    endif()

    # Test executables must take part in LTO when the tests cannot link the
    # native code of the core libraries: PGO builds and toolchains that failed
    # the probe.
    if(NOT GNFS_TESTS_LINK_NATIVE OR GNFS_ENABLE_PGO_GEN OR GNFS_ENABLE_PGO_USE)
        set(_gnfs_tests_use_lto TRUE)
    else()
        set(_gnfs_tests_use_lto FALSE)
    endif()

    # GNFS_LTO_TEST_TARGETS lists the tests that still take part in LTO: the
    # end-to-end tests, so that each CI round links and runs the product
    # configuration, and the benchmarks and stress runs, so that their Release
    # records stay comparable with the earlier records, which came from
    # LTO-linked binaries. An end-to-end test exists to run the pipeline from
    # the sieve to the square root on a real composite. A benchmark exists to
    # report timings that a later run compares. A test of either kind belongs
    # here whatever its name says; test_25digit is the performance test of the
    # perf mode in scripts/test.sh. A test that stops after one or two phases,
    # such as the checkpoint resume test, a test that only prints
    # informational timings, and a test that calls the API for another purpose
    # stay out. An unknown name is an error: a renamed test must not drop out
    # of LTO silently. With MSVC the list changes no link, because no test
    # executable takes part in LTO there; the name check below still runs.
    set(GNFS_LTO_TEST_TARGETS
        test_gnfs_e2e
        test_gnfs_e2e_ladder
        test_regression_gate
        test_factor_with_kleinjung
        test_api
        test_kleinjung_large
        test_siqs_e2e
        test_schirokauer_non_monic_e2e
        test_non_monic_matrix_constraints_e2e
        test_structured_filter_pipeline_120bit
        test_structured_ooc_50d_probe
        test_25digit
        test_trial_wheel_bench
        test_batch_ecm_bench
        test_cofactor_batch_bench
        test_ecm_brent_suyama_bench
        test_bai_brent_benchmark
        test_gnfs_bench
        test_perf_targets
        test_gnfs_progressive
        test_squfof_bench
        test_structured_ooc_scale
        test_candidate_batch_50d_sweep
        test_siqs_shadow_matrix_bench
        test_stress
    )
    foreach(_target IN LISTS GNFS_LTO_TEST_TARGETS)
        if(NOT TARGET ${_target})
            message(FATAL_ERROR
                "GNFS_LTO_TEST_TARGETS names the unknown target ${_target}. "
                "Keep the list in step with the test targets.")
        endif()
    endforeach()

    get_property(_gnfs_test_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    list(REMOVE_ITEM _gnfs_test_targets ${_targets_before_tests})
    set(_gnfs_test_executables "")
    foreach(_target IN LISTS _gnfs_test_targets)
        get_target_property(_type ${_target} TYPE)
        if(_type STREQUAL "EXECUTABLE")
            list(APPEND _gnfs_test_executables ${_target})
        endif()
    endforeach()

    if(_gnfs_tests_use_lto)
        # Every test executable takes part in LTO, as it did before LTO became
        # a per-target property.
        set(_gnfs_lto_targets ${_gnfs_test_executables})
    elseif(MSVC)
        # With MSVC no test executable takes part in LTO, whatever its name
        # or its definitions say. Each /LTCG link of a test executable took
        # 40 to 84 seconds. A warm-cache Windows CI build spent about nine
        # tenths of its 14.9-minute build step (16.4 minutes for the job) on
        # about 36 of them. The Windows CI row runs the instant and fast
        # tiers. Of the executables that the next branch selects, only
        # test_gnfs_progressive is in them, and it links plain objects on
        # MSVC, so the row still runs no LTO-linked test. The workflow runs
        # the product configuration instead, with scripts/release_smoke.py on
        # the gnfs executable. The empty list leaves every test with plain
        # objects: no /GL, no /LTCG, and no link to gnfs_lto_objects.
        set(_gnfs_lto_targets "")
    else()
        set(_gnfs_lto_targets ${GNFS_LTO_TEST_TARGETS})
        # An executable that stamps the build type into its records produces
        # evidence about the product configuration, so it keeps LTO whatever
        # its name is. This covers the Release-only measurement probes.
        foreach(_target IN LISTS _gnfs_test_executables)
            get_target_property(_defs ${_target} COMPILE_DEFINITIONS)
            if(_defs MATCHES "_BUILD_TYPE=")
                if(NOT _target IN_LIST _gnfs_lto_targets)
                    list(APPEND _gnfs_lto_targets ${_target})
                endif()
            endif()
        endforeach()
    endif()
    foreach(_target IN LISTS _gnfs_lto_targets)
        gnfs_enable_lto(${_target})
    endforeach()

    function(gnfs_write_test_source_index)
        get_property(_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
        list(REMOVE_ITEM _targets ${ARGN})
        set(_index "")
        foreach(_target IN LISTS _targets)
            get_target_property(_type ${_target} TYPE)
            if(NOT _type STREQUAL "EXECUTABLE")
                continue()
            endif()
            # The default build can reach an excluded helper through dependencies.
            # Let the native generator decide whether its sources must compile.
            get_target_property(_excluded ${_target} EXCLUDE_FROM_ALL)
            if(_excluded)
                set(_owner "@default")
            else()
                set(_owner "${_target}")
            endif()
            get_target_property(_sources ${_target} SOURCES)
            foreach(_source IN LISTS _sources)
                cmake_path(ABSOLUTE_PATH _source NORMALIZE OUTPUT_VARIABLE _absolute)
                file(RELATIVE_PATH _relative "${PROJECT_SOURCE_DIR}" "${_absolute}")
                string(APPEND _index "${_owner}\t${_relative}\n")
            endforeach()
        endforeach()
        file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/gnfs-test-sources.txt"
            CONTENT "${_index}" NEWLINE_STYLE UNIX)
    endfunction()
    gnfs_write_test_source_index(${_targets_before_tests})
endif()

# ============================================================
# Fuzz targets
# ============================================================

if(GNFS_BUILD_FUZZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "GNFS fuzz targets require Clang/libFuzzer")
    endif()
    include(CheckCXXSourceCompiles)
    set(_GNFS_SAVED_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS}")
    set(CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS} -fsanitize=fuzzer,address,undefined")
    # libFuzzer supplies main(); probe with the fuzzer entrypoint instead of
    # check_cxx_compiler_flag(), whose generated main conflicts at link time.
    check_cxx_source_compiles([=[
        #include <stddef.h>
        #include <stdint.h>
        extern "C" int LLVMFuzzerTestOneInput(const uint8_t*, size_t) {
            return 0;
        }
    ]=] GNFS_HAS_LIBFUZZER)
    set(CMAKE_REQUIRED_FLAGS "${_GNFS_SAVED_REQUIRED_FLAGS}")
    if(NOT GNFS_HAS_LIBFUZZER)
        message(FATAL_ERROR "GNFS fuzz targets require a working libFuzzer runtime")
    endif()

    add_executable(fuzz_integer
        tests/fuzz/fuzz_integer.cpp
    )
    target_link_libraries(fuzz_integer PRIVATE gnfs_core)
    target_compile_options(fuzz_integer PRIVATE
        -fsanitize=fuzzer,address,undefined
        -fno-omit-frame-pointer
        -g
    )
    target_link_options(fuzz_integer PRIVATE
        -fsanitize=fuzzer,address,undefined
    )
    # The fuzz target keeps the LTO coverage that the directory options gave it.
    gnfs_enable_lto(fuzz_integer)
endif()

# ============================================================
# 安装
# ============================================================

install(TARGETS gnfs gnfs_core gnfs_util
    EXPORT GNFSTargets
    LIBRARY DESTINATION lib
    ARCHIVE DESTINATION lib
    RUNTIME DESTINATION bin
    INCLUDES DESTINATION include
)

install(DIRECTORY include/gnfs
    DESTINATION include
)

# ============================================================
# 打印配置摘要
# ============================================================

message(STATUS "")
message(STATUS "GNFS Configuration Summary:")
message(STATUS "  C++ Standard: ${CMAKE_CXX_STANDARD}")
message(STATUS "  Build Type: ${CMAKE_BUILD_TYPE}")
message(STATUS "  GMP: ${GMP_LIBRARY}")
message(STATUS "  NTL: ${HAVE_NTL} (enabled: ${GNFS_ENABLE_NTL})")
message(STATUS "  Metal: ${HAVE_METAL}")
message(STATUS "  ThreadSanitizer: ${GNFS_ENABLE_TSAN}")
message(STATUS "  Tests: ${GNFS_BUILD_TESTS}")
message(STATUS "")
