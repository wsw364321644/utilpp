#include <Exec/Runtime.h>
#include <Exec/Frame.h>
#include <Exec/Diag.h>

#include "ThreadNaming.h"

#include <exec/start_detached.hpp>
#include <stdexec/execution.hpp>

#include <LoggerHelper.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>

namespace utilpp
{
    // -------------------------------------------------------------------------
    // Per-frame drive
    // -------------------------------------------------------------------------
    void Runtime::Tick(float DeltaSeconds)
    {
        if (!IsStarted() || ShuttingDown.load(std::memory_order_acquire))
        {
            return;
        }

        // Order matters: advance the frame first (wakes last frame's waiters), then
        // pump, so this frame's new NextFrame waiters are not woken in the same frame.
        FrameState->Advance(DeltaSeconds);

        std::size_t Executed = 0;
        if (Cfg.MainPumpBudget.count() > 0)
        {
            Executed = MainLoop.PumpFor(Cfg.MainPumpBudget);
            if (!MainLoop.IsEmpty())
            {
                DiagState->RecordPumpBudgetExceeded(Executed);
            }
        }
        else
        {
            Executed = MainLoop.Pump();
        }

        DiagState->RecordFrame(DeltaSeconds, MainLoop.GetDepth());
    }

    // -------------------------------------------------------------------------
    // Pool-hosted frames
    //
    // A pool frame is driven by the runtime: the timer arms the next advance and
    // the advance itself runs on a worker of the pool, so the frame's callbacks
    // and its awaited continuations live on that pool.
    // -------------------------------------------------------------------------
    namespace
    {
        // Resume a frame waiter on a thread pool: the waiter is scheduled onto
        // the pool, so the awaiting coroutine continues on one of its workers.
        void DispatchToPool(void* Ctx, utilpp::Frame::Waiter* W) noexcept
        {
            auto& Pool = *static_cast<utilpp::PoolScheduler*>(Ctx);
            ::exec::start_detached(
                stdexec::just() | stdexec::continues_on(Pool)
                | stdexec::then([W]() noexcept { W->Run(); }));
        }
    }  // namespace

    utilpp::Frame& Runtime::Frame(FrameKind Kind)
    {
        AssertStarted();

        // The main frame exists once Init() has returned: it is driven by the
        // host. The pool frames are created on first use - their driver is a
        // perpetual "timer -> pool" transfer, and a runtime that does not need
        // one should not pay for it.
        switch (Kind)
        {
        case FrameKind::Main:
            return *FrameState;
        case FrameKind::Io:
            return PoolFrame(FrameKind::Io);
        case FrameKind::Cpu:
            return PoolFrame(FrameKind::Cpu);
        }

        return *FrameState;   // unreachable: the enum has no other values
    }

    utilpp::Frame& Runtime::PoolFrame(FrameKind Kind)
    {
        // Created on first use, under a lock: two threads asking for the same
        // pool frame must get the same one, and its driver must be armed once.
        std::lock_guard<std::mutex> Lock(PoolFrameMtx);
        std::shared_ptr<utilpp::Frame>& Slot =
            (Kind == FrameKind::Io) ? IoFrameState : CpuFrameState;
        if (!Slot)
        {
            Slot = CreatePoolFrame(Kind);
        }
        return *Slot;
    }

    std::shared_ptr<utilpp::Frame> Runtime::CreatePoolFrame(FrameKind Kind)
    {
        const std::chrono::milliseconds Period =
            (Kind == FrameKind::Io) ? Cfg.IoFramePeriod : Cfg.CpuFramePeriod;

        auto Created = std::shared_ptr<utilpp::Frame>(new utilpp::Frame(*this));

        // The dispatch context must outlive this call, so it points at the
        // Runtime's member - not at a local copy of the scheduler handle.
        PoolScheduler* PoolCtx =
            (Kind == FrameKind::Io) ? &*IoFrameSched : &*CpuFrameSched;
        Created->SetPoolDispatch(&DispatchToPool, PoolCtx);
        SchedulePoolFrameAdvance(Created, *PoolCtx, Period);
        return Created;
    }

    void Runtime::StopPoolFrames() noexcept
    {
        if (IoFrameState)
        {
            IoFrameState->Stop();
        }
        if (CpuFrameState)
        {
            CpuFrameState->Stop();
        }
    }

