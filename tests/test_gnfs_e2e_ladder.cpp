// test_gnfs_e2e_ladder.cpp — Digit-banded evidence ladder for complete GNFS
// factorizations
//
// One process factors one semiprime with the General Number Field Sieve (GNFS)
// forced through Pipeline::run(), from polynomial selection to the square root,
// and prints exactly one machine-readable line on stdout:
//
//   GNFS_E2E_LADDER {...JSON...}
//
// Usage:
//   test_gnfs_e2e_ladder --digits <30|35|40|50> --route <default|structured>
//                        --expect <p> <q>
//
// The automatic route selects SIQS from 25 through 100 digits, and a forced
// GNFS run at or below 100 digits still probes SIQS for 30 seconds unless
// GNFS_DISABLE_SIQS=1. The ladder sets that variable, so a passing run can only
// report factors that the GNFS pipeline produced.
//
// Fixtures. Each N is a semiprime. The 30-, 40-, and 50-digit inputs pair
// primes of equal length; the 35-digit input pairs an 18-digit prime with a
// 17-digit prime. The expected primes arrive on the command line, and the test
// rejects a pair that does not multiply back to the fixture.
//
// Process variables. The default route leaves GNFS_STRUCTURED_FILTER and
// GNFS_OOC_RELATIONS unset. The structured route sets both to 1, because the
// structured filter requires an explicitly enabled out-of-core collector. All
// remaining variables copy the isolation set of
// tests/test_structured_ooc_50d_probe.cpp, which keeps resume, distributed
// workers, the V3 cascade, V0 BFS, 3LP, the adaptive lattice, and the lattice
// skew off. Keep the two lists in step so both binaries measure the same
// production path.
//
// Stage wall times come from the progress callback. Each interval is charged
// to the stage that the latest progress event announced, so alternating sieve
// and filter rounds stay separated. Phase::LinearAlgebra covers both the
// matrix build and the dependency solver; the "SGE preprocessing" event marks
// the boundary between them.
//
// The log callback keeps the failure evidence of the square root stage. It
// counts the Warn and Error messages of that stage by category and stores up
// to 20 distinct message texts. The pipeline logs a dependency whose square
// roots both succeed but whose GCDs are all trivial as one of those Warn
// messages, and it logs no failure for a dependency that fails its
// verification, so the progress events of the attempts count the latter as
// unlogged failures. Together the two account for every dependency before
// the successful one.
//
// The same callback keeps the step timings of every attempt. The pipeline
// ends each one, the successful one and each one that failed its
// verification included, with one Info log of the wall-clock time of its
// steps: the verification against the matrix, the materialization of the
// selected relations, the rational square root, the algebraic square root,
// and the GCDs. The record lists them per attempt, in order, as
// sqrt_attempt_timings, so the time of the square root stage splits by
// dependency and by step.
//
// The same callback keeps the timings of the sieve stage and of the linear
// algebra phase. The local sieve route ends with two Info logs: the
// wall-clock time of candidate generation and of candidate cofactorization
// over every batch, and the lattice sieve steps of every batch worker added
// together, which is a sum of wall-clock times and no wall-clock time of the
// stage. That log also splits the row sieve and the bucket sieve into three
// steps each and names the geometry of the sieve region with the bucket
// entries of its special-q. A solve ends with one Info log of the wall-clock
// time of its steps and of the dimensions of the SGE-reduced matrix. The
// record keeps the latest of each as sieve_timings and linalg_timings, so the
// time of both stages splits by step.
//
// A third Info log follows the two sieve summaries: the steps of the
// cofactorization of every candidate worker added together, which is a sum of
// wall-clock times as well, with the candidates that each step rejected and
// the factor base and the large-prime bound that the workers verified
// against. The record keeps the latest as cofactor_timings, so the
// cofactorization splits by step too.
//
// A heartbeat thread prints one line on stderr per minute while run() is in
// progress:
//
//   GNFS_E2E_HEARTBEAT elapsed=<seconds> phase=<stage> progress=<percent>% last_log=<summary>
//
// ctest prints the stderr of a test that it kills at its TIMEOUT, so the lines
// show how long each stage took when a run never reaches its record. phase is
// the stage that the latest progress event announced, progress is the percent
// of the latest event that estimated one or "-", and last_log is the latest log
// message on one line, cut to 160 bytes at a character boundary. The thread
// lives in support/ladder_heartbeat.hpp. The callbacks only store that state
// and the thread prints it, so a callback never waits for the output.
//
// The record also names the type of the selected polynomial modulo 2. Before
// the measured run, a second Pipeline with the same Config selects the
// polynomial again, because run() keeps the one it selects, and the root that
// run() logs confirms that both selections agree.
//
// The progress callback marks the XOR-pair fallback of the factor extraction,
// so the record tells a factorization by one dependency from one that needed
// a pair.

#include "support/ladder_diagnostics.hpp"
#include "support/ladder_heartbeat.hpp"
#include "support/scoped_environment_stderr.hpp"
#include "support/test_check.hpp"

#include <gnfs/api/json.hpp>
#include <gnfs/api/pipeline.hpp>
#include <gnfs/core/integer.hpp>
#include <gnfs/core/polynomial_context.hpp>
#include <gnfs/util/process_memory.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iomanip>
#include <iostream>
#include <locale>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

using gnfs::api::Config;
using gnfs::api::FactorizationMethod;
using gnfs::api::FactorResult;
using gnfs::api::FactorStats;
using gnfs::api::LogEntry;
using gnfs::api::Phase;
using gnfs::api::Pipeline;
using gnfs::api::ProgressInfo;
using gnfs::core::Integer;
using gnfs::core::PolynomialContext;
using gnfs::tests::support::ScopedEnvironmentVariable;

// The pure helpers behind the diagnostics of the record.
namespace diag = gnfs::tests::support;

