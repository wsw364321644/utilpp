#pragma once

#include <task_manager_export_defs.h>

#include "MainScheduler.h"

#include <stdexec/execution.hpp>

#include <moodycamel/concurrentqueue.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <type_traits>
#include <utility>
#include <vector>

namespace utilpp
{
    class Runtime;

    // Per-frame signal. One advancer thread owns it (main-hosted: the thread calling
    // Runtime::Tick/RunOneFrame; pool-hosted: a pool worker driven by the timer).
    // Per Advance(): collect waiters registered before the advance -> resume them
    // (inline on main, posted to the pool for pool frames) -> apply pending callback
    // changes -> run enabled callbacks. A coroutine that re-awaits Next() during its
    // resume lands in the NEXT advance: one await spans exactly one frame.
    class TASK_MANAGER_EXPORT Frame
    {
    public:
        // Queue element for Next() wake-ups. Execute resumes with set_value (advance);
        // CompleteStopped wakes stranded waiters with set_stopped (Stop).
        struct Waiter : MainScheduler::WorkItem
        {

            using CompleteFn = void (*)(MainScheduler::WorkItem*) noexcept;
            CompleteFn CompleteStopped{ nullptr };
        };

        // co_await-able next-frame sender: registers its op as a waiter on start();
        // completed value by an advance, stopped if the frame stops first.
        struct NextSender
        {
            using sender_concept = stdexec::sender_tag;

            Frame* Self;

            template <class Rcvr>
            struct OpState : Waiter
            {
                Rcvr Rcvr_;
                Frame* Owner;

                static void ExecuteImpl(MainScheduler::WorkItem* P) noexcept
                {
                    auto& Op = *static_cast<OpState*>(P);
                    stdexec::set_value(std::move(Op.Rcvr_));
                }

                static void StoppedImpl(MainScheduler::WorkItem* P) noexcept
                {
                    auto& Op = *static_cast<OpState*>(P);
                    stdexec::set_stopped(std::move(Op.Rcvr_));
                }

                OpState(Frame* F, Rcvr R) noexcept(std::is_nothrow_move_constructible_v<Rcvr>)
                    : Rcvr_(std::move(R))
                    , Owner(F)
                {
                    this->Execute = &ExecuteImpl;
                    this->CompleteStopped = &StoppedImpl;
                }

                OpState(const OpState&) = delete;
                OpState& operator=(const OpState&) = delete;
                OpState(OpState&&) = delete;
                OpState& operator=(OpState&&) = delete;

                void start() noexcept
                {
                    Owner->AddWaiter(this);
                }
            };

            template <class Rcvr>
            [[nodiscard]] auto connect(Rcvr R) const
                noexcept(std::is_nothrow_move_constructible_v<std::decay_t<Rcvr>>)
                -> OpState<std::decay_t<Rcvr>>
            {
                return OpState<std::decay_t<Rcvr>>{ Self, std::move(R) };
            }

            template <class RcvrEnv>
            [[nodiscard]] static consteval auto get_completion_signatures() noexcept
                -> stdexec::completion_signatures<
                    stdexec::set_value_t(),
                    stdexec::set_stopped_t()>
            {
                return {};
            }
        };

        [[nodiscard]] NextSender Next() noexcept;   // wait one frame
        [[nodiscard]] float Delta() noexcept;       // dt of the last advance
        [[nodiscard]] std::uint64_t Count() noexcept;      // advances completed
        [[nodiscard]] std::chrono::steady_clock::time_point LastTime() noexcept;  // of last advance

        struct ErasedCallback
        {
            void* Self{ nullptr };
            void (*Invoke)(void* Self, float DeltaSeconds) noexcept{ nullptr };
            void (*Destroy)(void* Self) noexcept{ nullptr };
        };

        // Register a per-frame callback; returns the id for RemoveCallback. The
        // callable is heap-allocated in the CALLER module (Invoke/Destroy thunks run
        // there, keeping the allocation on the caller's heap). Runs on the advancer
        // thread each advance until removed.
        template <class Fn>
        std::uint64_t AddCallback(Fn F)
        {
            // Assert text meaning: the callback must be callable as
            // void(float) noexcept; a throwing or wrongly-signed Fn breaks the
            // no-exception per-frame contract.
            static_assert(std::is_nothrow_invocable_r_v<void, Fn&, float>,
                          "frame callback must be invocable as void(float) noexcept");
            ErasedCallback E{};
            E.Self = new Fn(std::move(F));
            E.Invoke = [](void* S, float Dt) noexcept {
                (*static_cast<Fn*>(S))(Dt);
            };
            E.Destroy = [](void* S) noexcept {
                delete static_cast<Fn*>(S);
            };
            return AddCallbackErased(E);
        }

