#pragma once

// Solver choice of the linear algebra phase (ENV `GNFS_LINALG_SOLVER`).
//
// Pipeline::matrix_phase looks for the left kernel of the SGE-reduced matrix
// through one of two entry points. When the Gaussian entry point runs first
// and returns no dependency, the phase calls Block Wiedemann next. Nothing
// runs after the Block Wiedemann entry point:
//
//   Gaussian    BlockLanczos::find_dependencies(), the dense elimination on
//               a packed m x (m + n) augmented matrix. The class name
//               predates the removal of the Montgomery solver. The time
//               grows like m^2 (m + n) and the memory like m (m + n). When
//               that matrix exceeds 4 GiB, find_dependencies() calls
//               BlockWiedemann::find_dependencies() itself, in memory, so
//               the entry point then runs Block Wiedemann.
//   Wiedemann   Block Wiedemann: BlockWiedemann::find_dependencies() on the
//               in-memory route, or find_dependencies_view() on the mmap
//               route of GNFS_LINALG_MMAP. On the in-memory route,
//               find_dependencies() hands a matrix below 5000 x 5000 to the
//               dense elimination itself, so the entry point then runs the
//               dense elimination.
//
//   unset / "auto"   Auto:      the Wiedemann entry point first
//   "gauss"          Gaussian:  the Gaussian entry point first; a thin
//                               matrix (rows <= cols) goes to Block Wiedemann
//                               as before this variable existed
//   "wiedemann"      Wiedemann: the Wiedemann entry point first
//
// A value selects an entry point, not an algorithm: each entry point hands
// the matrix to the other solver at one end of the size range. The log line
// of the phase, the progress label, and block_lanczos_ms name the entry
// point and do not follow such a handoff.
//
// The comparison covers the whole value and ignores case. As with
// GNFS_BW_ALGORITHM, a value that is not listed above selects the default: an
// empty value, a misspelled name, and a name with surrounding spaces are all
// Auto, and nothing is printed. The phase logs the parsed value, so an
// ignored setting shows up there as `auto`.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

namespace gnfs::linalg {

enum class LinalgSolver : std::uint8_t { Auto, Gaussian, Wiedemann };

namespace solver_choice_detail {

constexpr char ascii_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

// Whole-string comparison that ignores the case of ASCII letters.
[[nodiscard]] constexpr bool ascii_iequals(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (size_t i = 0; i < left.size(); ++i) {
        if (ascii_lower(left[i]) != ascii_lower(right[i])) {
            return false;
        }
    }
    return true;
}

} // namespace solver_choice_detail

/// Parse one value of GNFS_LINALG_SOLVER. A null pointer is an unset variable.
[[nodiscard]] constexpr LinalgSolver parse_linalg_solver(const char* env_value) noexcept {
    if (env_value == nullptr) {
        return LinalgSolver::Auto;
    }
    const std::string_view value(env_value);
    if (solver_choice_detail::ascii_iequals(value, "gauss")) {
        return LinalgSolver::Gaussian;
    }
    if (solver_choice_detail::ascii_iequals(value, "wiedemann")) {
        return LinalgSolver::Wiedemann;
    }
    // Unset, "auto", and every value that is not listed above.
    return LinalgSolver::Auto;
}

/// Read GNFS_LINALG_SOLVER on every call. The parser is not cached.
[[nodiscard]] inline LinalgSolver parse_linalg_solver_env() noexcept {
    return parse_linalg_solver(std::getenv("GNFS_LINALG_SOLVER"));
}

/// The spelling of a parsed value that the phase logs: auto, gauss, or
/// wiedemann.
[[nodiscard]] constexpr std::string_view linalg_solver_name(LinalgSolver solver) noexcept {
    switch (solver) {
    case LinalgSolver::Gaussian:
        return "gauss";
    case LinalgSolver::Wiedemann:
        return "wiedemann";
    case LinalgSolver::Auto:
        break;
    }
    return "auto";
}

/// The entry point that Pipeline::matrix_phase tries first. `rows` and `cols`
/// are the dimensions of the SGE-reduced matrix.
///
/// This function is the only place that decides the dispatch:
///
///   Wiedemann  Block Wiedemann, whatever the shape of the matrix.
///   Auto       Block Wiedemann, whatever the shape of the matrix. On the
///              in-memory route its entry point hands a matrix below
///              5000 x 5000 to the dense elimination itself, so the small
///              matrices keep their solver.
///   Gaussian   The dispatch the phase used before GNFS_LINALG_SOLVER
///              existed: BlockLanczos::find_dependencies() when the matrix
///              has more rows than columns, Block Wiedemann otherwise
///              (rows <= cols).
///
/// Auto selects Block Wiedemann because of the ladder measurement of
/// 2026-11-29 (Nightly 46317022242 against 46307870720, the same four-core
/// runner class): the SGE-reduced matrices of 9,821 x 8,839, 16,044 x 14,455,
/// and 19,242 x 17,381 took 0.8, 2.2, and 2.8 s through Block Wiedemann and
/// 3.7, 19.0, and 31.9 s through the dense elimination. The time of the
/// dense elimination grows like m^2 (m + n) and its memory like m (m + n),
/// so the gap widens with the size. The result is never Auto.
[[nodiscard]] constexpr LinalgSolver first_solver(LinalgSolver choice, size_t rows,
                                                  size_t cols) noexcept {
    if (choice == LinalgSolver::Wiedemann || choice == LinalgSolver::Auto) {
        return LinalgSolver::Wiedemann;
    }
    return rows > cols ? LinalgSolver::Gaussian : LinalgSolver::Wiedemann;
}

/// The Info log of the phase before the first entry point runs:
///
///   Linear algebra solver: <gaussian|wiedemann> (GNFS_LINALG_SOLVER=<auto|gauss|wiedemann>)
///
/// The first name is the entry point that runs first, `first`: `gaussian` is
/// BlockLanczos::find_dependencies() and `wiedemann` is BlockWiedemann. It
/// does not follow a handoff inside the entry point. Above 4 GiB of
/// augmented matrix the gaussian entry point runs Block Wiedemann while this
/// line, the progress label, and block_lanczos_ms still name it. The second
/// name is the parsed value of GNFS_LINALG_SOLVER, `choice`. The two names
/// disagree when Gaussian hands a thin matrix to Block Wiedemann.
[[nodiscard]] inline std::string solver_choice_message(LinalgSolver choice, LinalgSolver first) {
    const std::string_view first_name = first == LinalgSolver::Gaussian ? "gaussian" : "wiedemann";
    return "Linear algebra solver: " + std::string(first_name) +
           " (GNFS_LINALG_SOLVER=" + std::string(linalg_solver_name(choice)) + ")";
}

} // namespace gnfs::linalg