namespace {

constexpr std::string_view kRecordPrefix = "GNFS_E2E_LADDER ";
constexpr std::string_view kStructuredRecordPrefix = "structured_filter ";
constexpr std::string_view kStructuredMatrixRecordPrefix = "structured_filter_matrix ";
// Phase::LinearAlgebra starts with the matrix build. This progress event is
// the first one that the dependency solver announces.
constexpr std::string_view kSolverStartMessage = "SGE preprocessing";
// The square-root failure samples are distinct after truncation, cut to a
// bounded length, and limited in count.
constexpr size_t kSqrtFailureSampleLimit = 20;
constexpr size_t kSqrtFailureSampleChars = 240;
// The polynomial selection logs its root as "m=<root> time=<seconds>s".
constexpr std::string_view kPolynomialRootLogPrefix = "m=";

struct LadderFixture final {
    uint32_t digits;
    const char* n;
};

constexpr LadderFixture kFixtures[] = {
    {30, "191890662872264280268190961847"},
    {35, "39014589280961698834918279677183371"},
    {40, "6366991587432775009956293539027674167473"},
    {50, "47490818589724128449908212011909439728066961128833"},
};

enum class LadderRoute : uint8_t {
    Default,
    Structured,
};

[[nodiscard]] constexpr std::string_view route_name(LadderRoute route) noexcept {
    switch (route) {
    case LadderRoute::Default:
        return "default";
    case LadderRoute::Structured:
        return "structured";
    }
    return "unknown";
}

// Pipeline stages in execution order. `Other` collects the non-GNFS prechecks
// and every interval outside a named stage.
enum class Stage : uint8_t {
    PolynomialSelection,
    FactorBase,
    SieveCollect,
    FilterReduction,
    Matrix,
    LinearAlgebra,
    SquareRoot,
    Other,
};
constexpr size_t kStageCount = static_cast<size_t>(Stage::Other) + 1;

[[nodiscard]] constexpr std::string_view stage_name(Stage stage) noexcept {
    switch (stage) {
    case Stage::PolynomialSelection:
        return "polynomial_selection";
    case Stage::FactorBase:
        return "factor_base";
    case Stage::SieveCollect:
        return "sieve_collect";
    case Stage::FilterReduction:
        return "filter_reduction";
    case Stage::Matrix:
        return "matrix";
    case Stage::LinearAlgebra:
        return "linear_algebra";
    case Stage::SquareRoot:
        return "square_root";
    case Stage::Other:
        return "other";
    }
    return "unknown";
}

struct StageTiming final {
    // Seconds between the start of Pipeline::run() and the first progress
    // event of this stage. Disengaged when the stage never started.
    std::optional<double> start_seconds;
    double wall_seconds = 0.0;
};

using Clock = std::chrono::steady_clock;

[[nodiscard]] double elapsed_seconds(Clock::time_point start, Clock::time_point finish) noexcept {
    return std::chrono::duration<double>(finish - start).count();
}

// Attributes wall time to pipeline stages from the progress callback.
class StageRecorder final {
public:
    void start() {
        const std::lock_guard<std::mutex> lock(mutex_);
        run_start_ = Clock::now();
        stage_since_ = run_start_;
        current_ = Stage::Other;
        stages_.fill(StageTiming{});
        stages_[stage_index(Stage::Other)].start_seconds = 0.0;
        running_ = true;
    }

    void observe(const ProgressInfo& info) {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            return;
        }
        const Clock::time_point now = Clock::now();
        stages_[stage_index(current_)].wall_seconds += elapsed_seconds(stage_since_, now);
        stage_since_ = now;
        const Stage next = classify(info);
        if (!stages_[stage_index(next)].start_seconds.has_value()) {
            stages_[stage_index(next)].start_seconds = elapsed_seconds(run_start_, now);
        }
        current_ = next;
    }

    void finish() {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            return;
        }
        const Clock::time_point now = Clock::now();
        stages_[stage_index(current_)].wall_seconds += elapsed_seconds(stage_since_, now);
        wall_total_seconds_ = elapsed_seconds(run_start_, now);
        running_ = false;
    }

    [[nodiscard]] double wall_total_seconds() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return wall_total_seconds_;
    }

    // The stage that the latest progress event announced.
    [[nodiscard]] Stage current_stage() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return current_;
    }

    [[nodiscard]] std::array<StageTiming, kStageCount> stages() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return stages_;
    }

private:
    [[nodiscard]] static constexpr size_t stage_index(Stage stage) noexcept {
        return static_cast<size_t>(stage);
    }

    // The caller holds the mutex and marks the returned stage as started.
    [[nodiscard]] Stage classify(const ProgressInfo& info) const {
        switch (info.phase) {
        case Phase::PolynomialSelection:
            return Stage::PolynomialSelection;
        case Phase::FactorBase:
            return Stage::FactorBase;
        case Phase::Sieving:
            return Stage::SieveCollect;
        case Phase::Filtering:
            return Stage::FilterReduction;
        case Phase::LinearAlgebra:
            if (stages_[stage_index(Stage::LinearAlgebra)].start_seconds.has_value() ||
                info.message.starts_with(kSolverStartMessage)) {
                return Stage::LinearAlgebra;
            }
            return Stage::Matrix;
        case Phase::SquareRoot:
            return Stage::SquareRoot;
        case Phase::FactorExtraction:
            // Before the square root this phase reports the primality, trial
            // division, and rho prechecks. After it, the XOR-pair fallback
            // still spends square-root work.
            return stages_[stage_index(Stage::SquareRoot)].start_seconds.has_value()
                       ? Stage::SquareRoot
                       : Stage::Other;
        case Phase::Done:
            return Stage::Other;
        }
        return Stage::Other;
    }

    mutable std::mutex mutex_;
    std::array<StageTiming, kStageCount> stages_{};
    Clock::time_point run_start_{};
    Clock::time_point stage_since_{};
    Stage current_ = Stage::Other;
    double wall_total_seconds_ = 0.0;
    bool running_ = false;
};

// Whether a process variable is set to exactly "1".
[[nodiscard]] bool environment_flag_set(const char* name) noexcept {
    const char* value = std::getenv(name);
    return value != nullptr && std::string_view(value) == "1";
}

// Counts the structured-route records that the log callback observes, keeps
// the failure evidence and the step timings of the square root stage, keeps
// the timings of the sieve stage, of its cofactorization, and of the linear
// algebra phase, remembers the root of the polynomial that run() selected, and
// tracks the attempts of the factor extraction from the progress callback.
class RouteEvidence final {
public:
    // `force_couveignes` is set when GNFS_FORCE_COUVEIGNES=1 makes the
    // algebraic square root skip Hensel lifting, because a Couveignes failure
    // then no longer implies that Hensel returned no root.
    explicit RouteEvidence(bool force_couveignes) : force_couveignes_(force_couveignes) {}

    void observe(const LogEntry& entry) {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (entry.message.starts_with(kStructuredMatrixRecordPrefix)) {
            ++structured_matrix_records_;
        } else if (entry.message.starts_with(kStructuredRecordPrefix)) {
            ++structured_filter_records_;
        }
        observe_polynomial_root(entry);
        observe_sqrt_failure(entry);
        observe_sqrt_timings(entry);
        observe_sieve_timings(entry);
        observe_cofactor_timings(entry);
        observe_linalg_timings(entry);
    }

    void observe(const ProgressInfo& info) {
        const std::lock_guard<std::mutex> lock(mutex_);
        tracker_.observe_progress(info.message);
    }

    // Ends the attempt tracking once run() returned. A run that throws
    // leaves its open attempt unresolved.
    void finish(bool succeeded) {
        const std::lock_guard<std::mutex> lock(mutex_);
        tracker_.finish(succeeded);
    }

