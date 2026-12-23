#include <Exec/Frame.h>
#include <Exec/Runtime.h>

#include <cassert>
#include <utility>
#include <vector>

namespace utilpp
{

    Frame::Frame(Runtime& Rt)
        : Owner(Rt)
        , LastAdvanceTimeRep(std::chrono::steady_clock::now().time_since_epoch().count())
    {
    }

    Frame::~Frame()
    {
        // Idempotent; guarantees Stopped before teardown. Assert text meaning:
        // Stop() did not reach Stopped - someone advanced or held the frame after
        // stop (ownership violation), so member teardown would race a live thread.
        Stop();

        assert(CurrentPhase() == Phase::Stopped && "Frame destroyed while running");

        Phase_.store(Phase::Destroyed, std::memory_order_seq_cst);

        // Drain adds so every entry reaches Destroy, then free all callables (the
        // Destroy thunk runs in the caller's module, matching its allocation).
        ApplyPendingCallbacks();

        for (CallbackEntry& E : Callbacks)
        {
            if (E.Fn.Destroy != nullptr)
            {
                E.Fn.Destroy(E.Fn.Self);
            }
        }
        Callbacks.clear();
    }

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
        // Id assigned here so the caller holds it before the table change is applied.
        const std::uint64_t Id = NextCallbackId.fetch_add(1, std::memory_order_relaxed);

        PendingCallbacks.enqueue([this, Id, Cb]() {
            Callbacks.push_back(CallbackEntry{ Id, Cb, true });
        });

        // Published now (not in the closure) so the driver wakes for this frame;
        // the advancer recomputes the exact count after draining changes.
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
                // Copy out before erase: Destroy frees the caller's block.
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

    void Frame::ApplyPendingCallbacks() noexcept
    {
        std::move_only_function<void()> Change;
        while (PendingCallbacks.try_dequeue(Change))
        {
            Change();
            Change = nullptr;
        }
    }

    void Frame::AddWaiter(Waiter* W) noexcept
    {
        if (W == nullptr)
        {
            return;
        }

        // Assert text meaning: awaiting a frame whose destructor has started - the
        // awaiter outlived the frame's ownership contract.
        assert(CurrentPhase() != Phase::Destroyed && "AddWaiter on a destroyed frame");

        // Stopped/stopping: no advance will ever read this waiter -> complete stopped now.
        if (CurrentPhase() != Phase::Running)
        {
            if (W->CompleteStopped != nullptr)
            {
                W->CompleteStopped(W);
            }
            return;
        }

        PendingWaiters.enqueue(W);

        // Handshake vs Stop (enqueue-then-look pairs with set-then-drain; both sides
        // seq_cst). A stop landing between the check and the enqueue strands the
        // waiter -> steal the whole queue back and complete it stopped. Each element
        // has exactly one consumer, so racing {this path, Stop, Advance} never
        // double-wake.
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
        // Assert text meaning: advancing after ~Frame marked Destroyed - a stale
        // raw pointer outlived the shared_ptr ownership contract.
        assert(CurrentPhase() != Phase::Destroyed && "Frame::Advance on a destroyed frame");

        DeltaSeconds.store(Dt, std::memory_order_relaxed);
        LastAdvanceTimeRep.store(std::chrono::steady_clock::now().time_since_epoch().count(),
                                 std::memory_order_release);
        FrameCount.fetch_add(1, std::memory_order_relaxed);

        // 1) Collect-then-dispatch: waiters registered during dispatch (a resumed
        //    coroutine re-awaits Next) land in the NEXT advance, so one await spans
        //    one frame. Main-hosted resumes inline here; pool-hosted posts to the pool.
        Waiter* W = nullptr;
        BatchScratch.clear();
        while (PendingWaiters.try_dequeue(W))
        {
            if (W != nullptr)
            {
                BatchScratch.push_back(W);
            }
        }
        for (Waiter* It : BatchScratch)
        {
            DispatchWaiter(It);
        }

        // 2) Callbacks: drain posted changes (advancer owns the table), then invoke.
        ApplyPendingCallbacks();
        for (CallbackEntry& E : Callbacks)
        {
            if (E.Enabled && E.Fn.Invoke != nullptr)
            {
                E.Fn.Invoke(E.Fn.Self, DeltaSeconds);
            }
        }
    }

    // Pool frame driver entry: advance with the real elapsed time since the last one.
    void Frame::AdvanceAuto()
    {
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

    // Next arm delay on the Period grid: advance deadline by Period; if already due
    // (worker/queue stall), run now and resync - never burst-catch-up. Advancer only.
    std::chrono::steady_clock::duration Frame::DelayToNextAdvance(
        std::chrono::steady_clock::duration Period) noexcept
    {
        const auto Now = std::chrono::steady_clock::now();

        if (NextDeadlineTime == std::chrono::steady_clock::time_point{})
        {
            NextDeadlineTime = Now;
        }
        NextDeadlineTime += Period;

        auto Remaining = NextDeadlineTime - Now;
        const auto Zero = std::chrono::steady_clock::duration::zero();
        if (Remaining <= Zero)
        {
            NextDeadlineTime = Now;
            Remaining = Zero;
        }
        return Remaining;
    }

    // Pool-hosted: post to the pool (advance thread may be a different worker).
    // Main-hosted: resume the waiter inline - Advance already runs on the main thread,
    // so the coroutine continues there without touching the MainScheduler queue.
    void Frame::DispatchWaiter(Waiter* W) noexcept
    {
        if (Dispatch != nullptr)
        {
            Dispatch(DispatchCtx, W);
            return;
        }

        W->Run();
    }

    // Driver wakeup predicate (driver thread, not the advancer): approximate queue
    // size + enabled count. Must not touch Callbacks (advancer-owned).
    bool Frame::HasWork() noexcept
    {
        return PendingWaiters.size_approx() > 0
            || EnabledCallbackCount.load(std::memory_order_relaxed) > 0;
    }

    void Frame::Stop()
    {
        // Assert text meaning: Stop after ~Frame marked Destroyed - released owner
        // reference still in use.
        assert(CurrentPhase() != Phase::Destroyed && "Frame::Stop on a destroyed frame");

        // seq_cst store then drain: pairs with AddWaiter's enqueue-then-look, so a
        // waiter is woken by exactly one of {this drain, an advance}. Idempotent.
        Phase expected = Phase::Running;
        Phase_.compare_exchange_strong(expected, Phase::Stopping,
                                       std::memory_order_seq_cst, std::memory_order_acquire);

        Waiter* W = nullptr;
        while (PendingWaiters.try_dequeue(W))
        {
            if (W != nullptr && W->CompleteStopped != nullptr)
            {
                W->CompleteStopped(W);
            }
        }

        Phase_.store(Phase::Stopped, std::memory_order_release);
    }

}
