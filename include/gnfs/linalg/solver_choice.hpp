#pragma once

// Solver choice of the linear algebra phase (ENV `GNFS_LINALG_SOLVER`).
//
// Pipeline::matrix_phase looks for the left kernel of the SGE-reduced matrix
// with one of two solvers. When the dense elimination runs first and returns
// no dependency, Block Wiedemann runs next. Nothing runs after Block
// Wiedemann:
//
//   Gaussian    Dense elimination on a packed m x (m + n) augmented matrix,
//               BlockLanczos::find_dependencies(). The class name predates
//               the removal of the Montgomery solver. The time grows like
//               m^2 (m + n) and the memory like m (m + n).
//   Wiedemann   Block Wiedemann: BlockWiedemann::find_dependencies() on the
//               in-memory route, or find_dependencies_view() on the mmap
//               route of GNFS_LINALG_MMAP. On the in-memory route,
//               find_dependencies() hands a matrix below 5000 x 5000 to the
//               dense elimination itself, so `wiedemann` runs the dense
//               elimination for such a matrix.
//
//   unset / "auto"   Auto:      the dispatch the phase used before this
//                               variable existed
//   "gauss"          Gaussian:  dense elimination first
//   "wiedemann"      Wiedemann: Block Wiedemann first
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

/// The solver that Pipeline::matrix_phase tries first. `rows` and `cols` are
/// the dimensions of the SGE-reduced matrix.
///
/// This function is the only place that decides the dispatch:
///
///   Wiedemann  Block Wiedemann, whatever the shape of the matrix.
///   Gaussian   The dispatch of Auto.
///   Auto       The dispatch the phase used before GNFS_LINALG_SOLVER
///              existed: dense elimination when the matrix has more rows
///              than columns, Block Wiedemann otherwise (rows <= cols).
///
/// The crossover at which Auto should send a large matrix with excess to
/// Block Wiedemann is not measured yet, because Block Wiedemann has not run
/// on the ladder sizes. Auto and Gaussian therefore select the same solver
/// today. Put the measured crossover here once it exists, for example with a
/// size test on `rows` that returns Wiedemann for Auto only, and leave the
/// Gaussian line untouched. The result is never Auto.
[[nodiscard]] constexpr LinalgSolver first_solver(LinalgSolver choice, size_t rows,
                                                  size_t cols) noexcept {
    if (choice == LinalgSolver::Wiedemann) {
        return LinalgSolver::Wiedemann;
    }
    return rows > cols ? LinalgSolver::Gaussian : LinalgSolver::Wiedemann;
}

/// The Info log of the phase before the first solver runs:
///
///   Linear algebra solver: <gaussian|wiedemann> (GNFS_LINALG_SOLVER=<auto|gauss|wiedemann>)
///
/// The first name is the solver that runs first, `first`. The second is the
/// parsed value of GNFS_LINALG_SOLVER, `choice`. The two disagree when Auto
/// or Gaussian hands a thin matrix to Block Wiedemann.
[[nodiscard]] inline std::string solver_choice_message(LinalgSolver choice, LinalgSolver first) {
    const std::string_view first_name = first == LinalgSolver::Gaussian ? "gaussian" : "wiedemann";
    return "Linear algebra solver: " + std::string(first_name) +
           " (GNFS_LINALG_SOLVER=" + std::string(linalg_solver_name(choice)) + ")";
}

} // namespace gnfs::linalg