    [[nodiscard]] size_t structured_filter_records() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return structured_filter_records_;
    }

    [[nodiscard]] size_t structured_matrix_records() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return structured_matrix_records_;
    }

    [[nodiscard]] bool pairwise_xor_attempted() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return tracker_.pairwise_xor_attempted();
    }

    [[nodiscard]] size_t pairwise_xor_dependencies_tried() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return tracker_.pairwise_xor_dependencies_tried();
    }

    // The root m that the polynomial selection logged, as decimal text.
    [[nodiscard]] std::optional<std::string> run_polynomial_m() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return run_polynomial_m_;
    }

    // The counts of the matched categories, completed by the attempts that
    // failed without a log.
    [[nodiscard]] std::array<size_t, diag::kSqrtFailureCategoryCount> sqrt_failure_counts() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        std::array<size_t, diag::kSqrtFailureCategoryCount> counts = sqrt_failure_counts_;
        const auto unlogged = static_cast<size_t>(diag::SqrtFailureCategory::UnloggedFailure);
        counts[unlogged] = tracker_.unlogged_failures();
        return counts;
    }

    [[nodiscard]] std::vector<std::string> sqrt_failure_samples() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return sqrt_failure_samples_;
    }

    // The step timings of the attempts, in the order in which they ended.
    [[nodiscard]] std::vector<diag::SqrtAttemptTimings> sqrt_attempt_timings() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return sqrt_attempt_timings_;
    }

    // The timings of the two halves of the sieve stage, from the latest
    // summary that the pipeline logged. Disengaged when it logged none.
    [[nodiscard]] std::optional<diag::SieveStageTimings> sieve_stage_timings() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return sieve_stage_timings_;
    }

    // The lattice sieve steps of the latest summary of the sieve stage, summed
    // over the batch workers. Disengaged when the pipeline logged none.
    [[nodiscard]] std::optional<diag::SieveThreadTime> sieve_thread_time() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return sieve_thread_time_;
    }

    // The cofactorization steps of the latest summary of the sieve stage,
    // summed over the candidate workers. Disengaged when the pipeline logged
    // none.
    [[nodiscard]] std::optional<diag::CofactorTimings> cofactor_timings() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return cofactor_timings_;
    }

    // The timings of the latest solve of the linear algebra phase. Disengaged
    // when the pipeline logged none.
    [[nodiscard]] std::optional<diag::LinalgTimings> linalg_timings() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return linalg_timings_;
    }

private:
    // Keeps the root of the "m=<root> time=..." line. The caller holds the
    // mutex.
    void observe_polynomial_root(const LogEntry& entry) {
        if (entry.phase != Phase::PolynomialSelection ||
            !entry.message.starts_with(kPolynomialRootLogPrefix)) {
            return;
        }
        std::string root(entry.message.substr(kPolynomialRootLogPrefix.size()));
        const size_t space = root.find(' ');
        if (space != std::string::npos) {
            root.erase(space);
        }
        run_polynomial_m_ = std::move(root);
    }

    // Counts one failure log of the square root stage under every category
    // that it matches and keeps its text as a sample. Other logs stay
    // unrecorded. The caller holds the mutex.
    void observe_sqrt_failure(const LogEntry& entry) {
        const auto match = diag::classify_sqrt_failure_log(entry, force_couveignes_);
        if (!match.any()) {
            return;
        }
        tracker_.note_failure_log();
        for (size_t category = 0; category < sqrt_failure_counts_.size(); ++category) {
            if (match.categories[category]) {
                ++sqrt_failure_counts_[category];
            }
        }

        // Samples are distinct after truncation, so a label that differs only
        // past the cut still counts as the same message.
        if (sqrt_failure_samples_.size() >= kSqrtFailureSampleLimit) {
            return;
        }
        const std::string sample(diag::truncate_utf8(entry.message, kSqrtFailureSampleChars));
        if (std::find(sqrt_failure_samples_.begin(), sqrt_failure_samples_.end(), sample) ==
            sqrt_failure_samples_.end()) {
            sqrt_failure_samples_.push_back(sample);
        }
    }

    // Keeps the step timings of one attempt that just ended. Any other log
    // stays unrecorded. The caller holds the mutex.
    void observe_sqrt_timings(const LogEntry& entry) {
        const auto timings = diag::parse_sqrt_timings_log(entry);
        if (timings.has_value()) {
            sqrt_attempt_timings_.push_back(*timings);
        }
    }

    // Keeps the two summary logs of the sieve stage, each in the latest form
    // that the pipeline logged it. Any other log stays unrecorded. The caller
    // holds the mutex.
    void observe_sieve_timings(const LogEntry& entry) {
        const auto stage = diag::parse_sieve_timings_log(entry);
        if (stage.has_value()) {
            sieve_stage_timings_ = *stage;
            return;
        }
        const auto thread = diag::parse_sieve_thread_time_log(entry);
        if (thread.has_value()) {
            sieve_thread_time_ = *thread;
        }
    }

    // Keeps the summary log of the cofactorization of the latest sieve stage,
    // in the latest form that the pipeline logged it. Any other log stays
    // unrecorded. The caller holds the mutex.
    void observe_cofactor_timings(const LogEntry& entry) {
        const auto timings = diag::parse_cofactor_timings_log(entry);
        if (timings.has_value()) {
            cofactor_timings_ = *timings;
        }
    }

    // Keeps the summary log of the latest solve of the linear algebra phase.
    // Any other log stays unrecorded. The caller holds the mutex.
    void observe_linalg_timings(const LogEntry& entry) {
        const auto timings = diag::parse_linalg_timings_log(entry);
        if (timings.has_value()) {
            linalg_timings_ = *timings;
        }
    }

    mutable std::mutex mutex_;
    size_t structured_filter_records_ = 0;
    size_t structured_matrix_records_ = 0;
    std::optional<std::string> run_polynomial_m_;
    std::array<size_t, diag::kSqrtFailureCategoryCount> sqrt_failure_counts_{};
    std::vector<std::string> sqrt_failure_samples_;
    std::vector<diag::SqrtAttemptTimings> sqrt_attempt_timings_;
    std::optional<diag::SieveStageTimings> sieve_stage_timings_;
    std::optional<diag::SieveThreadTime> sieve_thread_time_;
    std::optional<diag::CofactorTimings> cofactor_timings_;
    std::optional<diag::LinalgTimings> linalg_timings_;
    diag::SqrtAttemptTracker tracker_;
    bool force_couveignes_ = false;
};

// The selected polynomial reduced modulo 2 and classified over F2.
struct PolynomialMod2Evidence final {
    // The root of the classified polynomial, as decimal text.
    std::optional<std::string> m;
    // The degree of the integer polynomial. It is the degree that the
    // published statistics name, so it is the one that confirms the probe.
    std::optional<size_t> degree;
    // The degree after the reduction modulo 2. An even leading coefficient
    // lowers it below `degree`.
    std::optional<size_t> mod2_degree;
    // The coefficients modulo 2, from the constant term upwards.
    std::optional<diag::F2Polynomial> coefficients;
    // The integer coefficients, from the constant term upwards.
    std::optional<std::vector<std::string>> integer_coefficients;
    // No irreducible factor appears more than once.
    std::optional<bool> squarefree;
    // The factors x and x + 1, counted with multiplicity.
    std::optional<size_t> linear_factors;
    // The polynomial is the power of a polynomial of lower degree.
    std::optional<bool> perfect_power;
    std::optional<bool> irreducible;
    // True when run() logged the same root and published the same degree,
    // false when it selected another polynomial, and disengaged when run()
    // logged no polynomial or the selection failed.
    std::optional<bool> matches_run;
    // Nonempty when the selection or the reduction failed.
    std::string error;
};

