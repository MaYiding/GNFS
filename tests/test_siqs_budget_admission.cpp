#include <gnfs/siqs/siqs.hpp>

#include "support/scoped_environment_stderr.hpp"
#include "support/test_check.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <initializer_list>
#include <iostream>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
std::atomic<bool> observing{false};
std::atomic<size_t> caller_requests{0};
std::atomic<size_t> worker_requests{0};
std::atomic<size_t> failing_bytes{0};
std::atomic<bool> allocation_failure_triggered{false};
std::thread::id caller;
bool fail_on_caller = false;
std::chrono::steady_clock::time_point pause_caller_until{};
std::chrono::steady_clock::time_point pause_failure_until{};
size_t caller_bytes = 0; // Zero observes all caller allocations.
size_t worker_bytes = 0;

// A diagnostic lists at most this many distinct request sizes and threads.
constexpr size_t max_recorded = 40;

// Requested byte sizes of one observation, in order of first appearance.
struct RequestSizes {
    std::array<size_t, max_recorded> bytes{};
    std::array<size_t, max_recorded> requests{};
    size_t distinct = 0;
    size_t beyond_limit = 0; // Requests that arrived after the list was full.
};

// Workers allocate in parallel, so the records change under one mutex. It is
// not recursive, and allocate() takes it on every request, so nothing that may
// allocate, fail a check, or wait may run while it is held.
std::mutex record_mutex;
RequestSizes caller_sizes;
RequestSizes worker_sizes;
std::array<std::thread::id, max_recorded> worker_threads{};
size_t worker_thread_count = 0;
size_t worker_threads_beyond_limit = 0;

// Call the next two functions with record_mutex held.
void record_request(RequestSizes& sizes, size_t bytes) {
    for (size_t i = 0; i < sizes.distinct; ++i) {
        if (sizes.bytes[i] == bytes) {
            ++sizes.requests[i];
            return;
        }
    }
    if (sizes.distinct == sizes.bytes.size()) {
        ++sizes.beyond_limit;
        return;
    }
    sizes.bytes[sizes.distinct] = bytes;
    sizes.requests[sizes.distinct] = 1;
    ++sizes.distinct;
}

void record_worker_thread(std::thread::id thread_id) {
    for (size_t i = 0; i < worker_thread_count; ++i) {
        if (worker_threads[i] == thread_id)
            return;
    }
    if (worker_thread_count == worker_threads.size()) {
        ++worker_threads_beyond_limit;
        return;
    }
    worker_threads[worker_thread_count] = thread_id;
    ++worker_thread_count;
}

void reset_records() {
    const std::lock_guard<std::mutex> lock(record_mutex);
    caller_sizes = RequestSizes{};
    worker_sizes = RequestSizes{};
    worker_threads.fill(std::thread::id{});
    worker_thread_count = 0;
    worker_threads_beyond_limit = 0;
}

void* allocate(size_t bytes) {
    if (observing.load(std::memory_order_relaxed)) {
        const std::thread::id thread_id = std::this_thread::get_id();
        const bool on_caller = thread_id == caller;
        {
            const std::lock_guard<std::mutex> lock(record_mutex);
            record_request(on_caller ? caller_sizes : worker_sizes, bytes);
            if (!on_caller)
                record_worker_thread(thread_id);
        }
        if (on_caller) {
            if (caller_bytes == 0 || bytes == caller_bytes) {
                caller_requests.fetch_add(1, std::memory_order_relaxed);
                if (pause_caller_until != std::chrono::steady_clock::time_point{})
                    std::this_thread::sleep_until(pause_caller_until);
            }
        } else {
            if (bytes == worker_bytes)
                worker_requests.fetch_add(1, std::memory_order_relaxed);
        }
        if (on_caller == fail_on_caller) {
            size_t expected = bytes;
            if (bytes != 0 &&
                failing_bytes.compare_exchange_strong(expected, 0, std::memory_order_relaxed)) {
                if (pause_failure_until != std::chrono::steady_clock::time_point{})
                    std::this_thread::sleep_until(pause_failure_until);
                allocation_failure_triggered.store(true, std::memory_order_relaxed);
                throw std::bad_alloc{};
            }
        }
    }
    if (void* pointer = std::malloc(bytes == 0 ? 1 : bytes))
        return pointer;
    throw std::bad_alloc{};
}

