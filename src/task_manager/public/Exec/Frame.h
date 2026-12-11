#pragma once

// =============================================================================
// Frame - per-frame signal.
//
// Self-built because senders are one-shot while "fire every frame" is multi-shot.
// Two coexisting paths (deliberate; do not merge, they trade off against each other):
//   Next()       - for coroutines, readable (co_await RT().Frame().Next())
//   AddCallback  - for per-frame hot paths, zero coroutine-frame allocation
//
// Next() must return NextSender explicitly (not auto), keeping the sender body out
// of the header.
// =============================================================================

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

    // Exported: everything except AddCallback, which is a template so that the
    // callback's Invoke/Destroy thunks are emitted in the caller's module and its
    // heap allocates and frees the callable. AddCallbackErased is the out-of-line half.
    class TASK_MANAGER_EXPORT Frame
    {
    public:
        // ---------------------------------------------------------------------
        // Coroutine path
        // ---------------------------------------------------------------------

        // Waiter is itself a main-scheduler work item. Advance() detaches it and
        // re-enqueues it so Pump() resumes the coroutine, keeping the resume point
        // on the main thread.
        struct Waiter : MainScheduler::WorkItem
        {
            // Normal wake uses the base Execute (called by Pump). CompleteStopped is
            // the shutdown wake for waiters still in the Frame queue, avoiding a
            // permanent Shutdown wait. Same signature as the base for static_cast.
            using CompleteFn = void (*)(MainScheduler::WorkItem*) noexcept;
            CompleteFn CompleteStopped{ nullptr };
        };

        // Next() sender. connect builds an opstate holding the receiver; start
        // registers it as a waiter.
        struct NextSender
        {
            using sender_concept = stdexec::sender_tag;

            Frame* Self;

            template <class Rcvr>
            struct OpState : Waiter
            {
                Rcvr Rcvr_;
                Frame* Owner;

                // Normal wake (by Pump): set_value resumes the coroutine.
                static void ExecuteImpl(MainScheduler::WorkItem* P) noexcept
                {
                    auto& Op = *static_cast<OpState*>(P);
                    stdexec::set_value(std::move(Op.Rcvr_));
                }

                // Shutdown wake (by Frame::Stop): set_stopped takes the cancel path.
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

        // Multi-shot: wakes all waiters each frame and reposts them to the main thread.
        //
        //   while (!Token.stop_requested()) {
        //       auto& F = utilpp::RT().Frame();
        //       co_await F.Next();
        //       float Dt = F.Delta();
        //       ...
        //   }
        [[nodiscard]] NextSender Next() noexcept;

        // Delta seconds of the current frame.
        [[nodiscard]] float Delta() noexcept;

        // Frame number, monotonically increasing.
        [[nodiscard]] std::uint64_t Count() noexcept;

        // Time of the last frame advance.
        [[nodiscard]] std::chrono::steady_clock::time_point LastTime() noexcept;

        // ---------------------------------------------------------------------
        // Callback table
        //
        // The table has a single writer: the thread that advances the frame.
        // The table itself is never shared and carries no lock. A change from any
        // other thread is posted into a lock-free queue that the advancing
        // thread drains, so the change lands with the next advance - exactly as
        // before, when the callback list was snapshotted at the Advance. Being
        // deferred also makes it safe to add or remove a callback from inside a
        // callback: the change lands after the current advance.
        //
        // The advance neither locks nor copies the table: it drains the queue and
        // walks the entries in place.
        // ---------------------------------------------------------------------
        // A callable that owns its state. Move-only: capture a shared_ptr for
        // shared ownership, or move a unique_ptr in to transfer ownership.
        // A callback plus the thunks that run and free it.
        //
        // Why this is not a std::move_only_function: every module in a /MT build owns
        // a *private* CRT heap. A type-erased callable allocates its target in whoever
        // instantiates the erasure and frees it in whoever destroys the holder - so a
        // callback created by the caller and stored in the library's table is freed
        // into a heap that never saw the block. The debug heap notices much later and
        // never says so: ITERATOR LIST CORRUPTED!, __acrt_first_block == header,
        // HEAP CORRUPTION DETECTED, or a bare access violation.
        //
        // The erasure therefore happens in the caller. AddCallback is a template, so
        // the two lambdas below are instantiated where the callback is registered:
        // the new and the matching delete live in the same module, whichever it is.
        // The library only ever calls through the pointers - it neither constructs nor
        // destroys the pointee.
        struct ErasedCallback
        {
            void* Self{ nullptr };
            void (*Invoke)(void* Self, float DeltaSeconds) noexcept{ nullptr };
            void (*Destroy)(void* Self) noexcept{ nullptr };
        };

        // Returns an Id for RemoveCallback. Ids start at 1.
        // Fn must be invocable as Fn(float DeltaSeconds) WITHOUT throwing, and movable.
        // The Invoke thunk is noexcept, so a callback that may throw would terminate the
        // process before any handler could run - that is rejected at compile time here
        // rather than caught at run time. Route fallible work through Post()/a task, or
        // wrap it so its call operator is noexcept.
        template <class Fn>
        std::uint64_t AddCallback(Fn F)
        {
            static_assert(std::is_nothrow_invocable_r_v<void, Fn&, float>,
                          "frame callback must be invocable as void(float) noexcept");
            ErasedCallback E{};
            E.Self = new Fn(std::move(F));                 // caller's heap
            E.Invoke = [](void* S, float Dt) noexcept {
                (*static_cast<Fn*>(S))(Dt);
            };
            E.Destroy = [](void* S) noexcept {
                delete static_cast<Fn*>(S);                // caller's heap
            };
            return AddCallbackErased(E);
        }

        void RemoveCallback(std::uint64_t Id);

        // Pause / resume a callback without removing it.
        void SetCallbackEnabled(std::uint64_t Id, bool Enabled);


        // ---------------------------------------------------------------------
        // Pool-hosted frames
        //
        // The main frame (RT().Frame()) is driven by the host: Runtime::Tick
        // advances it on the main thread. A frame hosted by a thread pool is
        // driven by the runtime itself: it advances on its own period and its
        // callbacks run on a worker of that pool.
        //
        // AdvanceAuto() is what the pool driver calls: it measures the real
        // interval, advances the timeline, runs the callbacks and wakes the
        // waiters (which then continue on that pool).
        // ---------------------------------------------------------------------
        void AdvanceAuto();

        // The delay left in Period after Elapsed has already been consumed.
        // Zero when the elapsed time covers the whole period: the next advance
        // runs immediately instead of drifting.
        [[nodiscard]] static std::chrono::steady_clock::duration RemainingDelay(
            std::chrono::steady_clock::duration Period,
            std::chrono::steady_clock::duration Elapsed) noexcept
        {
            return (Elapsed < Period) ? (Period - Elapsed)
                                       : std::chrono::steady_clock::duration::zero();
        }

        // True after Stop(): the frame no longer advances and its waiters have
        // been woken with set_stopped.
        [[nodiscard]] bool IsStopped() const noexcept
        {
            return Phase_.load(std::memory_order_acquire) != Phase::Running;
        }

        // Explicit lifecycle: Running -> Stopping -> Stopped -> Destroyed.
        // Stopping is the transient window inside Stop() (flag set, waiters being
        // woken); IsStopped() treats anything past Running as stopped, which is the
        // single source of truth the old `Stopped` bool was. The transitions and the
        // per-phase entry rules are asserted (Debug only) - see the .cpp. A caller
        // that reaches a *destroyed* frame is already violating the shared_ptr /
        // driver ownership contract, so Destroyed is a tripwire, not a normal state.
        enum class Phase : std::uint8_t { Running = 0, Stopping = 1, Stopped = 2, Destroyed = 3 };

        // True when the frame has something to do: a callback to run or a waiter
        // to wake. The pool driver uses it to skip idle advances.
        [[nodiscard]] bool HasWork() noexcept;

        // How a woken waiter is resumed. Bound by the Runtime: the main frame
        // resumes waiters through the MainScheduler queue, a pool frame
        // schedules them onto that pool.
        using DispatchFn = void (*)(void* Ctx, Waiter* W) noexcept;

    private:
        friend class Runtime;

        explicit Frame(Runtime& Rt);
        public:
        ~Frame();
        private:

        Frame(const Frame&) = delete;
        Frame& operator=(const Frame&) = delete;

        // Called only by Runtime::Tick.
        void Advance(float DeltaSeconds);

        // The delay until the next advance is due.
        //
        // The deadlines form a chain: an advance is due one period after the
        // previous one was due. The delay is what is left of the period after
        // the time the previous advance already consumed, so the cadence stays
        // fixed instead of drifting (period + work time). When an advance
        // overruns its period the delay is zero and the next one runs
        // immediately - one at a time, so a busy pool still cannot pile up.
        [[nodiscard]] std::chrono::steady_clock::duration DelayToNextAdvance(
            std::chrono::steady_clock::duration Period) noexcept;

        // Shutdown: wake all waiters with set_stopped to avoid a permanent wait.
        void Stop();

        // Called by NextSender::OpState::start.
        void AddWaiter(Waiter* W) noexcept;

        // Bind the frame to a scheduler other than the main thread. Only the
        // Runtime binds it: Dispatch is null for the main frame, which resumes
        // waiters through the MainScheduler queue.
        void SetPoolDispatch(DispatchFn Fn, void* Ctx) noexcept;
        void DispatchWaiter(Waiter* W) noexcept;


        Runtime& Owner;

        std::atomic<std::uint64_t> FrameCount{ 0 };
        std::atomic<float> DeltaSeconds{ 0.0f };

        // Time of the last advance, written by the advancing thread and read by
        // LastTime() from any thread - so it is an atomic tick count, not a bare
        // time_point (a plain read of the point while Advance writes it is a data
        // race; MSVC would let LastTime() observe a torn value on 32-bit and is UB
        // regardless). Stored as steady_clock::rep; reconstructed on read.
        std::atomic<std::chrono::steady_clock::rep> LastAdvanceTimeRep{ 0 };

        // The deadline the next advance is due at (pool frames only; the chain
        // is driven by DelayToNextAdvance).
        std::chrono::steady_clock::time_point NextDeadlineTime{};

        // Waiter dispatch. Null = the main frame: resume through the
        // MainScheduler queue, pumped by the host's Tick.
        DispatchFn Dispatch{ nullptr };
        void* DispatchCtx{ nullptr };

        // True for a pool-hosted frame: it is advanced by a pool worker, so the
        // main-thread assertion does not apply to it.
        bool PoolHosted{ false };

        // Waiters for the next frame. MPSC: many producers (any thread co_awaits),
        // single consumer (the advancing thread). Posted into a lock-free queue, so
        // the list needs no lock; the waiters are taken in one go by the advance.
        moodycamel::ConcurrentQueue<Waiter*> PendingWaiters;

        // Lifecycle phase (see Phase above). Replaces the old atomic_bool Stopped;
        // IsStopped() is derived from it so there is one source of truth.
        std::atomic<Phase> Phase_{ Phase::Running };

        [[nodiscard]] Phase CurrentPhase() const noexcept
        {
            return Phase_.load(std::memory_order_acquire);
        }

        // Callback table: a single writer - the thread that advances the frame.
        //
        // The table itself is never shared: only the advancing thread touches
        // it. Changes from other threads are posted into a lock-free queue and
        // drained by the advancing thread, so there is no lock anywhere on the
        // path, and the table keeps entries that own their state.
        struct CallbackEntry
        {
            std::uint64_t Id{ 0 };
            ErasedCallback Fn;     // owned through Fn.Destroy, see AddCallback
            bool Enabled{ true };
        };

        // Posted by any thread, drained by the advancing thread: each item
        // applies one change to the table. Lock-free.
        //
        // A std::move_only_function is safe *here* because nothing about it crosses
        // a module: these closures are created in Frame.cpp and destroyed in
        // Frame.cpp, so they are allocated and freed by one heap. The callback
        // itself is not - it arrives from the caller, which is why it comes in as an
        // ErasedCallback instead.
        moodycamel::ConcurrentQueue<std::move_only_function<void()>> PendingCallbacks;

        // The table, owned by the advancing thread. Never shared.
        std::vector<CallbackEntry> Callbacks;

        // Number of enabled entries in the table. Maintained by the advancing
        // thread, read by anyone (HasWork runs on the driver's thread, which is
        // not the advancing thread) - so the table itself stays private to its
        // owner.
        std::atomic<int> EnabledCallbackCount{ 0 };

        // Ids are handed out by the calling thread, so the caller knows the id
        // before the change is applied.
        std::atomic<std::uint64_t> NextCallbackId{ 1 };

        // Out-of-line half of AddCallback: queues the handle into the table. It
        // stores the value, so no caller-owned memory is created or freed here.
        std::uint64_t AddCallbackErased(ErasedCallback Cb);

        // Drain the posted changes and apply them to the table. Only the
        // advancing thread calls this.
        // Publishes the exact number of enabled callbacks. Runs on the advancing
        // thread, after any change to the table.
        void RefreshEnabledCount() noexcept;

        void ApplyPendingCallbacks() noexcept;
    };

}  // namespace utilpp