// Reduces the selected polynomial modulo 2 and classifies it over F2.
[[nodiscard]] PolynomialMod2Evidence classify_polynomial_mod2(const PolynomialContext& context) {
    PolynomialMod2Evidence evidence;
    evidence.m = context.m().to_string();
    evidence.degree = static_cast<size_t>(context.degree());

    std::vector<std::string> integer_coefficients;
    diag::F2Polynomial polynomial;
    for (uint32_t exponent = 0; exponent <= context.degree(); ++exponent) {
        const Integer& coefficient = context.coeff(exponent);
        integer_coefficients.push_back(coefficient.to_string());
        polynomial.push_back(coefficient.is_odd() ? 1U : 0U);
    }
    polynomial = diag::f2_trimmed(std::move(polynomial));
    evidence.coefficients = polynomial;
    if (!polynomial.empty()) {
        evidence.mod2_degree = polynomial.size() - 1;
    }
    evidence.integer_coefficients = std::move(integer_coefficients);
    if (polynomial.size() < 2) {
        evidence.error = "the polynomial has degree below one modulo 2";
        return evidence;
    }

    const diag::F2PolynomialType type = diag::f2_classify(polynomial);
    evidence.squarefree = type.squarefree;
    evidence.linear_factors = type.linear_factors;
    evidence.perfect_power = type.perfect_power;
    evidence.irreducible = type.irreducible;
    return evidence;
}

// Selects the polynomial once more with the Config of the measured run. run()
// keeps the PolynomialContext that it selects, so a second Pipeline is the
// only way to read the coefficients without a change to the pipeline.
[[nodiscard]] PolynomialMod2Evidence probe_polynomial(const Integer& n, const Config& config) {
    try {
        Pipeline probe(n, config);
        return classify_polynomial_mod2(probe.select_polynomial());
    } catch (const std::exception& error) {
        PolynomialMod2Evidence evidence;
        evidence.error = error.what();
        return evidence;
    } catch (...) {
        PolynomialMod2Evidence evidence;
        evidence.error = "unknown exception";
        return evidence;
    }
}

// Settles which polynomial the classification describes. run() logs only the
// root of its polynomial, so agreement rests on that root and on the degree
// that the published statistics name. Whenever the probe is not confirmed,
// the record keeps what run() logged and drops the type of a polynomial that
// the run never used.
[[nodiscard]] PolynomialMod2Evidence confirm_polynomial_mod2(PolynomialMod2Evidence probe,
                                                             const RouteEvidence& evidence,
                                                             std::optional<size_t> run_degree) {
    diag::PolynomialSelection run_selection;
    run_selection.m = evidence.run_polynomial_m();
    run_selection.degree = run_degree;
    diag::PolynomialSelection probe_selection;
    probe_selection.m = probe.m;
    probe_selection.degree = probe.degree;
    switch (diag::compare_selections(probe_selection, run_selection)) {
    case diag::PolynomialMatch::Same:
        probe.matches_run = true;
        return probe;
    case diag::PolynomialMatch::Unconfirmed:
        return probe;
    case diag::PolynomialMatch::Different:
        break;
    }
    // run() selected another polynomial, or the probe failed.
    PolynomialMod2Evidence from_run;
    from_run.m = run_selection.m;
    from_run.degree = run_selection.degree;
    from_run.error = probe.error;
    if (probe.m.has_value()) {
        from_run.matches_run = false;
    }
    return from_run;
}

// The published statistics that the record carries. A disengaged field means
// that Pipeline::run() threw before it published statistics.
struct LadderStats final {
    std::optional<std::string> executed_algorithm;
    std::optional<std::vector<std::string>> algorithms_executed;
    std::optional<size_t> relations;
    std::optional<size_t> relations_after_filter;
    std::optional<size_t> sieve_rounds_completed;
    std::optional<std::string> sieve_stop_reason;
    std::optional<size_t> matrix_rows;
    std::optional<size_t> matrix_cols;
    std::optional<size_t> matrix_nonzeros;
    std::optional<int64_t> matrix_excess;
    std::optional<size_t> dependencies_found;
    std::optional<size_t> dependencies_tried;
};

struct LadderRecord final {
    std::string status = "fail";
    std::string error;
    size_t digits = 0;
    size_t n_bits = 0;
    LadderRoute route = LadderRoute::Default;
    std::string n;
    std::vector<std::string> factors;
    LadderStats stats;
    size_t structured_filter_records = 0;
    size_t structured_matrix_records = 0;
    double wall_total_seconds = 0.0;
    std::array<StageTiming, kStageCount> stages{};
    std::optional<uint64_t> peak_rss_bytes;
    // Warn and Error messages of the square root stage, counted by category,
    // and the attempts that failed without a log.
    std::array<size_t, diag::kSqrtFailureCategoryCount> sqrt_failure_counts{};
    std::vector<std::string> sqrt_failure_samples;
    // The step timings of each attempt of the factor extraction, in the order
    // in which the attempts ended.
    std::vector<diag::SqrtAttemptTimings> sqrt_attempt_timings;
    // The two summary logs of the latest sieve stage, disengaged when the run
    // logged none, the summary log of its cofactorization, and the summary
    // log of the latest solve of the linear algebra phase.
    std::optional<diag::SieveStageTimings> sieve_stage_timings;
    std::optional<diag::SieveThreadTime> sieve_thread_time;
    std::optional<diag::CofactorTimings> cofactor_timings;
    std::optional<diag::LinalgTimings> linalg_timings;
    PolynomialMod2Evidence polynomial_mod2;
    // The XOR-pair fallback of the factor extraction started, and how many
    // pairs it tried. dependencies_succeeded_before_pairwise_xor is true when
    // one dependency yielded the factors before that fallback, false when an
    // XOR pair yielded them, and disengaged when GNFS produced no factors.
    bool pairwise_xor_attempted = false;
    size_t pairwise_xor_dependencies_tried = 0;
    std::optional<bool> dependencies_succeeded_before_pairwise_xor;
};

// Copies the measurements and the log evidence of a finished recorder into the
// record. Both exit paths of run_ladder call it, so a run that throws keeps
// its timing evidence.
void capture_measurements(LadderRecord& record, const StageRecorder& recorder,
                          const RouteEvidence& evidence) {
    record.wall_total_seconds = recorder.wall_total_seconds();
    record.stages = recorder.stages();
    record.structured_filter_records = evidence.structured_filter_records();
    record.structured_matrix_records = evidence.structured_matrix_records();
    record.sqrt_failure_counts = evidence.sqrt_failure_counts();
    record.sqrt_failure_samples = evidence.sqrt_failure_samples();
    record.sqrt_attempt_timings = evidence.sqrt_attempt_timings();
    record.sieve_stage_timings = evidence.sieve_stage_timings();
    record.sieve_thread_time = evidence.sieve_thread_time();
    record.cofactor_timings = evidence.cofactor_timings();
    record.linalg_timings = evidence.linalg_timings();
    record.pairwise_xor_attempted = evidence.pairwise_xor_attempted();
    record.pairwise_xor_dependencies_tried = evidence.pairwise_xor_dependencies_tried();
    record.peak_rss_bytes = gnfs::util::process_memory_snapshot().lifetime_peak_rss_bytes;
}

struct EnvironmentBinding final {
    const char* name;
    const char* value; // nullptr removes the variable for the run
};

using EnvironmentGuards = std::vector<std::unique_ptr<ScopedEnvironmentVariable>>;