class ScopedObserver final {
public:
    // Not noexcept: reset_records locks a mutex, and a lock failure must
    // reach the test's catch instead of terminating the process.
    explicit ScopedObserver(size_t fail_bytes = 0, bool fail_caller = false) {
        fail_on_caller = fail_caller;
        caller = std::this_thread::get_id();
        caller_requests.store(0, std::memory_order_relaxed);
        worker_requests.store(0, std::memory_order_relaxed);
        failing_bytes.store(fail_bytes, std::memory_order_relaxed);
        allocation_failure_triggered.store(false, std::memory_order_relaxed);
        reset_records();
        observing.store(true, std::memory_order_relaxed);
    }
    ~ScopedObserver() {
        observing.store(false, std::memory_order_relaxed);
    }
    ScopedObserver(const ScopedObserver&) = delete;
    ScopedObserver& operator=(const ScopedObserver&) = delete;
};

// Byte size of the single request that one statement makes on the calling
// thread. The statement receives a sink that keeps its allocation observable,
// so that no optimizer drops the allocation.
template <class Statement> size_t sole_request_bytes(Statement&& statement) {
    const size_t saved_caller_bytes = caller_bytes;
    const auto saved_pause = pause_caller_until;
    caller_bytes = 0;
    pause_caller_until = {};
    void* volatile sink = nullptr;
    RequestSizes recorded;
    {
        // The default observer records and never fails. Only the record is
        // copied under the lock, and the checks wait for the lock and the
        // observation to end: a failed check allocates through the
        // replacement, which must not re-enter the lock on the same thread.
        ScopedObserver observer;
        std::forward<Statement>(statement)(sink);
        const std::lock_guard<std::mutex> lock(record_mutex);
        recorded = caller_sizes;
    }
    static_cast<void>(sink);
    pause_caller_until = saved_pause;
    caller_bytes = saved_caller_bytes;
    GNFS_TEST_CHECK(recorded.distinct == 1);
    GNFS_TEST_CHECK(recorded.requests[0] == 1 && recorded.beyond_limit == 0);
    return recorded.bytes[0];
}

// Byte size that std::vector<T>::reserve(count) requests.
template <class T> size_t reserve_bytes(size_t count) {
    return sole_request_bytes([&](void* volatile& sink) {
        std::vector<T> probe;
        probe.reserve(count);
        sink = probe.data();
    });
}

// Byte size that std::vector<T>(count, T()) requests.
template <class T> size_t fill_bytes(size_t count) {
    return sole_request_bytes([&](void* volatile& sink) {
        std::vector<T> probe(count, T{});
        sink = probe.data();
    });
}

size_t occurrences(std::string_view text, std::string_view token) {
    size_t count = 0;
    size_t offset = 0;
    while ((offset = text.find(token, offset)) != std::string_view::npos) {
        ++count;
        offset += token.size();
    }
    return count;
}

// One line with at most max_recorded sizes, each with its request count.
std::string describe_requests(std::string_view label, const RequestSizes& sizes) {
    std::string text(label);
    text += " requested ";
    text += std::to_string(sizes.distinct);
    text += " distinct sizes:";
    for (size_t i = 0; i < sizes.distinct; ++i) {
        text += ' ';
        text += std::to_string(sizes.bytes[i]);
        text += 'x';
        text += std::to_string(sizes.requests[i]);
    }
    if (sizes.beyond_limit != 0) {
        text += " (+";
        text += std::to_string(sizes.beyond_limit);
        text += " requests of sizes beyond the limit)";
    }
    return text;
}

