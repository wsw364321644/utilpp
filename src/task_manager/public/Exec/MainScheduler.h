#pragma once

// =============================================================================
// MainScheduler - pollable main-thread scheduler (the only self-built scheduler).
//
// Pump()/PumpFor() run AT MOST the number of items that were queued when the frame
// started, then return (non-blocking), so the host keeps control of the frame loop.
// The bound is a COUNT, not a frame-membership guarantee: Depth (a counter) and the queue
// are independent, and the MPMC queue gives no global FIFO across producers, so with a
// concurrent enqueue one new item may take a slot while an older one slips to the next
// frame. That is fine for the frame's own waiter hand-off (Runtime::Tick drains the frame
// waiters into this queue before Pump runs, so those were enqueued before the snapshot)
// but is deliberately NOT a strict per-frame partition - nothing here pretends to be.
// stdexec's run_loop only offers a blocking run(), which cannot drive a per-frame pump.
//
// Queue: moodycamel::ConcurrentQueue of item pointers - lock-free, and no
// per-item allocation (the queue keeps the pointers in blocks it allocates
// itself). Per-frame load is tens to hundreds of items.
// Part of the public interface (return type of Runtime::Main()).
// =============================================================================

#include <stdexec/execution.hpp>

#include <moodycamel/concurrentqueue.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <type_traits>
#include <utility>

namespace utilpp
{
    class MainScheduler
    {
    public:
        // Intrusive work item. opstate derives from this; its address is fixed at
        // start(), so enqueuing is safe.
        struct WorkItem
        {
            using ExecuteFn = void (*)(WorkItem*) noexcept;

            ExecuteFn Execute{ nullptr };

            // Link used by an intrusive chain (the frame's waiter chain used this;
            // it is now a lock-free queue, so the field is free for other uses).
            WorkItem* Next{ nullptr };

            void Run() noexcept
            {
                Execute(this);
            }
        };

        MainScheduler() = default;

        // Non-copyable / non-movable: opstates hold a pointer to this object.
        MainScheduler(const MainScheduler&) = delete;
        MainScheduler& operator=(const MainScheduler&) = delete;
        MainScheduler(MainScheduler&&) = delete;
        MainScheduler& operator=(MainScheduler&&) = delete;

        ~MainScheduler()
        {
            // Queue must already be drained by Runtime::Shutdown. Pending items would
            // mean a shutdown bug; their receivers' lifetimes are unknown, so assert.
            WorkItem* Leak = PopOne();
            assert(Leak == nullptr
                && "MainScheduler destroyed with pending work items; "
                   "ensure Runtime::Shutdown pumps before destruction");
            (void)Leak;
        }

        // ---------------------------------------------------------------------
        // Main-thread interface
        // ---------------------------------------------------------------------

        // Record the calling thread as main. Call once from Runtime::Init on the main thread.
        void BindCurrentThreadAsMain() noexcept
        {
            MainThreadId = std::this_thread::get_id();
            MainThreadBound.store(true, std::memory_order_release);
        }

        [[nodiscard]] bool IsMainThread() const noexcept
        {
            return MainThreadBound.load(std::memory_order_acquire)
                && std::this_thread::get_id() == MainThreadId;
        }

        // Run the items pending at frame start, then return (non-blocking).
        // Items enqueued while this call runs stay queued for the next frame.
        // Main thread only.
        std::size_t Pump() noexcept
        {
            assert(IsMainThread() && "MainScheduler::Pump must be called on main thread");

            const std::size_t Snapshot = Depth.load(std::memory_order_relaxed);
            std::size_t Count = 0;

            while (Count < Snapshot)
            {
                WorkItem* Cur = PopOne();
                if (Cur == nullptr)
                {
                    break;               // empty, or a producer is mid-push
                }

                Cur->Run();               // may destroy Cur; do not touch it afterwards
                ++Count;
            }

            return Count;
        }

        // Like Pump but stops after Budget; the remaining items stay queued and
        // run on the next frame. Bounds single-frame stalls. Main thread only.
        std::size_t PumpFor(std::chrono::steady_clock::duration Budget) noexcept
        {
            assert(IsMainThread() && "MainScheduler::PumpFor must be called on main thread");

            const auto Deadline = std::chrono::steady_clock::now() + Budget;
            const std::size_t Snapshot = Depth.load(std::memory_order_relaxed);
            std::size_t Count = 0;

            while (Count < Snapshot)
            {
                WorkItem* Cur = PopOne();
                if (Cur == nullptr)
                {
                    break;
                }

                Cur->Run();
                ++Count;

                if (std::chrono::steady_clock::now() >= Deadline)
                {
                    break;               // budget spent; the rest stays queued
                }
            }

            return Count;
        }

        [[nodiscard]] bool IsEmpty() const noexcept
        {
            return Depth.load(std::memory_order_acquire) == 0;
        }

        // Queued depth, for back-pressure and Diag stats. Approximate: it is
        // incremented after the push and decremented after the pop.
        [[nodiscard]] std::size_t GetDepth() const noexcept
        {
            return Depth.load(std::memory_order_acquire);
        }

        // ---------------------------------------------------------------------
        // Any-thread interface
        // ---------------------------------------------------------------------
        void Enqueue(WorkItem* Item) noexcept
        {
            if (Item == nullptr)
            {
                return;
            }

            Items_.enqueue(Item);

            // Counted after the push: the frame snapshot then never exceeds the
            // items that were pending when the frame started.
            Depth.fetch_add(1, std::memory_order_relaxed);
        }