[[nodiscard]] std::vector<EnvironmentBinding> ladder_environment(LadderRoute route) {
    const bool structured = route == LadderRoute::Structured;
    return {
        {"GNFS_DISABLE_SIQS", "1"},
        {"GNFS_STRUCTURED_FILTER", structured ? "1" : nullptr},
        {"GNFS_OOC_RELATIONS", structured ? "1" : nullptr},
        {"GNFS_OOC_BASE_PATH", nullptr},
        {"GNFS_RESUME", nullptr},
        {"GNFS_SIEVE_RESUME", nullptr},
        {"GNFS_DISTRIBUTED_SIEVE_WORKERS", "0"},
        {"GNFS_DISTRIBUTED_SIEVE_FORCE_SMALL", "0"},
        {"GNFS_ADAPTIVE_LATTICE", "0"},
        {"GNFS_ADAPTIVE_LATTICE_THRESHOLD", nullptr},
        {"GNFS_ADAPTIVE_LATTICE_MAX_RETRIES", nullptr},
        {"GNFS_ADAPTIVE_LATTICE_SEED", nullptr},
        {"GNFS_3LP", "0"},
        {"GNFS_CASCADE_V3", "0"},
        {"GNFS_V0_BFS", "0"},
        {"GNFS_OVERRIDE_LP_BITS", nullptr},
        {"GNFS_SIEVE_TARGET_MULT", nullptr},
        {"GNFS_LATTICE_LLL", nullptr},
        {"GNFS_LATTICE_SKEW", "0"},
        {"GNFS_SGE_STREAMING", "off"},
        {"GNFS_COFACTOR_BRENT", "0"},
        {"GNFS_ECM_BRENT_SUYAMA", "0"},
        {"GNFS_ECM_BS_DEGREE", nullptr},
        {"GNFS_ECM_STAGE1_PARALLEL_THREADS", "1"},
        {"GNFS_ECM_STAGE2_PARALLEL", "1"},
        {"GNFS_BRENT_POLLARD_RHO_THREADS", "1"},
        {"GNFS_ECM_CURVE_POOL", "0"},
        {"GNFS_COFACTOR_BATCH_SIZE", "1"},
        {"GNFS_ECM_SIGMA_POOL_SIZE", "0"},
        {"GNFS_ECM_B1_CACHE_SIZE", "0"},
        {"GNFS_COFACTOR_RESULT_CACHE_SIZE", "0"},
        {"GNFS_ECM_BATCH_INV", "0"},
        {"GNFS_SURVIVAL_FILTER", "0"},
        {"GNFS_SURVIVAL_THRESHOLD", nullptr},
        {"GNFS_COFACTOR_TIMING_ENABLE", "0"},
        {"GNFS_TRIAL_DIV_SIMD", "auto"},
    };
}

// Applies the ladder process variables and returns the guards that restore the
// previous values.
[[nodiscard]] EnvironmentGuards freeze_ladder_environment(LadderRoute route) {
    EnvironmentGuards guards;
    for (const EnvironmentBinding& binding : ladder_environment(route)) {
        guards.push_back(std::make_unique<ScopedEnvironmentVariable>(binding.name, binding.value));
    }
    return guards;
}

struct CliOptions final {
    const LadderFixture* fixture = nullptr;
    LadderRoute route = LadderRoute::Default;
    Integer expected_p;
    Integer expected_q;
    bool help = false;
};

[[nodiscard]] const LadderFixture* find_fixture(uint32_t digits) noexcept {
    for (const LadderFixture& fixture : kFixtures) {
        if (fixture.digits == digits) {
            return &fixture;
        }
    }
    return nullptr;
}

[[nodiscard]] bool is_decimal(std::string_view text) noexcept {
    if (text.empty()) {
        return false;
    }
    return std::all_of(text.begin(), text.end(),
                       [](char character) { return character >= '0' && character <= '9'; });
}

// A factor is nontrivial when it differs from both 1 and N.
[[nodiscard]] bool is_nontrivial(const Integer& factor, const Integer& n) {
    return factor.compare(Integer(1)) > 0 && factor.compare(n) < 0;
}

[[nodiscard]] uint32_t parse_digits(std::string_view text) {
    uint32_t parsed = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto [position, error] = std::from_chars(begin, end, parsed);
    if (error != std::errc{} || position != end || parsed == 0) {
        throw std::invalid_argument("--digits must be a positive decimal integer");
    }
    return parsed;
}

[[nodiscard]] LadderRoute parse_route(std::string_view text) {
    if (text == "default") {
        return LadderRoute::Default;
    }
    if (text == "structured") {
        return LadderRoute::Structured;
    }
    throw std::invalid_argument("--route must be default or structured");
}

[[nodiscard]] CliOptions parse_cli(int argc, char** argv) {
    CliOptions options;
    bool digits_seen = false;
    bool route_seen = false;
    bool expect_seen = false;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        if (argument == "--help" || argument == "-h") {
            options.help = true;
            continue;
        }
        if (argument == "--digits") {
            if (digits_seen) {
                throw std::invalid_argument("--digits may be specified only once");
            }
            if (index + 1 >= argc) {
                throw std::invalid_argument("--digits requires a value");
            }
            options.fixture = find_fixture(parse_digits(argv[index + 1]));
            if (options.fixture == nullptr) {
                throw std::invalid_argument("--digits must be 30, 35, 40, or 50");
            }
            digits_seen = true;
            ++index;
            continue;
        }
        if (argument == "--route") {
            if (route_seen) {
                throw std::invalid_argument("--route may be specified only once");
            }
            if (index + 1 >= argc) {
                throw std::invalid_argument("--route requires a value");
            }
            options.route = parse_route(argv[index + 1]);
            route_seen = true;
            ++index;
            continue;
        }
        if (argument == "--expect") {
            if (expect_seen) {
                throw std::invalid_argument("--expect may be specified only once");
            }
            if (index + 2 >= argc) {
                throw std::invalid_argument("--expect requires two values: <p> <q>");
            }
            const std::string_view p_text(argv[index + 1]);
            const std::string_view q_text(argv[index + 2]);
            if (!is_decimal(p_text) || !is_decimal(q_text)) {
                throw std::invalid_argument("--expect requires two positive decimal integers");
            }
            options.expected_p = Integer(std::string(p_text));
            options.expected_q = Integer(std::string(q_text));
            expect_seen = true;
            index += 2;
            continue;
        }
        throw std::invalid_argument("unknown command-line argument");
    }
    if (options.help) {
        return options;
    }
    if (!digits_seen) {
        throw std::invalid_argument("--digits is required");
    }
    if (!route_seen) {
        throw std::invalid_argument("--route is required");
    }
    if (!expect_seen) {
        throw std::invalid_argument("--expect is required");
    }
    return options;
}

void print_usage(std::ostream& os) {
    os << "Usage: test_gnfs_e2e_ladder --digits <30|35|40|50> "
          "--route <default|structured> --expect <p> <q>\n"
       << "Factors one ladder semiprime with GNFS forced and prints one "
          "GNFS_E2E_LADDER JSON record on stdout.\n";
}

// Guards the fixture and the command line before the long run.
void verify_fixture(const CliOptions& options) {
    const Integer n(options.fixture->n);
    GNFS_TEST_CHECK(n.num_digits() == options.fixture->digits);
    GNFS_TEST_CHECK(is_nontrivial(options.expected_p, n));
    GNFS_TEST_CHECK(is_nontrivial(options.expected_q, n));
    Integer product = options.expected_p;
    product *= options.expected_q;
    GNFS_TEST_CHECK(product == n);
}

