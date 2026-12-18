#include <Exec/Frame.h>
#include <Exec/Runtime.h>

#include <cassert>
#include <utility>

namespace utilpp
{
    // -------------------------------------------------------------------------
    // Construction / destruction
    // -------------------------------------------------------------------------
    Frame::Frame(Runtime& Rt)
        : Owner(Rt)
        , LastAdvanceTimeRep(std::chrono::steady_clock::now().time_since_epoch().count())
    {
    }

    Frame::~Frame()
    {
        // The ownership contract (Runtime holds a shared_ptr; the driver holds one)
        // means no live thread should still be calling into the frame here. Stop() once
        // more is idempotent and guarantees the phase reaches Stopped even if a caller
        // forgot, so the assert below cannot fire for a legitimately-stopped frame.
        Stop();

        // Lifecycle invariant: a frame is destroyed only from Stopped (never Running).
        assert(CurrentPhase() == Phase::Stopped && "Frame destroyed while running");

        // Tripwire: mark Destroyed before tearing down members. A concurrent caller that
        // still holds a raw pointer observes it (its own load is within the window where
        // this memory is still valid) and asserts, instead of silently using a dying
        // frame. After ~Frame returns the memory is gone, so this catches the race in the
        // destruction window only - the ownership contract is the real guarantee.
        Phase_.store(Phase::Destroyed, std::memory_order_seq_cst);

        // The table owns its entries only through the caller-generated Destroy
        // holding an ErasedCallback whose `Self` was allocated in the caller's module; if
        // the frame died with that closure unapplied, the caller's callable would leak -
        // the final loop below only walks entries already in `Callbacks`. Running the
        // changes here turns every pending Add into an installed entry (and lets a pending
        // Remove free its target), so each caller allocation is freed exactly once: an Add
        // applied then destroyed below, or a Remove that already freed its target leaves it
        // absent from `Callbacks` and therefore untouched here.
        ApplyPendingCallbacks();

        // The table owns its entries only through the caller-generated Destroy
        // thunk, so the free runs in the module that did the allocation. Clearing
        // the vector afterwards cannot do it: the entries are plain handles.
        for (CallbackEntry& E : Callbacks)
        {
            if (E.Fn.Destroy != nullptr)
            {
                E.Fn.Destroy(E.Fn.Self);
            }
        }
        Callbacks.clear();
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
        return std::chrono::steady_clock::time_point{
            std::chrono::steady_clock::duration{ LastAdvanceTimeRep.load(std::memory_order_acquire) } };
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

    std::uint64_t Frame::AddCallbackErased(ErasedCallback Cb)
    {
        // The id is handed out here, so the caller knows it before the change
        // is applied.
        const std::uint64_t Id = NextCallbackId.fetch_add(1, std::memory_order_relaxed);

        // The handle is a value: three pointers, no ownership, nothing to move.
        PendingCallbacks.enqueue([this, Id, Cb]() {
            Callbacks.push_back(CallbackEntry{ Id, Cb, true });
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
                // Copy the handle out first: Destroy frees the caller's block, after
                // which the entry must not be touched again.
                const ErasedCallback Dead = It->Fn;
                Callbacks.erase(It);
                if (Dead.Destroy != nullptr)
                {
                    Dead.Destroy(Dead.Self);
                }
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

        // A destroyed frame being awaited is an ownership bug (the shared_ptr / driver
        // contract forbids it). Tripwire only - valid to read during the ~Frame window.
        assert(CurrentPhase() != Phase::Destroyed && "AddWaiter on a destroyed frame");

        // Already stopped (Stopping or Stopped): complete as stopped now so no waiter
        // hangs Shutdown.
        if (CurrentPhase() != Phase::Running)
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

        // The flag may have appeared between the test above and the enqueue: Stop
        // sets it and then drains, so a waiter that lands after that drain belongs
        // to nobody - the frame is stopped, no advance will ever read the queue
        // again, and the awaiting coroutine is stranded. Re-check and take it back.
        //
        // Stealing the whole queue here is safe for the same reason Stop is: every
        // element is handed to exactly one consumer, so whichever of {this path,
        // Stop, Advance} dequeues a waiter is its only dispatcher. Once Stopped is
        // set, completing as stopped is the correct terminal state for all of them,
        // and the wake happens on whichever thread observed the flag - which is what
        // the test above already does for the waiter it was given.
        //
        // seq_cst, paired with the seq_cst store in Stop: this is a Dekker-style
        // handshake (enqueue then look; set then drain), and the two operations on
        // each side must not be reordered against each other. On x86 the queue's own
        // locked RMWs already forbid that, and a seq_cst load is free anyway.
        if (Phase_.load(std::memory_order_seq_cst) != Phase::Running)
        {
            Waiter* Orphan = nullptr;
            while (PendingWaiters.try_dequeue(Orphan))
            {
                if (Orphan != nullptr && Orphan->CompleteStopped != nullptr)
                {
                    Orphan->CompleteStopped(Orphan);
                }
            }
        }
    }

    void Frame::Advance(float Dt)
    {
        // Tripwire only: advancing a destroyed frame is an ownership bug. It is NOT
        // asserted to be Running, because the driver checked IsStopped() before calling
        // and a concurrent Stop may have moved the frame to Stopping/Stopped since - that
        // race is safe (Advance and Stop both drain via single-owner try_dequeue).
        assert(CurrentPhase() != Phase::Destroyed && "Frame::Advance on a destroyed frame");

        // Parameter Dt differs from the DeltaSeconds member to avoid shadowing.
        DeltaSeconds.store(Dt, std::memory_order_relaxed);
        LastAdvanceTimeRep.store(std::chrono::steady_clock::now().time_since_epoch().count(),
                                 std::memory_order_release);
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
            if (E.Enabled && E.Fn.Invoke != nullptr)
            {
                E.Fn.Invoke(E.Fn.Self, DeltaSeconds);
            }
        }
    }

    // -------------------------------------------------------------------------
    // Pool-hosted frames
    // -------------------------------------------------------------------------
    void Frame::AdvanceAuto()
    {
        // Real time since the last advance. Only the driver advances the frame, so this
        // load races only with the store the same thread made in the previous Advance -
        // it still reads the atomic (LastTime() readers on other threads write nothing).
        const auto Now = std::chrono::steady_clock::now();
        const std::chrono::steady_clock::time_point Last{
            std::chrono::steady_clock::duration{ LastAdvanceTimeRep.load(std::memory_order_acquire) } };
        const float Dt = std::chrono::duration<float>(Now - Last).count();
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
            NextDeadlineTime = Now;
        }
        NextDeadlineTime += Period;
        // NextDeadlineTime was last clamped into [Now_prev, Now_prev+Period], and the timer that
        // re-enters this method never fires early (pool scheduling only adds latency), so
        // Remaining is bounded by Period at the top end. Only the behind case (Remaining <= 0, a
        // body/queue stall) is reachable: run now and resync the grid to Now (never burst-catch-up).
        auto Remaining = NextDeadlineTime - Now;
        const auto Zero = std::chrono::steady_clock::duration::zero();
        if (Remaining <= Zero)
        {
            NextDeadlineTime = Now;
            Remaining = Zero;
        }
        return Remaining;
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
        // A destroyed frame must never be stopped again - that would mean the owner
        // released it while a caller still held a raw reference (ownership bug).
        assert(CurrentPhase() != Phase::Destroyed && "Frame::Stop on a destroyed frame");

        // seq_cst: the Running -> Stopping store is the handshake point - the drain
        // below must not be hoisted above it, or a waiter that enqueued first and then
        // observed the phase would be missed by both sides. AddWaiter's re-check is the
        // other half. Stopping (not Stopped yet) marks "flag set, waiters being woken";
        // IsStopped() already treats anything past Running as stopped, so wakeups during
        // the drain are correct.
        Phase expected = Phase::Running;
        Phase_.compare_exchange_strong(expected, Phase::Stopping,
                                       std::memory_order_seq_cst, std::memory_order_acquire);

        // Wake the pending waiters with set_stopped. The queue hands every
        // element to exactly one consumer, so a waiter is stopped exactly once
        // - either here or by the advance that would have resumed it. Idempotent:
        // a second Stop() (e.g. from ~Frame after an explicit Stop) just finds the
        // queue empty.
        Waiter* W = nullptr;
        while (PendingWaiters.try_dequeue(W))
        {
            if (W != nullptr && W->CompleteStopped != nullptr)
            {
                W->CompleteStopped(W);
            }
        }

        // Stopping -> Stopped: the wake-up work is done. Release is enough here; the
        // handshake ordering was established by the seq_cst store above.
        Phase_.store(Phase::Stopped, std::memory_order_release);
    }

}  // namespace utilpp