    bool Runtime::WaitForDriversToIdle(std::chrono::milliseconds Budget) noexcept
    {
        const bool forever = Budget.count() <= 0;
        // For the unbounded caller the deadline is never consulted (only nextHeartbeat
        // drives the wait), so it is a far-but-non-overflowing sentinel.
        const auto Deadline = forever
            ? std::chrono::steady_clock::now() + std::chrono::hours{ 24 * 365 }
            : std::chrono::steady_clock::now() + std::chrono::steady_clock::duration(Budget);

        std::unique_lock<std::mutex> Lock(DriverMtx);
        struct Registered
        {
            Runtime* Self;
            ~Registered()
            {
                // No lock here: this runs while the unique_lock above still owns
                // DriverMtx, and locking it again on the same thread is a deadlock.
                // A notify that races this store is merely spurious - the waiter is
                // leaving anyway.
                Self->DriverWaiting.store(false, std::memory_order_seq_cst);
            }
        } Guard{ this };

        // Set under the lock, so a body reaching zero either sees the flag (and
        // notifies, blocked on the same lock until this thread is asleep) or the
        // predicate below already reads the zero.
        DriverWaiting.store(true, std::memory_order_seq_cst);

        auto drained = [this] { return DriverInFlight.load(std::memory_order_acquire) == 0; };

        // Re-check on every wake (the notify), and on a bounded tick so a wake-up that
        // races the DriverWaiting store (the notifier read it as false just before this
        // set it) costs at most one tick instead of hanging. The tick is a heartbeat for
        // the log, not a poll loop - the normal exit is a notify. For a bounded caller the
        // deadline is a hard stop: a hop that never completes must not hang the caller.
        auto now = std::chrono::steady_clock::now();
        auto nextHeartbeat = now + std::chrono::seconds{ 1 };
        while (!drained())
        {
            auto wake = nextHeartbeat;
            if (!forever && Deadline < wake)
            {
                wake = Deadline;
            }
            DriverCv.wait_until(Lock, wake, drained);
            now = std::chrono::steady_clock::now();

            if (drained())
            {
                break;
            }
            if (!forever && now >= Deadline)
            {
                return false;   // budget expired with a hop still in flight
            }
            if (now >= nextHeartbeat)
            {
                SIMPLELOG_LOGGER_WARN("exec",
                                      "Runtime: waiting for the pool-frame driver handshake ({} in flight)",
                                      DriverInFlight.load(std::memory_order_acquire));
                nextHeartbeat = now + std::chrono::seconds{ 1 };
            }
        }
        return true;
    }

    void Runtime::SchedulePoolFrameAdvance(std::shared_ptr<utilpp::Frame> F,
                                            PoolScheduler Pool,
                                            std::chrono::steady_clock::duration Period)
    {
        auto* Self = this;

        // Never arm into a timer context that is gone, and never arm while the
        // runtime is shutting down: this is the only place the chain can extend
        // its own lifetime past a stop request.
        if (TimerCtx == nullptr || ShuttingDown.load(std::memory_order_acquire))
        {
            return;
        }

        // Wait for what is left of the period: the time the previous advance
        // already consumed is subtracted, so the cadence stays fixed instead of
        // drifting by the work time of every advance.
        const auto Delay = F->DelayToNextAdvance(Period);

        // The timer context is used directly, not the Timer() accessor: the
        // driver is armed during Init(), before the runtime is marked started.
        //
        // The chain is deliberately NOT spawned into the runtime's scope: it
        // re-arms itself, so it would keep the scope from ever draining.
        // exec::start_detached is the only option for a self-perpetuating chain.
        //
        // The driver handshake brackets the transfer: incremented on the timer
        // thread BEFORE the enqueue into the pool happens, decremented on the pool
        // worker when that body LEAVES - after the re-arm, which is itself an
        // enqueue into the pool's bookkeeping. Shutdown drains this counter and
        // only then destroys the timer context, so no arm or enqueue can be in
        // flight while the context or a pool destructor runs.
        ::exec::start_detached(
            ::exec::schedule_after(TimerCtx->get_scheduler(),
                                   std::chrono::duration_cast<TimedScheduler::duration>(Delay))
            | stdexec::then([Self]() noexcept {
                  Self->DbgHopArmed.fetch_add(1, std::memory_order_relaxed);
                  Self->DriverInFlight.fetch_add(1, std::memory_order_acq_rel);
              })
            | stdexec::continues_on(Pool)
            | stdexec::then([Self, F, Pool, Period]() noexcept {
                  Self->DbgHopEnter.fetch_add(1, std::memory_order_relaxed);
                   // The handshake is released when this body LEAVES, not on entry:
                   // the last statement re-arms the timer, and arming touches the
                   // timer context. Releasing at the entry left that step
                   // unaccounted, so Shutdown could destroy the context while a
                   // worker was still arming into it (use-after-free, and the
                   // crash lands in std::thread::get_id inside the context).
                    struct Released
                    {
                        Runtime* Owner;
                         ~Released()
                         {
                             Owner->DbgHopLeft.fetch_add(1, std::memory_order_relaxed);
                             if (Owner->DriverInFlight.fetch_sub(1, std::memory_order_acq_rel) == 1
                                && Owner->DriverWaiting.load(std::memory_order_seq_cst))
                           {
                               // Only on the way to zero, and only while somebody waits:
                               // taking the lock is what keeps the waiter from missing the
                               // wake-up between its predicate check and its sleep.
                               std::lock_guard<std::mutex> Lock(Owner->DriverMtx);
                               Owner->DriverCv.notify_all();
                           }
                       }
                   } Release{ Self };

                  if (F->IsStopped() || Self->ShuttingDown.load(std::memory_order_acquire))
                  {
                      return;   // frame stopped, or the runtime is going away: no re-arm
                  }

                  // Idle frames are skipped: no callback to run, no waiter to
                  // wake. The tick itself is all an unused pool frame costs.
                  //
                  // No try/catch here on purpose. Frame callbacks are rejected at
                  // compile time unless noexcept (Frame::AddCallback), so a user
                  // callback cannot throw across the Invoke thunk; a throw from
                  // anywhere else in Advance is an unexpected defect, and this body
                  // is noexcept - letting it reach crashpad (a minidump) is the
                  // documented policy, not swallowing it into a log line that reads
                  // as handled (DEVELOPMENT_GUIDELINES 7.1).
                  if (F->HasWork())
                  {
                      F->AdvanceAuto();
                  }

                  Self->SchedulePoolFrameAdvance(F, Pool, Period);
              }));
    }


}  // namespace utilpp