// Runs the forced-GNFS factorization and fills the measurement part of the
// record. A pipeline exception still leaves the stage timings, the
// structured-route counts, the square-root evidence, the sieve and linear
// algebra summaries that the pipeline logged so far, and the peak RSS in the
// record.
FactorResult run_ladder(const CliOptions& options, LadderRecord& record) {
    const Integer n(options.fixture->n);
    const EnvironmentGuards environment = freeze_ladder_environment(options.route);

    Config config;
    config.set_method(FactorizationMethod::GNFS).set_verbose(false);

    // Outside the measured interval: the probe must not change the stage
    // wall times of the record.
    const PolynomialMod2Evidence probe = probe_polynomial(n, config);

    // Declared before the Pipeline so that the callbacks never outlive their
    // state. The environment is frozen at this point, so the evidence reads
    // GNFS_FORCE_COUVEIGNES as the run sees it.
    StageRecorder recorder;
    RouteEvidence evidence{environment_flag_set("GNFS_FORCE_COUVEIGNES")};
    diag::LadderHeartbeat heartbeat(diag::kLadderHeartbeatInterval);
    Pipeline pipeline(n, config);
    pipeline.set_progress_callback([&recorder, &evidence, &heartbeat](const ProgressInfo& info) {
        recorder.observe(info);
        evidence.observe(info);
        heartbeat.observe_progress(stage_name(recorder.current_stage()), info.phase_progress);
    });
    pipeline.set_log_callback([&evidence, &heartbeat](const LogEntry& entry) {
        evidence.observe(entry);
        heartbeat.observe_log(entry.message);
    });

    FactorResult result;
    recorder.start();
    try {
        heartbeat.start();
    } catch (const std::exception& error) {
        // A thread that cannot start leaves the rung without a heartbeat
        // instead of failing it.
        std::fprintf(stderr, "test_gnfs_e2e_ladder: heartbeat thread unavailable: %s\n",
                     error.what());
    }
    try {
        result = pipeline.run();
    } catch (...) {
        // Keep the timing evidence of the failed run in its record before the
        // exception leaves.
        heartbeat.stop();
        recorder.finish();
        record.polynomial_mod2 = confirm_polynomial_mod2(probe, evidence, std::nullopt);
        capture_measurements(record, recorder, evidence);
        throw;
    }
    heartbeat.stop();
    recorder.finish();
    evidence.finish(result.success);
    const std::optional<size_t> run_degree = static_cast<size_t>(result.stats.degree);
    record.polynomial_mod2 = confirm_polynomial_mod2(probe, evidence, run_degree);
    capture_measurements(record, recorder, evidence);

    // The pipeline tries every single dependency before its first XOR pair,
    // so the factors came from one dependency unless the fallback had started.
    const FactorStats& published = result.stats;
    if (result.success && published.method_used == FactorizationMethod::GNFS) {
        record.dependencies_succeeded_before_pairwise_xor = !record.pairwise_xor_attempted;
    }

    LadderStats& stats = record.stats;
    stats.executed_algorithm = published.executed_algorithm;
    stats.algorithms_executed = published.algorithms_executed;
    stats.relations = published.relations_found;
    stats.relations_after_filter = published.relations_after_filter;
    stats.sieve_rounds_completed = published.sieve_rounds_completed;
    stats.sieve_stop_reason =
        std::string(gnfs::api::sieve_stop_reason_name(published.sieve_stop_reason));
    stats.matrix_rows = published.matrix_rows;
    stats.matrix_cols = published.matrix_cols;
    stats.matrix_nonzeros = published.matrix_weight;
    stats.matrix_excess = published.matrix_excess;
    stats.dependencies_found = published.dependencies_found;
    stats.dependencies_tried = published.dependencies_tried;

    for (const Integer& factor : result.factors) {
        record.factors.push_back(factor.to_string());
    }
    return result;
}

void verify_result(const CliOptions& options, const FactorResult& result,
                   const LadderRecord& record) {
    const Integer n(options.fixture->n);
    const FactorStats& stats = result.stats;

    // (a) The GNFS pipeline produced the factors. Trial division and Pollard
    // rho may run as probes, but SIQS must not start at all.
    GNFS_TEST_CHECK(result.n == n);
    GNFS_TEST_CHECK(stats.gnfs_parameters_applied);
    GNFS_TEST_CHECK(stats.method_used == FactorizationMethod::GNFS);
    GNFS_TEST_CHECK(stats.executed_algorithm == "gnfs");
    GNFS_TEST_CHECK(std::find(stats.algorithms_executed.begin(), stats.algorithms_executed.end(),
                              "siqs") == stats.algorithms_executed.end());
    GNFS_TEST_CHECK(stats.matrix_rows > 0);
    GNFS_TEST_CHECK(stats.matrix_cols > 0);
    GNFS_TEST_CHECK(stats.dependencies_found > 0);
    GNFS_TEST_CHECK(stats.dependencies_tried > 0);

    // (b) Two nontrivial factors whose product is N.
    GNFS_TEST_CHECK(result.success);
    GNFS_TEST_CHECK(result.factors.size() == 2);
    const Integer& factor1 = result.factors[0];
    const Integer& factor2 = result.factors[1];
    GNFS_TEST_CHECK(is_nontrivial(factor1, n));
    GNFS_TEST_CHECK(is_nontrivial(factor2, n));
    Integer product = factor1;
    product *= factor2;
    GNFS_TEST_CHECK(product == n);

    // (c) The factors are the two expected primes, in either order.
    const bool ordered = factor1 == options.expected_p && factor2 == options.expected_q;
    const bool reversed = factor1 == options.expected_q && factor2 == options.expected_p;
    GNFS_TEST_CHECK(ordered || reversed);

    // (d) The reduction route that the record names is the one that ran.
    if (options.route == LadderRoute::Structured) {
        GNFS_TEST_CHECK(record.structured_filter_records > 0);
        GNFS_TEST_CHECK(record.structured_matrix_records > 0);
    } else {
        GNFS_TEST_CHECK(record.structured_filter_records == 0);
        GNFS_TEST_CHECK(record.structured_matrix_records == 0);
    }
}

[[nodiscard]] std::string seconds_text(double value) {
    if (!std::isfinite(value)) {
        return "null";
    }
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << std::fixed << std::setprecision(3) << value;
    return os.str();
}

void append_stage(std::ostream& os, std::string_view key, const StageTiming& timing) {
    os << gnfs::api::json::quote(key) << ":{\"start_seconds\":";
    if (timing.start_seconds.has_value()) {
        os << seconds_text(*timing.start_seconds);
    } else {
        os << "null";
    }
    os << ",\"wall_seconds\":" << seconds_text(timing.wall_seconds) << '}';
}

// Appends a JSON value, or null when the pipeline published no statistics.
void append_count(std::ostream& os, std::optional<size_t> value) {
    os << (value.has_value() ? std::to_string(*value) : std::string("null"));
}

void append_signed(std::ostream& os, std::optional<int64_t> value) {
    os << (value.has_value() ? std::to_string(*value) : std::string("null"));
}

void append_text(std::ostream& os, const std::optional<std::string>& value) {
    if (value.has_value()) {
        os << gnfs::api::json::quote(*value);
    } else {
        os << "null";
    }
}