        void RemoveCallback(std::uint64_t Id);               // destroys the callable on the advancer thread
        void SetCallbackEnabled(std::uint64_t Id, bool Enabled);

        // Advance with the real elapsed time since the last advance (pool driver entry).
        void AdvanceAuto();

        [[nodiscard]] static std::chrono::steady_clock::duration RemainingDelay(
            std::chrono::steady_clock::duration Period,
            std::chrono::steady_clock::duration Elapsed) noexcept
        {
            return (Elapsed < Period) ? (Period - Elapsed)
                                       : std::chrono::steady_clock::duration::zero();
        }

        // Stop() was called (or the frame is dead): no further advances; waiters
        // complete set_stopped.
        [[nodiscard]] bool IsStopped() const noexcept
        {
            return Phase_.load(std::memory_order_acquire) != Phase::Running;
        }

        // Running -> Stopping (Stop called, waking waiters) -> Stopped (wake done)
        // -> Destroyed (set by ~Frame before releasing members; readers must assert).
        enum class Phase : std::uint8_t { Running = 0, Stopping = 1, Stopped = 2, Destroyed = 3 };

        // Queue non-empty or a callback enabled. Driver thread only; must not touch
        // the callback table (advancer owns it).
        [[nodiscard]] bool HasWork() noexcept;

        using DispatchFn = void (*)(void* Ctx, Waiter* W) noexcept;

    private:
        friend class Runtime;

        explicit Frame(Runtime& Rt);
        public:
        ~Frame();
        private:

        Frame(const Frame&) = delete;
        Frame& operator=(const Frame&) = delete;

        void Advance(float DeltaSeconds);                     // one frame: waiters, then callbacks

        [[nodiscard]] std::chrono::steady_clock::duration DelayToNextAdvance(
            std::chrono::steady_clock::duration Period) noexcept;

        void Stop();                                          // Running -> Stopped, wake waiters stopped
        void AddWaiter(Waiter* W) noexcept;                   // register; stopped frame completes it stopped
        void SetPoolDispatch(DispatchFn Fn, void* Ctx) noexcept;
        void DispatchWaiter(Waiter* W) noexcept;              // main: inline; pool: post to pool

        Runtime& Owner;

        std::atomic<std::uint64_t> FrameCount{ 0 };
        std::atomic<float> DeltaSeconds{ 0.0f };

        std::atomic<std::chrono::steady_clock::rep> LastAdvanceTimeRep{ 0 };

        // Pool re-arm schedule grid (AdvanceAuto/DelayToNextAdvance), advancer-owned.
        std::chrono::steady_clock::time_point NextDeadlineTime{};

        // Null = main-hosted frame.
        DispatchFn Dispatch{ nullptr };
        void* DispatchCtx{ nullptr };

        bool PoolHosted{ false };

        // Waiters posted by any thread, taken only by the advancer (lock-free MPSC).
        moodycamel::ConcurrentQueue<Waiter*> PendingWaiters;

        // Per-advance waiter batch (drain-then-run keeps re-awaits out of this frame).
        // Advancer thread only, same ownership contract as Callbacks.
        std::vector<Waiter*> BatchScratch;

        std::atomic<Phase> Phase_{ Phase::Running };

        [[nodiscard]] Phase CurrentPhase() const noexcept
        {
            return Phase_.load(std::memory_order_acquire);
        }

        // Callback table. Single writer: the advancer thread. Changes from other
        // threads post closures here; the advancer drains them at each advance.
        struct CallbackEntry
        {
            std::uint64_t Id{ 0 };
            ErasedCallback Fn;     // owned through Fn.Destroy
            bool Enabled{ true };
        };

        moodycamel::ConcurrentQueue<std::move_only_function<void()>> PendingCallbacks;

        std::vector<CallbackEntry> Callbacks;                // advancer-owned

        // Driver wakeup count: published by registrars (approximate-high), recomputed
        // exactly by the advancer after draining changes.
        std::atomic<int> EnabledCallbackCount{ 0 };

        std::atomic<std::uint64_t> NextCallbackId{ 1 };      // 0 = invalid handle

        std::uint64_t AddCallbackErased(ErasedCallback Cb);

        void RefreshEnabledCount() noexcept;

        void ApplyPendingCallbacks() noexcept;
    };

}
