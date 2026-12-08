#include <Exec/Frame.h>
#include <Exec/Runtime.h>
#include <Exec/Diag.h>

#include <cassert>
#include <utility>

namespace utilpp
{
    // -------------------------------------------------------------------------
    // Construction / destruction
    // -------------------------------------------------------------------------
    Frame::Frame(Runtime& Rt)
        : Owner(Rt)
        , LastAdvanceTime(std::chrono::steady_clock::now())
    {
    }

    Frame::~Frame()
    {
        // Must be Stopped and drained before destruction.
        Stop();
    }

    // -------------------------------------------------------------------------
    // Static query interface
    // -------------------------------------------------------------------------
    Frame::NextSender Frame::Next() noexcept
    {
        return NextSender{ this };
    }

    float Frame::Delta() noexcept
    {
        return DeltaSeconds.load(std::memory_order_relaxed);
    }

    std::uint64_t Frame::Count() noexcept
    {
        return FrameCount.load(std::memory_order_relaxed);
    }

    std::chrono::steady_clock::time_point Frame::LastTime() noexcept
    {
        return LastAdvanceTime;
    }

    // -------------------------------------------------------------------------
    // Callback registration
    //
    // The table has one writer: the thread that advances the frame. Calls from
    // any thread post a closure into a lock-free queue; the advancing thread
    // runs them. No lock on the table, and no per-frame copy.
    // -------------------------------------------------------------------------
    // Runs on the thread that owns Callbacks (the advancing thread), after any
    // change to the table. Publishing the exact number here is what keeps the
    // registration-time increments from drifting: a count that is too high costs
    // one empty tick, one that is too low would park a frame that has work.
    void Frame::RefreshEnabledCount() noexcept
    {
        int Enabled = 0;
        for (const CallbackEntry& E : Callbacks)
        {
            Enabled += E.Enabled ? 1 : 0;
        }
        EnabledCallbackCount.store(Enabled, std::memory_order_relaxed);
    }

    std::uint64_t Frame::AddCallback(CallbackFn Fn)
    {
        if (!Fn)
        {
            return 0;
        }

        // The id is handed out here, so the caller knows it before the change
        // is applied.
        const std::uint64_t Id = NextCallbackId.fetch_add(1, std::memory_order_relaxed);

        // The closure captures the callable by move: it is move-only.
        PendingCallbacks.enqueue([this, Id, Fn = std::move(Fn)]() mutable {
            Callbacks.push_back(CallbackEntry{ Id, std::move(Fn), true });
        });

        // Counted here, not in the closure: the driver only advances a frame
        // when HasWork() is true, and the closure runs on the advancing thread.
        // Waiting for it to publish the count would keep an idle frame idle
        // forever. The advancing thread recomputes the exact number afterwards,
        // so a stale-high value costs at most one empty tick.
        EnabledCallbackCount.fetch_add(1, std::memory_order_relaxed);
        return Id;
    }

    void Frame::RemoveCallback(std::uint64_t Id)
    {
        if (Id == 0)
        {
            return;
        }

        PendingCallbacks.enqueue([this, Id]() {
            const auto It = std::find_if(Callbacks.begin(), Callbacks.end(),
                                         [Id](const CallbackEntry& E) { return E.Id == Id; });
            if (It != Callbacks.end())
            {
                Callbacks.erase(It);
            }
            RefreshEnabledCount();
        });
    }

    void Frame::SetCallbackEnabled(std::uint64_t Id, bool Enabled)
    {
        if (Id == 0)
        {
            return;
        }

        PendingCallbacks.enqueue([this, Id, Enabled]() {
            for (CallbackEntry& E : Callbacks)
            {
                if (E.Id == Id)
                {
                    E.Enabled = Enabled;
                    break;
                }
            }
            RefreshEnabledCount();
        });
    }

    // Advancing thread only: run the posted changes against the table.
    void Frame::ApplyPendingCallbacks() noexcept
    {
        std::move_only_function<void()> Change;
        while (PendingCallbacks.try_dequeue(Change))
        {
            Change();
            Change = nullptr;   // release the callable before the next dequeue
        }
    }