void append_text_array(std::ostream& os, const std::vector<std::string>& values) {
    os << '[';
    for (size_t index = 0; index < values.size(); ++index) {
        if (index > 0) {
            os << ',';
        }
        os << gnfs::api::json::quote(values[index]);
    }
    os << ']';
}

void append_bool(std::ostream& os, std::optional<bool> value) {
    if (value.has_value()) {
        os << (*value ? "true" : "false");
    } else {
        os << "null";
    }
}

// Appends the attempts as one array of objects, one per attempt in the order
// in which they ended. Each object names the attempt and the wall-clock time
// of its steps in milliseconds.
void append_sqrt_attempt_timings(std::ostream& os,
                                 const std::vector<diag::SqrtAttemptTimings>& attempts) {
    os << '[';
    for (size_t index = 0; index < attempts.size(); ++index) {
        if (index > 0) {
            os << ',';
        }
        const diag::SqrtAttemptTimings& timings = attempts[index];
        os << "{\"label\":" << gnfs::api::json::quote(timings.label)
           << ",\"verify_ms\":" << timings.verify_ms
           << ",\"materialize_ms\":" << timings.materialize_ms
           << ",\"rational_ms\":" << timings.rational_ms
           << ",\"algebraic_ms\":" << timings.algebraic_ms << ",\"gcd_ms\":" << timings.gcd_ms
           << '}';
    }
    os << ']';
}

// Appends the timings of the sieve stage as one object, or null when the run
// logged only one of its two summary logs or none. The seconds keep the three
// decimals of the log; the lattice sieve steps are the sums over the batch
// workers, in milliseconds. The six steps of the two sieves are null for a
// line of the earlier shape. The four geometry keys hold the one geometry of
// the stage and are null when the line named none or several; bucket_entries
// holds the total and is null when the line named no geometry.
void append_sieve_timings(std::ostream& os, const std::optional<diag::SieveStageTimings>& stage,
                          const std::optional<diag::SieveThreadTime>& thread) {
    if (!stage.has_value() || !thread.has_value()) {
        os << "null";
        return;
    }
    os << "{\"generation_s\":" << seconds_text(stage->generation_s)
       << ",\"cofactor_s\":" << seconds_text(stage->cofactor_s)
       << ",\"thread_basis_ms\":" << thread->basis_ms
       << ",\"thread_lattice_params_ms\":" << thread->lattice_params_ms
       << ",\"thread_init_ms\":" << thread->init_ms
       << ",\"thread_small_primes_ms\":" << thread->small_primes_ms
       << ",\"thread_large_primes_ms\":" << thread->large_primes_ms
       << ",\"thread_collect_ms\":" << thread->collect_ms << ",\"retries\":" << thread->retries
       << ",\"special_q\":" << stage->special_q;

    const auto count = [&os](bool present, uint64_t value) {
        os << (present ? std::to_string(value) : std::string("null"));
    };
    const bool steps = thread->inner_steps_present;
    os << ",\"thread_bucket_phase0_ms\":";
    count(steps, thread->bucket_phase0_ms);
    os << ",\"thread_bucket_scatter_ms\":";
    count(steps, thread->bucket_scatter_ms);
    os << ",\"thread_bucket_apply_ms\":";
    count(steps, thread->bucket_apply_ms);
    os << ",\"thread_row_phase0_ms\":";
    count(steps, thread->row_phase0_ms);
    os << ",\"thread_row_prefill_ms\":";
    count(steps, thread->row_prefill_ms);
    os << ",\"thread_row_apply_ms\":";
    count(steps, thread->row_apply_ms);

    // The one geometry of the stage, or a zero one that is never printed.
    const diag::SieveGeometry no_geometry{};
    const bool one_geometry = thread->geometries.size() == 1;
    const diag::SieveGeometry& geometry = one_geometry ? thread->geometries.front() : no_geometry;
    const bool any_geometry = !thread->geometries.empty();
    os << ",\"region_i\":";
    count(one_geometry, geometry.region_i);
    os << ",\"region_j\":";
    count(one_geometry, geometry.region_j);
    os << ",\"small_primes\":";
    count(one_geometry, geometry.small_primes);
    os << ",\"large_primes\":";
    count(one_geometry, geometry.large_primes);
    os << ",\"bucket_entries\":";
    count(any_geometry, thread->bucket_entries);
    os << '}';
}

// Appends the timings of the linear algebra phase as one object, or null when
// the run logged no solve. Every time is in milliseconds.
void append_linalg_timings(std::ostream& os, const std::optional<diag::LinalgTimings>& timings) {
    if (!timings.has_value()) {
        os << "null";
        return;
    }
    os << "{\"build_ms\":" << timings->build_ms << ",\"trim_ms\":" << timings->trim_ms
       << ",\"sge_ms\":" << timings->sge_ms << ",\"block_lanczos_ms\":" << timings->block_lanczos_ms
       << ",\"block_wiedemann_ms\":" << timings->block_wiedemann_ms
       << ",\"expand_ms\":" << timings->expand_ms << ",\"sge_rows\":" << timings->sge_rows
       << ",\"sge_cols\":" << timings->sge_cols << '}';
}

// Appends the cofactorization summary of the sieve stage as one object, or
// null when the run logged none. The seven thread_* values are the steps of
// the candidate workers added together, in milliseconds; the rest are counts.
// The object ends with the steps of the uint64 classification under the names
// of the log line: seven thread times in milliseconds, then the calls, the
// failures, and the forward iterations of the factoring steps.
void append_cofactor_timings(std::ostream& os,
                             const std::optional<diag::CofactorTimings>& timings) {
    if (!timings.has_value()) {
        os << "null";
        return;
    }
    os << "{\"total\":" << timings->total
       << ",\"thread_rational_norm_ms\":" << timings->rational_norm_ms
       << ",\"thread_rational_division_ms\":" << timings->rational_division_ms
       << ",\"thread_rational_classify_ms\":" << timings->rational_classify_ms
       << ",\"thread_algebraic_norm_ms\":" << timings->algebraic_norm_ms
       << ",\"thread_algebraic_division_ms\":" << timings->algebraic_division_ms
       << ",\"thread_algebraic_classify_ms\":" << timings->algebraic_classify_ms
       << ",\"thread_build_ms\":" << timings->build_ms
       << ",\"gcd_rejects\":" << timings->gcd_rejects
       << ",\"special_q_rejects\":" << timings->special_q_rejects
       << ",\"rational_fast_rejects\":" << timings->rational_fast_rejects
       << ",\"rational_classify_rejects\":" << timings->rational_classify_rejects
       << ",\"algebraic_rejects\":" << timings->algebraic_rejects
       << ",\"accepted\":" << timings->accepted << ",\"fb_rational\":" << timings->fb_rational
       << ",\"fb_algebraic\":" << timings->fb_algebraic << ",\"lp_bound\":" << timings->lp_bound
       << ",\"classify_prime_ms\":" << timings->classify_prime_ms
       << ",\"classify_power_ms\":" << timings->classify_power_ms
       << ",\"classify_trial_ms\":" << timings->classify_trial_ms
       << ",\"classify_squfof_ms\":" << timings->classify_squfof_ms
       << ",\"squfof_calls\":" << timings->squfof_calls
       << ",\"squfof_fail\":" << timings->squfof_fail
       << ",\"squfof_iters\":" << timings->squfof_iters
       << ",\"classify_brent_ms\":" << timings->classify_brent_ms
       << ",\"brent_fail\":" << timings->brent_fail
       << ",\"classify_rho_ms\":" << timings->classify_rho_ms
       << ",\"rho_fail\":" << timings->rho_fail
       << ",\"classify_ecm_ms\":" << timings->classify_ecm_ms
       << ",\"ecm_calls\":" << timings->ecm_calls << '}';
}

