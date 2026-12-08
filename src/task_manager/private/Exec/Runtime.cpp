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
    // Singleton
    //
    // The instance lives in the utilpp singleton helper (simple_utilpp_header /
    // singleton.h) and is created on first access. Only this translation unit
    // touches the helper storage, so the process has exactly one instance even
    // though the header is also compiled into consumer modules.
    // -------------------------------------------------------------------------

    Runtime& Runtime::Get() noexcept
    {
        return *TClassSingletonHelper<Runtime>::GetClassSingleton();
    }

    bool Runtime::IsInitialized() noexcept
    {
        const auto Ptr = TClassSingletonHelper<Runtime>::AtomicPtr.load(std::memory_order_acquire);
        return Ptr != nullptr && Ptr->IsStarted();
    }

    // -------------------------------------------------------------------------
    // Start
    // -------------------------------------------------------------------------
    Runtime& Runtime::Init(const RuntimeConfig& Config)
    {
        assert(!IsStarted() && "Runtime::Init called twice");
        if (IsStarted())
        {
            return *this;
        }

        Cfg = Config;

        // The pools are created with a no-op deleter (PoolDeleter): they are
        // never destroyed, see the note on the members.
        IoPool.reset(new ThreadPool(Cfg.IoThreads, Cfg.PoolParams));
        CpuPool.reset(new ThreadPool(
            Cfg.CpuThreads == 0
                ? static_cast<std::uint32_t>(std::thread::hardware_concurrency())
                : Cfg.CpuThreads,
            Cfg.PoolParams));
        TimerCtx = std::make_unique<::exec::timed_thread_context>();

        // Captured for the pool-hosted frames: the dispatch context points at
        // them, so they must stay alive as long as the frames do.
        IoFrameSched = IoPool->get_scheduler();
        CpuFrameSched = CpuPool->get_scheduler();

        // Diag before Frame: Frame::Advance calls Diag::AssertMainThread.
        DiagState.reset(new utilpp::Diag());

        FrameState.reset(new utilpp::Frame(*this));

        // Pool frames are created on demand (Runtime::Frame(FrameKind::Io)), not
        // here: a pool frame's driver is a perpetual "timer -> pool" transfer,
        // and the pool's enqueue path creates and destroys vector iterators. Two
        // threads doing that at the same time corrupt MSVC's process-global
        // checked-iterator list, which surfaces much later as
        // "ITERATOR LIST CORRUPTED!". A runtime that does not use a pool frame
        // does not pay for that.
        TaskScope = std::make_unique<AsyncScope>();

        // Bind main thread: record id and Diag name "Main".
        MainLoop.BindCurrentThreadAsMain();
        DiagState->BindCurrentThread("Main");

        Started.store(true, std::memory_order_release);

        NamePoolThreads();

        SIMPLELOG_LOGGER_INFO("exec",
                              "Runtime initialized: IO={} CPU={} timer=1 nameThreads={}",
                              IoPool->available_parallelism(),
                              CpuPool->available_parallelism(),
                              Cfg.NameThreads);

        return *this;
    }

    // -------------------------------------------------------------------------
    // Construction / destruction
    // -------------------------------------------------------------------------
    Runtime::Runtime() = default;

    Runtime::~Runtime()
    {
        // Full teardown, in the same order as Shutdown(): this covers the case
        // where Shutdown() was never called. Every step is a no-op when
        // Shutdown() already ran (the members are empty then).
        //
        // The pools ARE destroyed here - but only after every producer is gone:
        // frames stopped and their waiters woken, the task scope released while
        // the pools are alive, the timer thread joined (armed timers complete
        // with set_stopped), and the driver handshake drained. Destroying a
        // static_thread_pool while an outside thread may still enqueue into it
        // is a use-after-free (the destructor only joins the pool's own
        // workers), which is why the order matters.
        StopPoolFrames();
        IoFrameState.reset();
        CpuFrameState.reset();
        IoFrameSched.reset();
        CpuFrameSched.reset();

        if (FrameState)
        {
            FrameState.reset();          // Frame dtor: Stop()
        }

        if (TaskScope)
        {
            TaskScope.reset();           // exit cleanups run while pools are alive
        }

        {
            // Same order as Shutdown(): no driver may arm a timer into a context
            // that is about to die.
            const auto DrainDeadline = std::chrono::steady_clock::now() + Cfg.ShutdownTimeout;
            while (DriverInFlight.load(std::memory_order_acquire) > 0
                   && std::chrono::steady_clock::now() < DrainDeadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }

        if (TimerCtx)
        {
            TimerCtx.reset();            // joins the timer thread
        }

        IoPool.reset();                  // joins the workers, frees the bookkeeping
        CpuPool.reset();

        {
            std::lock_guard<std::mutex> Lock(SerialMtx);
            Serials.clear();             // single_thread_context dtor: finish() + join()
        }

        MainLoop.RequestStop();
    }

    // -------------------------------------------------------------------------
    // Thread naming
    //
    // static_thread_pool exposes no handle, so naming is done by running a sentinel
    // task pinned to each thread (get_scheduler_on_thread). sync_wait ensures naming
    // completes before Init returns.
    // -------------------------------------------------------------------------
    void Runtime::NamePoolThreads()
    {
        if (!Cfg.NameThreads)
        {
            return;
        }

        auto NamePool = [this](ThreadPool& Pool, std::string_view Tag) {
            const std::uint32_t N = Pool.available_parallelism();
            const std::string TagStr(Tag);
            const std::wstring Prefix = Cfg.ThreadNamePrefix;

            for (std::uint32_t i = 0; i < N; ++i)
            {
                auto Snd = stdexec::starts_on(Pool.get_scheduler_on_thread(i), stdexec::just())
                         | stdexec::then([Prefix, TagStr, i]() {
                               detail::NameCurrentThreadOnce(Prefix, TagStr, i);
                           });
                // just() never set_error, so sync_wait does not throw.
                (void)stdexec::sync_wait(std::move(Snd));
            }
        };

        NamePool(*IoPool, "IO");
        NamePool(*CpuPool, "CPU");
    }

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
        // thread BEFORE the enqueue into the pool happens, decremented on the
        // pool worker once the transfer (and its enqueue into the pool's
        // bookkeeping) has completed. Shutdown joins the timer thread and then
        // drains this counter, so no enqueue can be in flight while a pool
        // destructor runs.
        ::exec::start_detached(
            ::exec::schedule_after(TimerCtx->get_scheduler(),
                                   std::chrono::duration_cast<TimedScheduler::duration>(Delay))
            | stdexec::then([Self]() noexcept {
                  Self->DriverInFlight.fetch_add(1, std::memory_order_acq_rel);
              })
            | stdexec::continues_on(Pool)
            | stdexec::then([Self, F, Pool, Period]() noexcept {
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
                          Owner->DriverInFlight.fetch_sub(1, std::memory_order_acq_rel);
                      }
                  } Release{ Self };

                  if (F->IsStopped() || Self->ShuttingDown.load(std::memory_order_acquire))
                  {
                      return;   // frame stopped, or the runtime is going away: no re-arm
                  }

                  // Idle frames are skipped: no callback to run, no waiter to
                  // wake. The tick itself is all an unused pool frame costs.
                  if (F->HasWork())
                  {
                      try
                      {
                          F->AdvanceAuto();
                      }
                      catch (const std::exception& E)
                      {
                          SIMPLELOG_LOGGER_ERROR("exec", "pool frame callback threw: {}", E.what());
                      }
                      catch (...)
                      {
                          SIMPLELOG_LOGGER_ERROR("exec", "pool frame callback threw an unknown exception");
                      }
                  }

                  Self->SchedulePoolFrameAdvance(F, Pool, Period);
              }));
    }

    // -------------------------------------------------------------------------
    // Named serial streams
    // -------------------------------------------------------------------------
    SerialScheduler Runtime::Serial(std::string_view Name)
    {
        AssertStarted();

        std::string Key(Name);

        std::lock_guard<std::mutex> Lock(SerialMtx);
        auto It = Serials.find(Key);
        if (It == Serials.end())
        {
            // single_thread_context is non-movable; hold via unique_ptr.
            auto Ctx = std::make_unique<SerialContext>();
            It = Serials.emplace(std::move(Key), std::move(Ctx)).first;
        }
        return It->second->get_scheduler();
    }

    void Runtime::ReleaseSerial(std::string_view Name)
    {
        std::lock_guard<std::mutex> Lock(SerialMtx);
        auto It = Serials.find(std::string(Name));
        if (It != Serials.end())
        {
            // Destroying single_thread_context calls finish() + join() on its thread.
            Serials.erase(It);
        }
    }

    // -------------------------------------------------------------------------
    // Ordered shutdown
    //
    // 1. stop the frame signal (waiters get set_stopped)
    // 2. broadcast stop (cooperative; running synchronous code is not interrupted)
    // 3. pump main thread + poll the scope-drained flag until timeout
    // 4. on timeout report abandoned tasks, never hang
    //
    // Does not use sync_wait(on_empty()): that cannot also pump the main thread, so
    // tasks awaiting a main-thread continuation would deadlock. Instead observe
    // when_empty via start_detached and a heap flag (safe even if this returns early).
    // -------------------------------------------------------------------------
    void Runtime::Shutdown()
    {
        const auto Ptr = TClassSingletonHelper<Runtime>::AtomicPtr.load(std::memory_order_acquire);
        if (!Ptr)
        {
            return;
        }

        Runtime& Self = *Ptr;
        if (!Self.IsStarted())
        {
            return;
        }

        // Idempotent: shutdown runs once.
        if (Self.ShuttingDown.exchange(true, std::memory_order_acq_rel))
        {
            return;
        }

        // 1. stop the frame signal
        if (Self.FrameState)
        {
            Self.FrameState->Stop();
        }

        // Pool frames: stop them too, so their drivers do not re-arm and their
        // waiters are woken with set_stopped.
        Self.StopPoolFrames();

        // 2. Ask the tasks to stop - but keep every execution resource alive.
        //
        //    The order matters: a task that is still draining will have its
        //    continuation scheduled onto a pool (or onto the main scheduler)
        //    by the very act of resuming. Stopping the pools first leaves
        //    stdexec's static_thread_pool scheduling onto a pool that is going
        //    away, which corrupts the pool's internal state (it shows up much
        //    later, as a wild write in ~static_thread_pool). Likewise, a
        //    stopped MainScheduler cannot run the continuations the drain is
        //    waiting for, so the tasks would never finish.
        Self.TaskScope->request_stop();

        // 3. observe scope drain; start_detached is not counted, so it won't self-block
        auto EmptyFlag = std::make_shared<std::atomic_bool>(false);
        ::exec::start_detached(
            Self.TaskScope->when_empty(stdexec::just())
            | stdexec::then([EmptyFlag]() noexcept {
                  EmptyFlag->store(true, std::memory_order_release);
              }));

        const auto Deadline = std::chrono::steady_clock::now() + Self.Cfg.ShutdownTimeout;
        while (!EmptyFlag->load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() < Deadline)
        {
            // Pump so main-scheduled coroutine continuations can finish.
            Self.MainLoop.Pump();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        // 5. Destroy the task scope. This releases every task's coroutine frame,
        //    and with it exec::task's exit cleanup (at_coroutine_exit), which
        //    schedules back onto the pool. The pool must still be alive for
        //    that, and its workers must still be running - which is why the
        //    pools are not stopped in Shutdown().
        Self.TaskScope.reset();

        // 6. Let every in-flight driver body finish, then stop the timer context.
        //    The order is the fix: a driver that is inside its body may still be
        //    about to arm a timer, and arming touches the context. Draining first
        //    means the last arm has happened (or was refused by the shutting-down
        //    flag) before the context dies. The frames were stopped in step 1, so
        //    at most one body per pool frame is pending.
        {
            const auto DrainDeadline = std::chrono::steady_clock::now() + Self.Cfg.ShutdownTimeout;
            while (Self.DriverInFlight.load(std::memory_order_acquire) > 0
                   && std::chrono::steady_clock::now() < DrainDeadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (Self.DriverInFlight.load(std::memory_order_acquire) > 0)
            {
                SIMPLELOG_LOGGER_WARN("exec",
                                      "Runtime::Shutdown: driver handshake did not drain ({})",
                                      Self.DriverInFlight.load(std::memory_order_acquire));
            }
        }

        // Its destructor is the only public way to stop the timer thread: the armed
        // timers complete with set_stopped instead of firing, so no timer
        // completion can transfer onto a pool that is about to go away.
        Self.TimerCtx.reset();

        // 7. Now that no producer can reach the pools any more, destroy them.
        //    Every producer is accounted for:
        //      - the pool-frame drivers: stopped in step 1, and their armed
        //        timers are cancelled in step 6;
        //      - the tasks' exit cleanups: run in step 5, while the pools are
        //        alive;
        //      - anything else holding a PoolScheduler: the runtime is shut
        //        down, so there is nothing left to schedule.
        // 7. Destroy the pools. Nothing can enqueue into them any more: the driver
        //    bodies were drained and the frames stopped in step 1, the timer
        //    thread was joined in step 6, and the tasks' exit cleanups ran in
        //    step 5 while the pools were alive.
        // The pool-frame dispatch contexts point into the pools; release them
        // before the pools die.
        Self.IoFrameSched.reset();
        Self.CpuFrameSched.reset();

        // static_thread_pool's destructor joins its own workers and frees its
        // bookkeeping. Every external producer is accounted for at this point:
        //   - the pool-frame drivers: stopped in step 1, armed timers cancelled
        //     in step 6, transfers bracketed by the handshake and drained above;
        //   - the tasks' exit cleanups: ran in step 5, while the pools were
        //     alive;
        //   - anything else holding a PoolScheduler: the runtime is shut down,
        //     so there is nothing left to schedule.
        Self.IoPool.reset();
        Self.CpuPool.reset();
        Self.MainLoop.RequestStop();


        // 4. timeout report
        if (!EmptyFlag->load(std::memory_order_acquire))
        {
            SIMPLELOG_LOGGER_WARN("exec",
                                  "Runtime::Shutdown timed out after {}ms; some detached tasks "
                                  "did not finish and will be abandoned",
                                  static_cast<long long>(Self.Cfg.ShutdownTimeout.count()));
        }
        else
        {
            SIMPLELOG_LOGGER_INFO("exec", "Runtime::Shutdown completed cleanly");
        }

        // The instance itself is destroyed at process exit via the singleton
        // (pools/timer join then). Not reset here, so later Get() calls stay valid.
    }

}  // namespace utilpp