        // Set at shutdown: items later pumped complete via set_stopped. Enqueue does
        // not reject; ExecuteImpl checks this flag. Shutdown pumps until drained.
        void RequestStop() noexcept
        {
            StopRequested.store(true, std::memory_order_release);
        }

        [[nodiscard]] bool IsStopRequested() const noexcept
        {
            return StopRequested.load(std::memory_order_acquire);
        }

        // ---------------------------------------------------------------------
        // stdexec scheduler protocol
        // ---------------------------------------------------------------------
        struct Scheduler;

        struct Attrs
        {
            MainScheduler* Self;

            [[nodiscard]] auto
            query(stdexec::get_completion_scheduler_t<stdexec::set_value_t>) const noexcept
                -> Scheduler;

            [[nodiscard]] auto
            query(stdexec::get_completion_scheduler_t<stdexec::set_stopped_t>) const noexcept
                -> Scheduler;
        };

        template <class Rcvr>
        struct OpState : WorkItem
        {
            Rcvr Rcvr_;
            MainScheduler* Self;

            static void ExecuteImpl(WorkItem* P) noexcept
            {
                auto& Op = *static_cast<OpState*>(P);

                // Stopping: complete as stopped so the coroutine takes the cancel path.
                if (Op.Self->IsStopRequested())
                {
                    stdexec::set_stopped(std::move(Op.Rcvr_));
                    return;
                }

                const auto Token = stdexec::get_stop_token(stdexec::get_env(Op.Rcvr_));
                if constexpr (!stdexec::unstoppable_token<decltype(Token)>)
                {
                    if (Token.stop_requested())
                    {
                        stdexec::set_stopped(std::move(Op.Rcvr_));
                        return;
                    }
                }

                stdexec::set_value(std::move(Op.Rcvr_));
            }

            OpState(MainScheduler* S, Rcvr R) noexcept(std::is_nothrow_move_constructible_v<Rcvr>)
                : Rcvr_(std::move(R))
                , Self(S)
            {
                this->Execute = &ExecuteImpl;
            }

            // opstate is not movable; relies on guaranteed copy elision from connect.
            OpState(const OpState&) = delete;
            OpState& operator=(const OpState&) = delete;
            OpState(OpState&&) = delete;
            OpState& operator=(OpState&&) = delete;

            void start() noexcept
            {
                Self->Enqueue(this);
            }
        };

        struct Sender
        {
            using sender_concept = stdexec::sender_tag;

            MainScheduler* Self;

            template <class Rcvr>
            [[nodiscard]] auto connect(Rcvr R) const
                noexcept(std::is_nothrow_move_constructible_v<std::decay_t<Rcvr>>)
                -> OpState<std::decay_t<Rcvr>>
            {
                return OpState<std::decay_t<Rcvr>>{ Self, std::move(R) };
            }

            template <class RcvrEnv>
            [[nodiscard]] static consteval auto get_completion_signatures() noexcept
                -> stdexec::completion_signatures<stdexec::set_value_t(), stdexec::set_stopped_t()>
            {
                return {};
            }

            [[nodiscard]] auto get_env() const noexcept -> Attrs
            {
                return Attrs{ Self };
            }
        };

        struct Scheduler : Attrs
        {
            using scheduler_concept = stdexec::scheduler_tag;

            explicit Scheduler(MainScheduler* S) noexcept
                : Attrs{ S }
            {}

            [[nodiscard]] auto schedule() const noexcept -> Sender
            {
                return Sender{ this->Self };
            }

            [[nodiscard]] friend constexpr auto operator==(
                Scheduler const& A, Scheduler const& B) noexcept -> bool
            {
                return A.Self == B.Self;
            }
        };

        [[nodiscard]] Scheduler GetScheduler() noexcept
        {
            return Scheduler{ this };
        }

    private:
        // Pop one item; nullptr when the queue is empty.
        WorkItem* PopOne() noexcept
        {
            WorkItem* Item = nullptr;
            if (Items_.try_dequeue(Item))
            {
                Depth.fetch_sub(1, std::memory_order_relaxed);
                return Item;
            }
            return nullptr;
        }

        // Lock-free MPSC queue of item pointers.
        //
        // moodycamel::ConcurrentQueue is a value queue: it keeps the items in
        // blocks it allocates itself (32 x 32 pointers per producer by default),
        // so the queue costs resident memory but no per-item allocation. Ordering
        // is FIFO per producer; across producers the consumer rotates between
        // them, so the global order is not the enqueue order. The frame boundary
        // does not depend on that order: it is the count snapshot below.
        moodycamel::ConcurrentQueue<WorkItem*> Items_;

        std::atomic<std::size_t> Depth{ 0 };
        std::atomic_bool StopRequested{ false };

        std::thread::id MainThreadId{};
        std::atomic_bool MainThreadBound{ false };
    };

    // Attrs::query needs Scheduler complete, so it is defined out of line.
    inline auto
    MainScheduler::Attrs::query(stdexec::get_completion_scheduler_t<stdexec::set_value_t>) const noexcept
        -> Scheduler
    {
        return Scheduler{ Self };
    }

    inline auto
    MainScheduler::Attrs::query(stdexec::get_completion_scheduler_t<stdexec::set_stopped_t>) const noexcept
        -> Scheduler
    {
        return Scheduler{ Self };
    }

}  // namespace utilpp