// An expected fault that did not trigger leaves this bounded record in the
// log: the fault, then what each class of thread requested. The product has
// joined its workers and the observation is over, so the records are final.
void report_untriggered_failure(std::string_view stage, bool fail_caller, size_t target_bytes,
                                size_t target_usable, size_t factor_base_bytes) {
    RequestSizes caller_record;
    RequestSizes worker_record;
    size_t threads = 0;
    size_t threads_beyond_limit = 0;
    {
        const std::lock_guard<std::mutex> lock(record_mutex);
        caller_record = caller_sizes;
        worker_record = worker_sizes;
        threads = worker_thread_count;
        threads_beyond_limit = worker_threads_beyond_limit;
    }
    std::string line("test_siqs_budget_admission: ");
    line += stage;
    line += ": the injected allocation failure did not trigger: fail_caller=";
    line += fail_caller ? "true" : "false";
    line += " target_bytes=";
    line += std::to_string(target_bytes);
    line += " target_usable=";
    line += std::to_string(target_usable);
    line += " worker_bytes=";
    line += std::to_string(worker_bytes);
    line += " fb_size*sizeof(FBPrime)=";
    line += std::to_string(factor_base_bytes);
    std::cerr << line << '\n';
    line = "test_siqs_budget_admission:   ";
    line += describe_requests("caller thread", caller_record);
    std::cerr << line << '\n';
    line = "test_siqs_budget_admission:   other threads=";
    line += std::to_string(threads);
    if (threads_beyond_limit != 0) {
        line += " (+";
        line += std::to_string(threads_beyond_limit);
        line += " beyond the record limit)";
    }
    std::cerr << line << '\n';
    line = "test_siqs_budget_admission:   ";
    line += describe_requests("other threads", worker_record);
    std::cerr << line << '\n';
}
} // namespace

// Keep replacement symbols under Release LTO. Faults are one-shot and target
// native worker buffer sizes, never a platform-specific allocation ordinal.
// Every request of an observation is recorded, so a fault that does not
// trigger can report what the threads asked for instead.
#if defined(__GNUC__) || defined(__clang__)
#define GNFS_TEST_ALLOCATION_REPLACEMENT __attribute__((used))
#else
#define GNFS_TEST_ALLOCATION_REPLACEMENT
#endif
GNFS_TEST_ALLOCATION_REPLACEMENT void* operator new(size_t size) {
    return allocate(size);
}
GNFS_TEST_ALLOCATION_REPLACEMENT void* operator new[](size_t size) {
    return allocate(size);
}
GNFS_TEST_ALLOCATION_REPLACEMENT void operator delete(void* pointer) noexcept {
    std::free(pointer);
}
GNFS_TEST_ALLOCATION_REPLACEMENT void operator delete[](void* pointer) noexcept {
    std::free(pointer);
}
GNFS_TEST_ALLOCATION_REPLACEMENT void operator delete(void* pointer, size_t) noexcept {
    std::free(pointer);
}
GNFS_TEST_ALLOCATION_REPLACEMENT void operator delete[](void* pointer, size_t) noexcept {
    std::free(pointer);
}
#undef GNFS_TEST_ALLOCATION_REPLACEMENT

