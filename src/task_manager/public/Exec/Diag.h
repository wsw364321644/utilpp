#pragma once

// =============================================================================
// Diag - execution-context assertions and observability.
//
// Catches "I thought I was on the main thread" early: an assertion placed at the
// top of a function reports the failure at the first site, not hundreds of lines
// away. Backed by a thread->context-name registry, so a failure can print which
// context the code actually runs in.
//
// The instance is owned by Runtime; reach it through utilpp::RT().Diag().
// =============================================================================

#include <task_manager_export_defs.h>

#include <stdexec/execution.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace utilpp
{
    class Runtime;

    // -------------------------------------------------------------------------
    // Stats snapshot
    // -------------------------------------------------------------------------
    struct DiagStats
    {
        std::uint64_t FrameCount{ 0 };

        // Current main-scheduler depth. Sustained growth means the main thread is saturated.
        std::size_t MainQueueDepth{ 0 };

        float LastFrameMs{ 0.0f };
        float MaxFrameMs{ 0.0f };      // stall detection
        float AvgFrameMs{ 0.0f };

        std::uint64_t SpawnedTasks{ 0 };
        std::uint64_t FailedTasks{ 0 };   // upon_error hits
        std::uint64_t StoppedTasks{ 0 };  // cancelled tasks

        // Times the main pump exceeded its budget (PumpFor early exit).
        std::uint64_t PumpBudgetExceeded{ 0 };
    };

    // -------------------------------------------------------------------------
    // Diag
    // -------------------------------------------------------------------------
    // Exported: the counters and the registry live in the instance.
    class TASK_MANAGER_EXPORT Diag
    {
    public:
        // ---------------------------------------------------------------------
        // Thread context binding
        // ---------------------------------------------------------------------

        // Register the current thread's context name. Once per thread (thread_local).
        void BindCurrentThread(std::string Name);

        // Current thread's context name; "<unbound>" if none.
        [[nodiscard]] std::string_view CurrentThreadName() noexcept;

        [[nodiscard]] bool IsMainThread() noexcept;

        // ---------------------------------------------------------------------
        // Assertions
        //   Debug: assert (breaks) at the first site.
        //   Release: logs an error, does not break.
        // ---------------------------------------------------------------------

        void AssertMainThread(const char* Where = nullptr) noexcept;

        // Assert not on main (checks that a heavy op did not run on the main thread).
        void AssertNotMainThread(const char* Where = nullptr) noexcept;

        // Assert the current thread is bound to a given context (e.g. "IO", "CPU").
        void AssertThread(std::string_view ExpectedName,
                         const char* Where = nullptr) noexcept;

        // ---------------------------------------------------------------------
        // Coroutine assertions: co_await-able inside task<T>
        //
        //   co_await utilpp::RT().Diag().AwaitAssertMainThread();
        //   co_await utilpp::RT().Diag().AwaitAssertThread("IO");
        //
        // The returned sender completes inline on the current thread (no switch)
        // after checking. No AwaitAssertOn(Sched): the env at start() does not carry
        // which scheduler it will run on, so a thread-name check is reliable and
        // gives readable diagnostics.
        // ---------------------------------------------------------------------
        struct AssertSender
        {
            using sender_concept = stdexec::sender_tag;

            enum class Kind : std::uint8_t
            {
                MainThread,
                NotMainThread,
                NamedThread,
            };

            // The operation state must not own heap memory. It lives inside the
            // awaiting coroutine frame, which the runtime may release before the
            // operation state is destroyed; an owning member (std::string) would
            // then touch released memory and corrupt the CRT heap. Views keep the
            // state trivially destructible.
            Kind Check{ Kind::MainThread };
            Diag* Owner{ nullptr };     // the instance that performs the check
            std::string_view Where{};
            std::string_view ExpectedName{};

            template <class Rcvr>
            struct OpState
            {
                Rcvr Rcvr_;
                AssertSender Spec;

                OpState(Rcvr R, AssertSender S)
                    noexcept(std::is_nothrow_move_constructible_v<Rcvr>
                          && std::is_nothrow_move_constructible_v<AssertSender>)
                    : Rcvr_(std::move(R))
                    , Spec(std::move(S))
                {}

                void start() noexcept
                {
                    RunCheck(Spec);
                    stdexec::set_value(std::move(Rcvr_));
                }
            };

            template <class Rcvr>
            [[nodiscard]] auto connect(Rcvr R) const
                -> OpState<std::decay_t<Rcvr>>
            {
                return OpState<std::decay_t<Rcvr>>{ std::move(R), *this };
            }

            template <class RcvrEnv>
            [[nodiscard]] static consteval auto get_completion_signatures() noexcept
                -> stdexec::completion_signatures<stdexec::set_value_t()>
            {
                return {};
            }

            // Performs the check. Public and exported: the sender's operation state
            // is instantiated in the caller's module, so it must be able to link it.
            TASK_MANAGER_EXPORT static void RunCheck(const AssertSender& Spec) noexcept;
        };

        [[nodiscard]] AssertSender AwaitAssertMainThread(const char* Where = nullptr) const
        {
            AssertSender S;
            S.Check = AssertSender::Kind::MainThread;
            S.Where = (Where != nullptr) ? std::string_view(Where) : std::string_view();
            S.Owner = const_cast<Diag*>(this);
            return S;
        }

        [[nodiscard]] AssertSender AwaitAssertNotMainThread(const char* Where = nullptr) const
        {
            AssertSender S;
            S.Check = AssertSender::Kind::NotMainThread;
            S.Where = (Where != nullptr) ? std::string_view(Where) : std::string_view();
            S.Owner = const_cast<Diag*>(this);
            return S;
        }

        [[nodiscard]] AssertSender AwaitAssertThread(std::string_view ExpectedName,
                                                    const char* Where = nullptr) const
        {
            AssertSender S;
            S.Check = AssertSender::Kind::NamedThread;
            S.ExpectedName = ExpectedName;
            S.Where = (Where != nullptr) ? std::string_view(Where) : std::string_view();
            S.Owner = const_cast<Diag*>(this);
            return S;
        }

        // ---------------------------------------------------------------------
        // Stats
        // ---------------------------------------------------------------------
        [[nodiscard]] DiagStats Snapshot() noexcept;

        // Per-frame budget threshold, default 33ms (~30fps). Exceeding records once.
        void SetFrameBudgetMs(float Ms) noexcept;

        [[nodiscard]] float FrameBudgetMs() noexcept;

        // Task counters (called by the spawn wrappers in Task.h).
        void RecordSpawned() noexcept;
        void RecordFailed() noexcept;
        void RecordStopped() noexcept;

        // Main pump exceeded budget (called by Runtime::Tick).
        void RecordPumpBudgetExceeded(std::size_t Executed) noexcept;

        // Frame timing (called by Runtime::Tick).
        void RecordFrame(float DeltaSeconds, std::size_t MainDepth) noexcept;

    private:
        friend class Runtime;

        Diag();
    public:
        ~Diag();
    private:

        // thread -> context name. Written on each thread (NameCurrentThreadOnce),
        // read cross-thread (snapshot/log), so it needs a lock. Not thread_local:
        // CurrentThreadName must query any thread's name for stats/alerts.
        mutable std::mutex ThreadNameMtx;
        std::unordered_map<std::thread::id, std::string> ThreadNames;

        std::atomic<float> LastFrameMs_{ 0.0f };
        std::atomic<float> MaxFrameMs_{ 0.0f };
        std::atomic<float> FrameBudgetMs_{ 33.0f };
        std::atomic<std::uint64_t> FrameCount_{ 0 };
        // Cumulative frame time for the average (written only on main, no race).
        double FrameMsAccum_{ 0.0 };
        std::atomic<std::uint64_t> Spawned_{ 0 };
        std::atomic<std::uint64_t> Failed_{ 0 };
        std::atomic<std::uint64_t> Stopped_{ 0 };
        std::atomic<std::uint64_t> PumpBudgetExceeded_{ 0 };
        std::atomic<std::uint64_t> LastMainDepth_{ 0 };
    };

}  // namespace utilpp
