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
#if UTILPP_EXEC_POOL_ASIO
        // exec::asio::asio_thread_pool takes a thread count only - there is no
        // bwos_params (no queue sizing) and no per-thread scheduler handle.
        IoPool.reset(new ThreadPool(Cfg.IoThreads));
        CpuPool.reset(new ThreadPool(
            Cfg.CpuThreads == 0
                ? static_cast<std::uint32_t>(std::thread::hardware_concurrency())
                : Cfg.CpuThreads));
#else
        IoPool.reset(new ThreadPool(Cfg.IoThreads, Cfg.PoolParams));
        CpuPool.reset(new ThreadPool(
            Cfg.CpuThreads == 0
                ? static_cast<std::uint32_t>(std::thread::hardware_concurrency())
                : Cfg.CpuThreads,
            Cfg.PoolParams));
#endif
        TimerCtx = std::make_unique<::exec::timed_thread_context>();

        // Captured for the pool-hosted frames: the dispatch context points at
        // them, so they must stay alive as long as the frames do.
        IoFrameSched = IoPool->get_scheduler();
        CpuFrameSched = CpuPool->get_scheduler();

        // Diag before Frame: Frame::Advance calls Diag::AssertMainThread.
        DiagState.reset(new utilpp::Diag());

        FrameState.reset(new utilpp::Frame(*this));

        // Pool frames are created on demand (Runtime::Frame(FrameKind::Io)), not
        // here: a pool frame's driver is a perpetual *timer → pool* transfer that
        // runs whether or not anything uses the frame, so creating them eagerly
        // would hand every runtime two background transfers per period. The
        // lifetime reason is secondary but real: each extra driver is one more
        // external producer that Shutdown() has to drain before the pools may be
        // destroyed. Regression case: exec_smoke (16).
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
        // the pools are alive, the driver handshake drained, the timer thread
        // joined (armed timers complete with set_stopped), then the pool
        // dispatch contexts released, then the pools. Destroying a pool while an
        // outside thread may still enqueue into it is a use-after-free (the
        // destructor only joins the pool's own workers), and so is destroying the
        // scheduler a driver's dispatch context points at while that driver is
        // still inside a tick body - which is why the schedulers outlive the
        // handshake wait below.
        // Reuse Shutdown's precondition, not just its order. Shutdown sets ShuttingDown
        // before it drains the handshake; that flag is what makes SchedulePoolFrameAdvance
        // refuse to re-arm, so the in-flight tick body is the last one and the count can
        // reach zero. Without it, a driver body that entered before the frames were
        // stopped re-arms, and WaitForDriversToIdle - which now waits indefinitely, by
        // design - never returns. (This is the never-called-Shutdown() path.)
        ShuttingDown.store(true, std::memory_order_seq_cst);

        // Same producer-window close as Shutdown: no caller may sit between its guard and
        // its use of TaskScope / pools when we start freeing them.
        const bool producersIdle = WaitProducersIdle(Cfg.ShutdownTimeout);

        StopPoolFrames();
        IoFrameState.reset();
        CpuFrameState.reset();

        if (FrameState)
        {
            FrameState.reset();          // Frame dtor: Stop()
        }

        if (TaskScope)
        {
            if (producersIdle)
            {
                TaskScope.reset();       // exit cleanups run while pools are alive
            }
            else
            {
                TaskScope.release();     // a producer may still be spawning into it
            }
        }

        // No driver may arm a timer into a context that is about to die, and no driver
        // may dispatch through a scheduler that is about to die. This fallback path (the
        // app never called Shutdown) waits BOUNDED: unlike Shutdown it has not drained a
        // stopped scope, so a hop can be stuck with no pool completion. If the handshake
        // does not drain, destroying the timer/pools would be a use-after-free - and with
        // AeDebug that surfaces as a dialog, not a clean exit - so they are intentionally
        // LEAKED instead. At process exit the OS reclaims them; a leaked pool is harmless,
        // a destroyed-under-use one is a crash. (review #4/#5)
        const bool drained = WaitForDriversToIdle(Cfg.ShutdownTimeout);
        const bool resourcesSafe = drained && producersIdle;

        if (resourcesSafe)
        {
            if (TimerCtx)
            {
                TimerCtx.reset();            // joins the timer thread
            }
            IoFrameSched.reset();
            CpuFrameSched.reset();
            IoPool.reset();                  // joins the workers, frees the bookkeeping
            CpuPool.reset();
        }
        else
        {
            SIMPLELOG_LOGGER_WARN("exec",
                                  "~Runtime: driver handshake did not drain ({} in flight) at "
                                  "static destruction; armed={} entered={} left={}. This happens "
                                  "only when Shutdown() was never called: by CRT teardown the pool "
                                  "workers no longer service queued bodies (a sentinel posted to "
                                  "IoPool/CpuPool here never runs), so the last armed hop(s) cannot "
                                  "reach their RAII decrement. Leaving timer/pools alive instead of "
                                  "destroying under use. Call Runtime::Shutdown() before main "
                                  "returns to drain reliably (verified 10/10).",
                                  DriverInFlight.load(std::memory_order_acquire),
                                  DbgHopArmed.load(std::memory_order_relaxed),
                                  DbgHopEnter.load(std::memory_order_relaxed),
                                  DbgHopLeft.load(std::memory_order_relaxed));
            // Deliberately no reset: leak the still-referenced execution resources.
            TimerCtx.release();
            IoPool.release();
            CpuPool.release();
            IoFrameSched.reset();            // just handles into the (leaked) pools
            CpuFrameSched.reset();
        }

        {
            std::lock_guard<std::mutex> Lock(SerialMtx);
            // Drop the registry reference for each stream. A node whose handles are still
            // alive survives until they let go (its ~single_thread_context joins the thread
            // then); with no handles, this frees it here.
            for (auto& Entry : Serials)
            {
                SerialRelease(Entry.second);
            }
            Serials.clear();
        }

        MainLoop.RequestStop();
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
    bool Runtime::WaitProducersIdle(std::chrono::milliseconds Budget) noexcept
    {
        // A producer holds the count only across a non-blocking spawn (no user code), so a
        // short yield spin is bounded and cheap - unlike the driver handshake, which can
        // legitimately run a frame callback and therefore uses a condition variable.
        // Budget <= 0 means wait until truly idle: on the healthy Shutdown() path a producer
        // always returns to zero (its window is enqueue-only), so this is effectively instant.
        const bool forever = Budget.count() <= 0;
        // Avoid time_point::max() - the windows.h max() macro is active in this TU.
        const auto Deadline = forever
            ? std::chrono::steady_clock::now() + std::chrono::hours{ 24 * 365 }
            : std::chrono::steady_clock::now() + Budget;
        while (ActiveProducers.load(std::memory_order_seq_cst) != 0)
        {
            if (!forever && std::chrono::steady_clock::now() >= Deadline)
            {
                return false;
            }
            std::this_thread::yield();
        }
        return true;
    }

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
        if (Self.ShuttingDown.exchange(true, std::memory_order_seq_cst))
        {
            return;
        }

        // Close the check-then-use race BEFORE touching any shared member. A producer
        // (Post/PoolBegin) that already passed its `ShuttingDown` check is still about to
        // call TaskScope->spawn / pool->get_scheduler(); destroying those under it is the
        // use-after-free that --race 12 hung on. The seq_cst exchange above plus the
        // producer's seq_cst increment form the handshake: every producer is either
        // counted here or will observe ShuttingDown and back off.
        //
        // Shutdown() is the SUPPORTED teardown path (the app calls it while the process and
        // all pool workers are healthy), so it waits UNBOUNDED: a producer window is
        // enqueue-only and always returns to zero, and every tracked task and the frame chain
        // drain while the workers are alive. There is deliberately no timeout/leak here - if
        // this ever blocks forever, the cause is a caller-supplied task that never completes
        // (an infinite loop, a task awaiting something outside the runtime), which is a caller
        // bug, not something the runtime should paper over by leaking its pools. ~Runtime (the
        // unsupported "never called Shutdown()" path, where workers may already be stopped)
        // keeps the bounded wait + safe-leak instead.
        Self.WaitProducersIdle(std::chrono::milliseconds{ 0 });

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

        // 3. observe scope drain; start_detached is not counted, so it won't self-block.
        //    Unbounded on this path: pump the main thread so main-scheduled continuations
        //    can run until the scope reports empty.
        auto EmptyFlag = std::make_shared<std::atomic_bool>(false);
        ::exec::start_detached(
            Self.TaskScope->when_empty(stdexec::just())
            | stdexec::then([EmptyFlag]() noexcept {
                  EmptyFlag->store(true, std::memory_order_release);
              }));

        {
            auto nextHeartbeat = std::chrono::steady_clock::now() + std::chrono::seconds{ 1 };
            while (!EmptyFlag->load(std::memory_order_acquire))
            {
                Self.MainLoop.Pump();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                if (std::chrono::steady_clock::now() >= nextHeartbeat)
                {
                    SIMPLELOG_LOGGER_WARN("exec",
                                          "Runtime::Shutdown: waiting for the task scope to drain "
                                          "(if this never clears, a task never completes)");
                    nextHeartbeat = std::chrono::steady_clock::now() + std::chrono::seconds{ 1 };
                }
            }
        }

        // 5. Destroy the task scope. This releases every task's coroutine frame,
        //    and with it exec::task's exit cleanup (at_coroutine_exit), which
        //    schedules back onto the pool. The pool must still be alive for
        //    that, and its workers must still be running - which is why the
        //    pools are not stopped in Shutdown(). Safe now: producers are idle
        //    and the scope is empty.
        Self.TaskScope.reset();

        // 6. Let every in-flight driver body finish, then stop the timer context.
        //    UNBOUNDED on this path: once StopPoolFrames() set the frames stopped, each
        //    remaining hop's body returns at the `IsStopped() || ShuttingDown` guard BEFORE
        //    running any user callback, so it cannot block - a live worker finishes it the
        //    instant it is dequeued, and the count reaches zero. (The bounded+leak variant
        //    lives in ~Runtime, for the case where the workers are no longer running at all.)
        Self.WaitForDriversToIdle(std::chrono::milliseconds{ 0 });

        // 6b. Release the frames while every resource a leftover waiter could be dispatched
        //     onto is still alive: ~Frame runs Stop() (no-op) and applies any change still
        //     queued in PendingCallbacks, freeing each caller-owned callable through its
        //     Destroy thunk. Doing this here (not only in ~Runtime) means a frame torn down
        //     by Shutdown cannot leak a registration that never reached an advance, and makes
        //     that observable to the carriers.
        Self.IoFrameState.reset();
        Self.CpuFrameState.reset();
        Self.FrameState.reset();

        // 7. Destroy the execution resources. Producers are idle and the handshake drained,
        //    so no driver body and no producer is touching the scope or a pool here.
        //    Its destructor joins the timer thread; armed timers complete with set_stopped,
        //    so no timer completion transfers onto a pool that is about to go away.
        Self.TimerCtx.reset();

        // Release the dispatch contexts (they point into the pools) first, then the
        // pools (destructor joins workers).
        Self.IoFrameSched.reset();
        Self.CpuFrameSched.reset();
        Self.IoPool.reset();
        Self.CpuPool.reset();
        Self.MainLoop.RequestStop();

        // 8. Join the named serial streams HERE, while the process is fully alive. A
        //    single_thread_context destructor calls finish() + join() on its own thread;
        //    doing that from ~Runtime instead (during static destruction) can hang, because
        //    thread join at that late point is not dependable. Outstanding SerialHandle
        //    references keep their node alive past this point (they free it when they go);
        //    this only drops the registry reference. ~Runtime repeats this for the case
        //    where Shutdown() was never called.
        {
            std::lock_guard<std::mutex> Lock(Self.SerialMtx);
            for (auto& Entry : Self.Serials)
            {
                Runtime::SerialRelease(Entry.second);
            }
            Self.Serials.clear();
        }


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