int run() {
    using namespace gnfs::siqs;
    using namespace gnfs::siqs::siqs_factor_detail;
    using gnfs::tests::support::ScopedStderrCapture;
    using Clock = std::chrono::steady_clock;

    const Integer n(143u);
    const auto params = select_params(3);
    // Count all caller allocations before selecting individual buffers below.
    {
        ScopedObserver observer;
        void* (*volatile forced_allocate)(size_t) = &::operator new;
        ::operator delete(forced_allocate(sizeof(uint32_t)));
    }
    GNFS_TEST_CHECK(caller_requests.load() == 1);

    // A fault targets the byte size that the standard allocator requests for
    // one statement of the product. That size is measured, never computed as
    // count * sizeof(T): the allocator may request more, and MSVC's does. On
    // x64 it pads a request of 4096 bytes or more to 32-byte alignment (STL
    // <xmemory>: _Big_allocation_threshold, then _Allocate_manually_vector_aligned
    // adds sizeof(void*) + 32 - 1 bytes). Each probe below repeats a product
    // statement with its element type and count.
    const size_t fb_size = static_cast<size_t>(params.fb_size) + 1;
    const size_t target_usable = fb_size + 50;
    // fb.reserve(count + 1) in build_factor_base_until.
    const size_t factor_base_bytes = reserve_bytes<FBPrime>(fb_size);
    // all_relations.reserve(target_usable * 10) in factor_once_impl.
    const size_t corpus_bytes = reserve_bytes<SIQSRelation>(target_usable * 10);
    // local_relations.reserve(target_usable) in the sieve worker.
    const size_t local_relation_bytes = reserve_bytes<SIQSRelation>(target_usable);
    // exp_buf(params.fb_size + 100, 0) in the sieve worker.
    const size_t exponent_bytes = fill_bytes<uint8_t>(static_cast<size_t>(params.fb_size) + 100);
    // sieve_buf.reserve(params.sieve_half * 2) in the sieve worker.
    worker_bytes = reserve_bytes<uint8_t>(static_cast<size_t>(params.sieve_half) * 2);
    // factor_base_primes.reserve(fb.size()) in the shadow proof.
    const size_t shadow_prime_bytes = reserve_bytes<uint32_t>(fb_size);

    using Stop = MultiplierPortfolioStop;
    constexpr struct {
        int elapsed_seconds;
        size_t budget;
        size_t limit;
        Stop expected;
    } closed[] = {{0, 60, 0, Stop::attempt_limit},
                  {0, 0, 0, Stop::attempt_limit},
                  {0, 0, 3, Stop::budget_exhausted},
                  {60, 1, 3, Stop::budget_exhausted},
                  {-60, 1, 3, Stop::budget_exhausted}};
    for (const auto& test : closed) {
        const FactorAttemptContext context{Clock::now() -
                                               std::chrono::seconds(test.elapsed_seconds),
                                           test.budget, false, 3, params};
        const auto stopped = [&] {
            ScopedObserver observer;
            return factor_multiplier_portfolio(n, SIQSShadowProofMode::prefer, context, test.limit);
        }();
        GNFS_TEST_CHECK(caller_requests.load() == 0);
        GNFS_TEST_CHECK(stopped.stop == test.expected && stopped.attempts_started == 0);
        GNFS_TEST_CHECK(!stopped.result && !stopped.failure &&
                        stopped.any_observe_record_committed == false);
    }

    const FactorAttemptContext zero_budget{Clock::now(), 0, false, 3, params};
    for (const bool invalid_modulus : {true, false}) {
        bool rejected = false;
        try {
            const auto mode =
                invalid_modulus ? SIQSShadowProofMode::off : static_cast<SIQSShadowProofMode>(255);
            (void)factor_multiplier_portfolio(invalid_modulus ? Integer(16u) : n, mode, zero_budget,
                                              0);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        GNFS_TEST_CHECK(rejected);
    }

    // A worker failure still takes precedence if its join crosses the deadline.
    for (const bool fail_caller : {true, false}) {
        const FactorAttemptContext context{Clock::now(), 1, false, 3, params};
        if (!fail_caller)
            pause_failure_until = context.started + std::chrono::seconds(context.max_seconds);
        const size_t target_bytes = fail_caller ? factor_base_bytes : worker_bytes;
        const auto outcome = [&] {
            ScopedObserver observer(target_bytes, fail_caller);
            return factor_multiplier_portfolio(n, SIQSShadowProofMode::off, context, 3);
        }();
        pause_failure_until = {};
        // Leave the requests in the log before the check throws.
        if (!allocation_failure_triggered.load())
            report_untriggered_failure("worker failure precedence", fail_caller, target_bytes,
                                       target_usable, fb_size * sizeof(FBPrime));
        GNFS_TEST_CHECK(allocation_failure_triggered.load());
        GNFS_TEST_CHECK(outcome.attempts_started == 1 && outcome.stop == Stop::attempt_exception &&
                        !outcome.result && outcome.failure && !outcome.attempts[0].terminal);
        bool bad_alloc = false;
        try {
            std::rethrow_exception(outcome.failure);
        } catch (const std::bad_alloc&) {
            bad_alloc = true;
        }
        GNFS_TEST_CHECK(bad_alloc);
    }

    // Hold a real caller allocation in each stage until the shared deadline.
    // The injected delay starts after the portfolio admits the attempt.
    const struct {
        size_t allocation;
        FactorAttemptTerminal terminal;
        bool observe_committed;
    } stages[] = {{factor_base_bytes, FactorAttemptTerminal::factor_base_budget_exhausted, false},
                  {corpus_bytes, FactorAttemptTerminal::sieve_budget_exhausted, false},
                  {shadow_prime_bytes, FactorAttemptTerminal::shadow_budget_exhausted, true}};
    for (const auto& stage : stages) {
        caller_bytes = stage.allocation;
        ScopedStderrCapture capture;
        const FactorAttemptContext context{Clock::now(), 1, false, 3, params};
        pause_caller_until = context.started + std::chrono::seconds(context.max_seconds);
        const auto outcome = [&] {
            ScopedObserver observer;
            return factor_multiplier_portfolio(n, SIQSShadowProofMode::observe, context, 1);
        }();
        pause_caller_until = {};
        const auto log = capture.finish();
        GNFS_TEST_CHECK(caller_requests.load() >= 1 && outcome.attempts_started == 1);
        GNFS_TEST_CHECK(outcome.attempts[0].terminal == stage.terminal);
        GNFS_TEST_CHECK(outcome.stop == Stop::budget_exhausted && !outcome.result &&
                        !outcome.failure);
        GNFS_TEST_CHECK(outcome.attempts[0].observe_record_committed == stage.observe_committed &&
                        outcome.any_observe_record_committed == stage.observe_committed);
        GNFS_TEST_CHECK(occurrences(log, SIQS_SHADOW_PROOF_OBSERVE_PREFIX) ==
                        static_cast<size_t>(stage.observe_committed));
    }

    // Match the native initial relation reserve and each worker's sieve buffer.
    // The unexpired native control below verifies both observations still fire.
    caller_bytes = corpus_bytes;
    {
        ScopedObserver observer;
        void* memory = ::operator new(caller_bytes);
        ::operator delete(memory);
        std::thread worker([] {
            void* buffer = ::operator new(worker_bytes);
            ::operator delete(buffer);
        });
        worker.join();
    }
    GNFS_TEST_CHECK(caller_requests.load() > 0 && worker_requests.load() > 0);

    // Prove the failure injector independently of native code or allocation
    // elision, then require each real worker fault below to trigger as well.
    std::atomic<bool> self_check_caught{false};
    {
        ScopedObserver observer(worker_bytes);
        std::thread worker([&] {
            void* (*volatile forced_allocate)(size_t) = &::operator new;
            try {
                void* memory = forced_allocate(worker_bytes);
                ::operator delete(memory);
            } catch (const std::bad_alloc&) {
                self_check_caught.store(true, std::memory_order_relaxed);
            }
        });
        worker.join();
    }
    GNFS_TEST_CHECK(self_check_caught.load() && allocation_failure_triggered.load());

    for (const size_t seconds : {size_t(0), size_t(1)}) {
        for (const auto mode : {SIQSShadowProofMode::off, SIQSShadowProofMode::observe,
                                SIQSShadowProofMode::prefer}) {
            const FactorAttemptContext context{Clock::now() - std::chrono::seconds(60), seconds,
                                               false, 3, params};
            ScopedStderrCapture capture;
            FactorAttemptOutcome outcome;
            {
                ScopedObserver observer;
                outcome = factor_once(n, 1, mode, context);
            }
            const auto record = capture.finish();
            GNFS_TEST_CHECK(caller_requests.load() == 0);
            GNFS_TEST_CHECK(worker_requests.load() == 0);
            GNFS_TEST_CHECK(!outcome.result);
            GNFS_TEST_CHECK(outcome.terminal == FactorAttemptTerminal::insufficient_relations);
            GNFS_TEST_CHECK(outcome.observe_record_committed ==
                            (mode == SIQSShadowProofMode::observe));
            GNFS_TEST_CHECK(occurrences(record, SIQS_SHADOW_PROOF_OBSERVE_PREFIX) ==
                            (mode == SIQSShadowProofMode::observe ? 1u : 0u));
            GNFS_TEST_CHECK(occurrences(record, SIQS_SHADOW_PROOF_PREFER_DECISION_PREFIX) ==
                            (mode == SIQSShadowProofMode::prefer ? 1u : 0u));
        }
    }

    // The independent test process must catch actual native worker allocation
    // failures before any observe/prefer terminal record is committed. Each
    // size is the request of one worker statement; no hardware worker count is
    // assumed.
    for (const size_t failure_bytes : {local_relation_bytes, worker_bytes, exponent_bytes}) {
        for (const auto mode : {SIQSShadowProofMode::off, SIQSShadowProofMode::observe,
                                SIQSShadowProofMode::prefer}) {
            const FactorAttemptContext context{Clock::now(), 30, false, 3, params};
            ScopedStderrCapture capture;
            bool caught = false;
            {
                ScopedObserver observer(failure_bytes);
                try {
                    (void)factor_once(n, 1, mode, context);
                } catch (const std::bad_alloc&) {
                    caught = true;
                }
            }
            const auto record = capture.finish();
            // Leave the requests in the log before the check throws.
            if (!allocation_failure_triggered.load())
                report_untriggered_failure("native worker failure", false, failure_bytes,
                                           target_usable, fb_size * sizeof(FBPrime));
            GNFS_TEST_CHECK(caught && allocation_failure_triggered.load());
            GNFS_TEST_CHECK(occurrences(record, SIQS_SHADOW_PROOF_OBSERVE_PREFIX) == 0);
            GNFS_TEST_CHECK(occurrences(record, SIQS_SHADOW_PROOF_PREFER_DECISION_PREFIX) == 0);
        }
    }

    // Exercise the real unexpired path rather than trusting only synthetic
    // allocation controls. No exact hardware-worker or allocation count is pinned.
    const FactorAttemptContext context{Clock::now(), 30, false, 3, params};
    FactorAttemptOutcome outcome;
    {
        ScopedObserver observer;
        outcome = factor_once(n, select_multiplier(n), SIQSShadowProofMode::off, context);
    }
    GNFS_TEST_CHECK(caller_requests.load() > 0 && worker_requests.load() > 0);
    GNFS_TEST_CHECK(outcome.result.has_value());
    GNFS_TEST_CHECK(outcome.terminal == FactorAttemptTerminal::factor_found);
    GNFS_TEST_CHECK(outcome.result->factor1 > Integer(1u) && outcome.result->factor2 > Integer(1u));
    GNFS_TEST_CHECK(outcome.result->factor1 * outcome.result->factor2 == n);
    GNFS_TEST_CHECK(outcome.result->relations_found > 0 && outcome.result->polynomials_used > 0);
    GNFS_TEST_CHECK(outcome.result->resolved_sieve_workers ==
                    resolve_siqs_sieve_workers(std::thread::hardware_concurrency()));
    GNFS_TEST_CHECK(!outcome.observe_record_committed &&
                    !outcome.result->shadow_proof_observe_record_committed);
    std::puts(
        "SIQS sieve budget admission: PASS (expired buffers, worker failures, shadow terminals, "
        "native control)");
    return 0;
}

int main() {
    // A failed GNFS_TEST_CHECK throws std::runtime_error. An exception out of
    // main ends the process through std::terminate and leaves no output: MSVC
    // reports it as exit code 0xc0000409. Catch it, so that the test log names
    // the failed check.
    try {
        return run();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "test_siqs_budget_admission: %s\n", error.what());
        return 1;
    }
}
