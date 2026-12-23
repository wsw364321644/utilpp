#include <Exec/Runtime.h>
#include <Exec/Frame.h>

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

    // One frame on the main thread: advance the frame (waiters resume inline, callbacks
    // run), then pump queued main-scheduler work with MainPumpBudget (unbounded when
    // budget==0). No-op unless started and still Running.
    void Runtime::Tick(float DeltaSeconds)
    {
        if (!IsStarted() || State.load(std::memory_order_acquire) != ShutState::Running)
        {
            return;
        }

        FrameState->Advance(DeltaSeconds);

        if (Cfg.MainPumpBudget.count() > 0)
        {
            MainLoop.PumpFor(Cfg.MainPumpBudget);
        }
        else
        {
            MainLoop.Pump();
        }
    }

    // Host-driven single frame, paced to FpsTarget (GetDeltaToNow is read-only, so
    // calls faster than the target are cheap no-ops).
    void Runtime::RunOneFrame() noexcept
    {
        if (!IsStarted() || State.load(std::memory_order_acquire) != ShutState::Running)
        {
            return;
        }

        if (OneFrameClock.GetDeltaToNow<std::chrono::steady_clock::duration>() < OneFrameInterval)
        {
            return;
        }
        const float Dt = std::chrono::duration<float>(OneFrameClock.Tick()).count();
        Tick(Dt);
    }

    namespace
    {
        // Pool-frame waiter hand-off: resume the coroutine on a pool worker.
        void DispatchToPool(void* Ctx, utilpp::Frame::Waiter* W) noexcept
        {
            auto& Pool = *static_cast<utilpp::PoolScheduler*>(Ctx);
            ::exec::start_detached(
                stdexec::just() | stdexec::continues_on(Pool)
                | stdexec::then([W]() noexcept { W->Run(); }));
        }
    }

    utilpp::Frame& Runtime::Frame(FrameKind Kind)
    {
        AssertStarted();

        switch (Kind)
        {
        case FrameKind::Main:
            return *FrameState;
        case FrameKind::Io:
            return PoolFrame(FrameKind::Io);
        case FrameKind::Cpu:
            return PoolFrame(FrameKind::Cpu);
        }

        return *FrameState;
    }

    // Pool frames are created on first use (shared_ptr; the driver loop below holds one
    // reference for the lifetime of its chain).
    utilpp::Frame& Runtime::PoolFrame(FrameKind Kind)
    {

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

    // Shutdown step: wait until no pool-frame driver job is mid-handshake. Driver jobs
    // can run callbacks that re-enter the runtime, so a CV wait (not a producer spin)
    // is required; 1s heartbeats log if it never clears.
    void Runtime::WaitForDriversToIdle() noexcept
    {
        std::unique_lock<std::mutex> Lock(DriverMtx);
        struct Registered
        {
            Runtime* Self;
            ~Registered()
            {

                Self->DriverWaiting.store(false, std::memory_order_seq_cst);
            }
        } Guard{ this };

        DriverWaiting.store(true, std::memory_order_seq_cst);

        auto drained = [this] { return DriverInFlight.load(std::memory_order_acquire) == 0; };

        auto now = std::chrono::steady_clock::now();
        auto nextHeartbeat = now + std::chrono::seconds{ 1 };
        while (!drained())
        {
            DriverCv.wait_until(Lock, nextHeartbeat, drained);
            now = std::chrono::steady_clock::now();
            if (drained())
            {
                break;
            }
            if (now >= nextHeartbeat)
            {
                SIMPLELOG_LOGGER_WARN("exec",
                                      "Runtime: waiting for the pool-frame driver handshake ({} in flight)",
                                      DriverInFlight.load(std::memory_order_acquire));
                nextHeartbeat = now + std::chrono::seconds{ 1 };
            }
        }
    }

    // Driver chain for a pool frame: timer fires -> +1 in-flight (timer thread) ->
    // continues_on(pool): advance the frame if it has work -> re-arm the next tick
    // -> -1 in-flight on scope exit (notify the Shutdown waiter on the last one).
    // Stops re-arming once the frame or the runtime is not Running.
    void Runtime::SchedulePoolFrameAdvance(std::shared_ptr<utilpp::Frame> F,
                                            PoolScheduler Pool,
                                            std::chrono::steady_clock::duration Period)
    {
        auto* Self = this;

        if (TimerCtx == nullptr || State.load(std::memory_order_acquire) != ShutState::Running)
        {
            return;
        }

        const auto Delay = F->DelayToNextAdvance(Period);

        ::exec::start_detached(
            ::exec::schedule_after(TimerCtx->get_scheduler(),
                                   std::chrono::duration_cast<TimedScheduler::duration>(Delay))
            | stdexec::then([Self]() noexcept {
                  Self->DriverInFlight.fetch_add(1, std::memory_order_acq_rel);
              })
            | stdexec::continues_on(Pool)
            | stdexec::then([Self, F, Pool, Period]() noexcept {

                    struct Released
                    {
                        Runtime* Owner;
                         ~Released()
                         {
                             if (Owner->DriverInFlight.fetch_sub(1, std::memory_order_acq_rel) == 1
                                && Owner->DriverWaiting.load(std::memory_order_seq_cst))
                           {

                               std::lock_guard<std::mutex> Lock(Owner->DriverMtx);
                               Owner->DriverCv.notify_all();
                           }
                       }
                   } Release{ Self };

                  if (F->IsStopped() || Self->State.load(std::memory_order_acquire) != ShutState::Running)
                  {
                      return;
                  }

                  if (F->HasWork())
                  {
                      F->AdvanceAuto();
                  }

                  Self->SchedulePoolFrameAdvance(F, Pool, Period);
              }));
    }

}