// Appends the polynomial evidence as one object. A property that the
// evidence could not determine appears as null.
void append_polynomial_mod2(std::ostream& os, const PolynomialMod2Evidence& evidence) {
    os << "{\"m\":";
    append_text(os, evidence.m);
    os << ",\"degree\":";
    append_count(os, evidence.degree);
    os << ",\"mod2_degree\":";
    append_count(os, evidence.mod2_degree);
    os << ",\"coefficients\":";
    if (evidence.coefficients.has_value()) {
        os << '[';
        const diag::F2Polynomial& coefficients = *evidence.coefficients;
        for (size_t index = 0; index < coefficients.size(); ++index) {
            if (index > 0) {
                os << ',';
            }
            os << coefficients[index];
        }
        os << ']';
    } else {
        os << "null";
    }
    os << ",\"integer_coefficients\":";
    if (evidence.integer_coefficients.has_value()) {
        append_text_array(os, *evidence.integer_coefficients);
    } else {
        os << "null";
    }
    os << ",\"squarefree\":";
    append_bool(os, evidence.squarefree);
    os << ",\"linear_factors\":";
    append_count(os, evidence.linear_factors);
    os << ",\"perfect_power\":";
    append_bool(os, evidence.perfect_power);
    os << ",\"irreducible\":";
    append_bool(os, evidence.irreducible);
    os << ",\"matches_run\":";
    append_bool(os, evidence.matches_run);
    if (!evidence.error.empty()) {
        os << ",\"error\":" << gnfs::api::json::quote(evidence.error);
    }
    os << '}';
}

// Writes the record as one line: the prefix and one JSON object. Statistics
// that the pipeline never published appear as null.
void emit_record(std::ostream& os, const LadderRecord& record) {
    using gnfs::api::json::quote;
    const LadderStats& stats = record.stats;

    os << kRecordPrefix << "{\"schema\":1,\"status\":" << quote(record.status)
       << ",\"error\":" << (record.error.empty() ? std::string("null") : quote(record.error))
       << ",\"digits\":" << record.digits << ",\"n_bits\":" << record.n_bits
       << ",\"route\":" << quote(route_name(record.route)) << ",\"n\":" << quote(record.n)
       << ",\"factors\":";
    append_text_array(os, record.factors);
    os << ",\"executed_algorithm\":";
    append_text(os, stats.executed_algorithm);
    os << ",\"algorithms_executed\":";
    if (stats.algorithms_executed.has_value()) {
        append_text_array(os, *stats.algorithms_executed);
    } else {
        os << "null";
    }
    os << ",\"wall_total_seconds\":" << seconds_text(record.wall_total_seconds);
    os << ",\"stages\":{";
    for (size_t index = 0; index < record.stages.size(); ++index) {
        if (index > 0) {
            os << ',';
        }
        append_stage(os, stage_name(static_cast<Stage>(index)), record.stages[index]);
    }
    os << "},\"structured_filter_records\":" << record.structured_filter_records
       << ",\"structured_matrix_records\":" << record.structured_matrix_records;
    os << ",\"relations\":";
    append_count(os, stats.relations);
    os << ",\"relations_after_filter\":";
    append_count(os, stats.relations_after_filter);
    os << ",\"sieve_rounds_completed\":";
    append_count(os, stats.sieve_rounds_completed);
    os << ",\"sieve_stop_reason\":";
    append_text(os, stats.sieve_stop_reason);
    os << ",\"matrix_rows\":";
    append_count(os, stats.matrix_rows);
    os << ",\"matrix_cols\":";
    append_count(os, stats.matrix_cols);
    os << ",\"matrix_nonzeros\":";
    append_count(os, stats.matrix_nonzeros);
    os << ",\"matrix_excess\":";
    append_signed(os, stats.matrix_excess);
    os << ",\"dependencies_found\":";
    append_count(os, stats.dependencies_found);
    os << ",\"dependencies_tried\":";
    append_count(os, stats.dependencies_tried);
    os << ",\"peak_rss_bytes\":"
       << (record.peak_rss_bytes.has_value() ? std::to_string(*record.peak_rss_bytes)
                                             : std::string("null"));
    os << ",\"sqrt_failure_counts\":{";
    for (size_t index = 0; index < record.sqrt_failure_counts.size(); ++index) {
        if (index > 0) {
            os << ',';
        }
        const auto category = static_cast<diag::SqrtFailureCategory>(index);
        os << quote(diag::sqrt_failure_category_name(category)) << ':'
           << record.sqrt_failure_counts[index];
    }
    os << "},\"sqrt_failure_samples\":";
    append_text_array(os, record.sqrt_failure_samples);
    os << ",\"sqrt_attempt_timings\":";
    append_sqrt_attempt_timings(os, record.sqrt_attempt_timings);
    os << ",\"sieve_timings\":";
    append_sieve_timings(os, record.sieve_stage_timings, record.sieve_thread_time);
    os << ",\"linalg_timings\":";
    append_linalg_timings(os, record.linalg_timings);
    os << ",\"cofactor_timings\":";
    append_cofactor_timings(os, record.cofactor_timings);
    os << ",\"polynomial_mod2\":";
    append_polynomial_mod2(os, record.polynomial_mod2);
    os << ",\"pairwise_xor_attempted\":" << (record.pairwise_xor_attempted ? "true" : "false")
       << ",\"pairwise_xor_dependencies_tried\":" << record.pairwise_xor_dependencies_tried
       << ",\"dependencies_succeeded_before_pairwise_xor\":";
    append_bool(os, record.dependencies_succeeded_before_pairwise_xor);
    os << '}';
}

} // namespace

int main(int argc, char** argv) {
    LadderRecord record;
    int exit_code = 1;
    try {
        const CliOptions options = parse_cli(argc, argv);
        if (options.help) {
            print_usage(std::cout);
            return 0;
        }
        record.digits = options.fixture->digits;
        record.route = options.route;
        record.n = options.fixture->n;
        record.n_bits = Integer(record.n).bit_length();
        try {
            verify_fixture(options);
            const FactorResult result = run_ladder(options, record);
            verify_result(options, result, record);
            record.status = "pass";
            exit_code = 0;
        } catch (const std::exception& error) {
            record.error = error.what();
            std::cerr << "test_gnfs_e2e_ladder: " << error.what() << '\n';
        } catch (...) {
            record.error = "unknown exception";
            std::cerr << "test_gnfs_e2e_ladder: unknown exception\n";
        }
    } catch (const std::exception& usage_error) {
        std::cerr << "test_gnfs_e2e_ladder: " << usage_error.what() << '\n';
        print_usage(std::cerr);
        return 2;
    }
    emit_record(std::cout, record);
    std::cout << '\n';
    std::cout.flush();
    return exit_code;
}
