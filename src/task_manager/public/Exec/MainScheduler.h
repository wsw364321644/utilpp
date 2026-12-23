#pragma once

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
    // Pollable main-thread scheduler. Runtime::Tick calls Pump/PumpFor on the bound
    // main thread; Enqueue is safe from any thread. schedule() completes on the main
    // thread: inline when the start already runs there and the scheduler is running,
    // otherwise on the next pump (set_stopped once RequestStop was called).
    class MainScheduler
    {
    public:
        // Queue element. Execute is the completion thunk set by the producer.
        struct WorkItem
        {
            using ExecuteFn = void (*)(WorkItem*) noexcept;

            ExecuteFn Execute{ nullptr };

            WorkItem* Next{ nullptr };

            void Run() noexcept
            {
                Execute(this);
            }
        };

        MainScheduler() = default;

        MainScheduler(const MainScheduler&) = delete;
        MainScheduler& operator=(const MainScheduler&) = delete;
        MainScheduler(MainScheduler&&) = delete;
        MainScheduler& operator=(MainScheduler&&) = delete;

        ~MainScheduler()
        {
            // Assert fires if work was still queued at destruction: a consumer
            // receiver of unknown lifetime would be dropped. Runtime::Shutdown
            // pumps the queue before releasing the scheduler.
            WorkItem* Leak = PopOne();
            assert(Leak == nullptr
                && "MainScheduler destroyed with pending work items; "
                   "ensure Runtime::Shutdown pumps before destruction");
            (void)Leak;
        }

        // Record the caller as the main thread. Called once from Runtime::Init.
        void BindCurrentThreadAsMain() noexcept
        {
            MainThreadId = std::this_thread::get_id();
            MainThreadBound.store(true, std::memory_order_release);
        }

        // True only after BindCurrentThreadAsMain and only on that thread.
        [[nodiscard]] bool IsMainThread() const noexcept
        {
            return MainThreadBound.load(std::memory_order_acquire)
                && std::this_thread::get_id() == MainThreadId;
        }

        // Run the items queued at entry (count snapshot), then return. Items enqueued
        // while it runs are left for the next call. Assert fires off the main thread.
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
                    break;
                }

                Cur->Run();
                ++Count;
            }

            return Count;
        }

        // Pump with a wall-clock budget: stops after Budget, remainder stays queued.
        // Assert fires off the main thread.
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
                    break;
                }
            }

            return Count;
        }

        [[nodiscard]] bool IsEmpty() const noexcept
        {
            return Depth.load(std::memory_order_acquire) == 0;
        }

        [[nodiscard]] std::size_t GetDepth() const noexcept
        {
            return Depth.load(std::memory_order_acquire);
        }

        // Queue an item for the next pump. Any thread. Depth counts visible items
        // (incremented after the push; a snapshot may briefly undercount).
        void Enqueue(WorkItem* Item) noexcept
        {
            if (Item == nullptr)
            {
                return;
            }

            Items_.enqueue(Item);

            Depth.fetch_add(1, std::memory_order_relaxed);
        }

        // Shutdown latch: later completions are delivered set_stopped by the pump.
        void RequestStop() noexcept
        {
            StopRequested.store(true, std::memory_order_release);
        }

        [[nodiscard]] bool IsStopRequested() const noexcept
        {
            return StopRequested.load(std::memory_order_acquire);
        }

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

            // Completion order: scheduler stop, then receiver stop token, then value.
            static void ExecuteImpl(WorkItem* P) noexcept
            {
                auto& Op = *static_cast<OpState*>(P);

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

            OpState(const OpState&) = delete;
            OpState& operator=(const OpState&) = delete;
            OpState(OpState&&) = delete;
            OpState& operator=(OpState&&) = delete;

            void start() noexcept
            {
                // Placement fast path: on main + running -> complete inline (placement
                // only; runs ahead of other threads' queued items). To DEFER one frame,
                // await Frame().Next() explicitly. Off main, or after RequestStop:
                // enqueued, delivered set_stopped/value by the next pump.
                if (Self->IsMainThread() && !Self->IsStopRequested())
                {
                    ExecuteImpl(this);
                    return;
                }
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

        moodycamel::ConcurrentQueue<WorkItem*> Items_;

        std::atomic<std::size_t> Depth{ 0 };
        std::atomic_bool StopRequested{ false };

        std::thread::id MainThreadId{};
        std::atomic_bool MainThreadBound{ false };
    };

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

}