    // -------------------------------------------------------------------------
    // Waiter queue (coroutine path)
    // -------------------------------------------------------------------------
    void Frame::AddWaiter(Waiter* W) noexcept
    {
        if (W == nullptr)
        {
            return;
        }

        // Already stopped: complete as stopped now so no waiter hangs Shutdown.
        if (Stopped.load(std::memory_order_acquire))
        {
            if (W->CompleteStopped != nullptr)
            {
                W->CompleteStopped(W);
            }
            return;
        }

        // Posted: the advancing thread takes the waiters in one go. The queue
        // hands every element to exactly one consumer, so a waiter is resumed
        // (or stopped) exactly once.
        PendingWaiters.enqueue(W);
    }

    void Frame::Advance(float Dt)
    {
        // The main frame is advanced by the host on the main thread. A pool
        // frame is advanced by a worker of its pool, so the check does not apply.
        if (!PoolHosted)
        {
            Owner.Diag().AssertMainThread("Frame::Advance");
        }

        // Parameter Dt differs from the DeltaSeconds member to avoid shadowing.
        DeltaSeconds.store(Dt, std::memory_order_relaxed);
        LastAdvanceTime = std::chrono::steady_clock::now();
        FrameCount.fetch_add(1, std::memory_order_relaxed);

        // 1) Move last frame's waiters to the main-scheduler queue; the Pump in
        //    Runtime::Tick runs them this frame, resuming the coroutine on main.
        //    The waiters are taken from the lock-free queue: no lock, no list.
        Waiter* W = nullptr;
        while (PendingWaiters.try_dequeue(W))
        {
            if (W != nullptr)
            {
                DispatchWaiter(W);
            }
        }

        // 2) Run per-frame callbacks. The table belongs to this thread: the
        //    posted changes are drained first, then the table is walked. No
        //    lock, no copy.
        ApplyPendingCallbacks();
        for (CallbackEntry& E : Callbacks)
        {
            if (E.Enabled && E.Fn)
            {
                E.Fn(DeltaSeconds);
            }
        }
    }

    // -------------------------------------------------------------------------
    // Pool-hosted frames
    // -------------------------------------------------------------------------
    void Frame::AdvanceAuto()
    {
        // Real time since the last advance. Only the driver advances the frame,
        // so no synchronization is needed here.
        const auto Now = std::chrono::steady_clock::now();
        const float Dt = std::chrono::duration<float>(Now - LastAdvanceTime).count();
        Advance(Dt);
    }

    void Frame::SetPoolDispatch(DispatchFn Fn, void* Ctx) noexcept
    {
        Dispatch = Fn;
        DispatchCtx = Ctx;
        PoolHosted = true;
    }

    std::chrono::steady_clock::duration Frame::DelayToNextAdvance(
        std::chrono::steady_clock::duration Period) noexcept
    {
        const auto Now = std::chrono::steady_clock::now();

        if (NextDeadlineTime == std::chrono::steady_clock::time_point{})
        {
            // First advance: due now, so the first delay is a full period.
            NextDeadlineTime = Now;
        }
        NextDeadlineTime += Period;

        // What is left of the period. Zero when the previous advance already
        // used it up: the next advance runs immediately, the deadline chain
        // keeps the cadence.
        return RemainingDelay(Period, NextDeadlineTime - Now);
    }

    void Frame::DispatchWaiter(Waiter* W) noexcept
    {
        if (Dispatch != nullptr)
        {
            Dispatch(DispatchCtx, W);
            return;
        }

        // Main frame: the waiter goes to the MainScheduler queue and is pumped
        // by the host's Tick, so the coroutine continues on the main thread.
        Owner.MainRaw().Enqueue(W);
    }

    bool Frame::HasWork() noexcept
    {
        // This runs on the driver's thread, which is NOT the thread that advances
        // the frame: for the main frame the advance happens on the main thread,
        // and for a pool frame the advance may run on a different worker of the
        // pool. The callback table therefore must not be touched here - reading
        // it would race with the advancing thread that owns it.
        //
        // The count is maintained by the advancing thread; the waiter count is
        // the queue's own approximation.
        return PendingWaiters.size_approx() > 0
            || EnabledCallbackCount.load(std::memory_order_relaxed) > 0;
    }

    void Frame::Stop()
    {
        Stopped.store(true, std::memory_order_release);

        // Wake the pending waiters with set_stopped. The queue hands every
        // element to exactly one consumer, so a waiter is stopped exactly once
        // - either here or by the advance that would have resumed it.
        Waiter* W = nullptr;
        while (PendingWaiters.try_dequeue(W))
        {
            if (W != nullptr && W->CompleteStopped != nullptr)
            {
                W->CompleteStopped(W);
            }
        }
    }

}  // namespace utilpp
