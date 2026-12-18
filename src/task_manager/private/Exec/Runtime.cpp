#include <Exec/Runtime.h>
#include <Exec/Frame.h>

#include "ThreadNaming.h"

#include <exec/start_detached.hpp>
#include <stdexec/execution.hpp>

#include <LoggerHelper.h>
#include <TimeRecorder.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <memory>
#include <vector>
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

        FrameState.reset(new utilpp::Frame(*this));

        // Pool frames are created on demand (Runtime::Frame(FrameKind::Io)), not
        // here: a pool frame's driver is a perpetual *timer → pool* transfer that
        // runs whether or not anything uses the frame, so creating them eagerly
        // would hand every runtime two background transfers per period. The
        // lifetime reason is secondary but real: each extra driver is one more
        // external producer that Shutdown() has to drain before the pools may be
        // destroyed. Regression case: exec_smoke (16).
        TaskScope = std::make_unique<AsyncScope>();

        // Bind main thread id (MainScheduler uses it for Main()/EnsureMain checks).
        MainLoop.BindCurrentThreadAsMain();

        // Measure RunOneFrame() dt from here, not from singleton construction; precompute its
        // pacing interval once (FpsTarget 0 -> 60) so the per-frame path does no division.
        OneFrameClock.Reset();
        {
            const unsigned Fps = Cfg.FpsTarget ? Cfg.FpsTarget : 60u;
            OneFrameInterval = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<double>(1.0 / static_cast<double>(Fps)));
        }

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
        // Never-called-Shutdown() fallback. Debugger-verified: by the time this runs the OS
        // has already terminated every other thread (liveThreads == 1 during process detach),
        // so NOTHING can run a pending completion - waiting for a producer/handshake drain here
        // would block forever and could never succeed. There is no timeout worth configuring.
        //
        // The instance itself is intentionally leaked by the singleton (never deleted), so
        // leaking these resources is safe: an orphaned coroutine or a live handle still points
        // at memory that stays valid until process exit, and the OS reclaims everything then.
        // Hence: do not wait and do not join; release (leak) every resource whose destructor
        // would join a dead thread or block on a stranded task. For a graceful, deterministic
        // teardown call Runtime::Shutdown() before main returns.
        const bool gracefulAlreadyRan = (IoPool == nullptr);   // Shutdown() nulls these

        State.store(ShutState::Started, std::memory_order_seq_cst);

        // Frames have no thread to join; ~Frame applies any still-pending callback through its
        // caller-owned Destroy thunk. Pools are still valid at this point (leaked, not freed),
        // so a callback that dispatches onto a pool is harmless - it simply never runs.
        StopPoolFrames();
        IoFrameState.reset();
        CpuFrameState.reset();
        if (FrameState)
        {
            FrameState.reset();
        }

        // Leak the threaded / possibly-stranded resources instead of destroying them.
        if (TaskScope)
        {
            TaskScope.release();     // ~async_scope would wait on a completion no thread will run
        }
        IoFrameSched.reset();        // plain handles into the (leaked) pools
        CpuFrameSched.reset();
        if (IoPool)
        {
            IoPool.release();        // ~pool joins dead workers
        }
        if (CpuPool)
        {
            CpuPool.release();
        }
        if (TimerCtx)
        {
            TimerCtx.release();      // ~timed_thread_context joins the dead timer thread
        }

        // Leak the serial registry: SerialRelease could reach ~single_thread_context, which
        // joins a dead serial thread. Handles alive elsewhere keep their own node (shared)
        // alive; none of it is freed here, all of it is reclaimed at exit.
        {
            std::lock_guard<std::mutex> Lock(SerialMtx);
            Serials.clear();
        }

        MainLoop.RequestStop();

        if (!gracefulAlreadyRan)
        {
            SIMPLELOG_LOGGER_WARN("exec",
                                  "~Runtime: Shutdown() was never called; pools/timer/scope/serials "
                                  "leaked on purpose instead of joined (worker threads are already "
                                  "gone at process exit). Call Runtime::Shutdown() before main returns "
                                  "for a graceful teardown.");
        }
    }

    // -------------------------------------------------------------------------
    // Ordered shutdown sequence (run by Shutdown()):
    //   1. producers quiesced (WaitProducersIdle)
    //   2. frames stopped; TaskScope->request_stop() (cooperative; running code is not
    //      interrupted)
    //   3. scope drained: pump the main thread until when_empty fires (unbounded)
    //   4. caller groups drained, driver handshake drained, then timer + pools freed
    // when_empty is observed via start_detached + a heap flag rather than sync_wait
    // (on_empty): sync_wait cannot pump the main thread too, so tasks awaiting a main
    // continuation would deadlock.
    // -------------------------------------------------------------------------
    void Runtime::WaitProducersIdle() noexcept
    {
        // A producer holds the count only across a non-blocking spawn (no user code), so this
        // yield spin always reaches zero quickly - unlike the driver handshake, which can run
        // a frame callback and therefore uses a condition variable. Called only from Shutdown().
        while (ActiveProducers.load(std::memory_order_seq_cst) != 0)
        {
            std::this_thread::yield();
        }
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

        // Request the barrier (reject new producers, stop driver re-arm) and run the teardown
        // exactly once: only the call that moves State to Started proceeds. RequestShutDown()
        // leaves State at Requested, so Run()'s exit Shutdown() still performs the teardown
        // (prev == Requested), while a duplicate Shutdown() sees prev == Started and returns.
        const auto Prev = Self.State.exchange(ShutState::Started, std::memory_order_seq_cst);
        if (Prev == ShutState::Started)
        {
            return;
        }

        // Close the check-then-use race BEFORE touching any shared member. A producer
        // (Post/PoolBegin) that already passed its `State != Running` check is still about to
        // call TaskScope->spawn / pool->get_scheduler(); destroying those under it is the
        // use-after-free that --race 12 hung on. The seq_cst exchange above plus the
        // producer's seq_cst increment form the handshake: every producer is either
        // counted here or will observe State != Running and back off.
        //
        // Shutdown() is the SUPPORTED teardown path (the app calls it while the process and
        // all pool workers are healthy), so it waits UNBOUNDED: a producer window is
        // enqueue-only and always returns to zero, and every tracked task and the frame chain
        // drain while the workers are alive. There is deliberately no timeout/leak here - if
        // this ever blocks forever, the cause is a caller-supplied task that never completes
        // (an infinite loop, a task awaiting something outside the runtime), which is a caller
        // bug, not something the runtime should paper over by leaking its pools. ~Runtime (the
        // unsupported "never called Shutdown()" path) does not wait at all: by static destruction
        // the worker threads are already terminated, so it stops the frames and leaks the
        // threaded resources outright (see its body).
        Self.WaitProducersIdle();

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

        // 5b. Drain caller-managed groups BEFORE releasing the frames, joining the timer and
        //     freeing the pools: group tasks may hop onto Io/Cpu/Main via RT().Switch /
        //     continues_on, so every resource they touch must still be alive here. Blocks
        //     until each group is empty (a non-terminating group task is caller misuse, same
        //     contract as the main-scope drain above).
        Self.DrainGroups();

        // 6. Let every in-flight driver body finish, then stop the timer context.
        //    UNBOUNDED on this path: once StopPoolFrames() set the frames stopped, each
        //    remaining hop's body returns at the `IsStopped() || State != Running` guard BEFORE
        //    running any user callback, so it cannot block - a live worker finishes it the
        //    instant it is dequeued, and the count reaches zero. (~Runtime skips this wait
        //    entirely: by static destruction the workers are already terminated.)
        Self.WaitForDriversToIdle();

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


        // The scope drain above is unbounded, so reaching here means the scope is empty -
        // a task that never completes would have blocked here indefinitely (a caller bug,
        // not something to time out on).
        SIMPLELOG_LOGGER_INFO("exec", "Runtime::Shutdown completed cleanly");

        // The instance itself is destroyed at process exit via the singleton
        // (pools/timer join then). Not reset here, so later Get() calls stay valid.
    }

    void Runtime::RequestShutDown()
    {
        const auto Ptr = TClassSingletonHelper<Runtime>::AtomicPtr.load(std::memory_order_acquire);
        if (Ptr)
        {
            // Only promote Running -> Requested; never demote a Started teardown.
            auto Expected = ShutState::Running;
            Ptr->State.compare_exchange_strong(Expected, ShutState::Requested,
                                               std::memory_order_seq_cst);
        }
    }

    void Runtime::Run()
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

        const unsigned Fps = Self.Cfg.FpsTarget ? Self.Cfg.FpsTarget : 60u;
        ::FRateLimiter Frame{
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<double>(1.0 / static_cast<double>(Fps))) };

        while (Self.State.load(std::memory_order_acquire) == ShutState::Running)
        {
            const float Dt = Frame.Tick();   // real seconds since the previous tick
            Self.Tick(Dt);                   // advance main frame + pump main work
            Frame.Wait();                     // sleep to the next deadline (overrun: no catch-up)
        }

        Shutdown();                           // loop exited on request -> teardown
    }

    // -------------------------------------------------------------------------
    // Caller-managed groups (auto register / unregister-on-empty / reuse)
    // -------------------------------------------------------------------------
    void Runtime::ArmGroupEmptyWatcher(AsyncScope& Group)
    {
        ::exec::start_detached(Group.on_empty() | stdexec::then([&Group]() noexcept {
            Runtime::Get().OnGroupSettled(Group);
        }));
    }

    void Runtime::RegisterGroup(AsyncScope& Group)
    {
        bool arm;
        {
            std::lock_guard<std::mutex> Lock(GroupsMtx);
            auto it = GroupPending.find(&Group);
            if (it == GroupPending.end())
            {
                GroupPending.emplace(&Group, true);
                arm = true;               // newly registered -> arm a watcher
            }
            else
            {
                it->second = true;        // work added since the last empty -> the pending
                arm = false;              // watcher must re-arm, not unregister
            }
        }
        if (arm)
        {
            ArmGroupEmptyWatcher(Group);
        }
    }

    void Runtime::UnregisterGroup(AsyncScope& Group)
    {
        std::lock_guard<std::mutex> Lock(GroupsMtx);
        GroupPending.erase(&Group);
    }

    std::size_t Runtime::DebugGroupCount() noexcept
    {
        std::lock_guard<std::mutex> Lock(GroupsMtx);
        return GroupPending.size();
    }

    void Runtime::OnGroupSettled(AsyncScope& Group) noexcept
    {
        bool rearm = false;
        {
            std::lock_guard<std::mutex> Lock(GroupsMtx);
            auto it = GroupPending.find(&Group);
            if (it == GroupPending.end())
            {
                return;   // already gone (re-registered elsewhere / shutting down)
            }
            // Once Shutdown started, DrainGroups waits authoritatively; stop re-arming so
            // the on_empty observer cannot self-perpetuate and deadlock that wait.
            if (State.load(std::memory_order_acquire) != ShutState::Running)
            {
                GroupPending.erase(it);
                return;
            }
            if (it->second)
            {
                it->second = false;               // a spawn raced this empty: keep it and
                rearm = true;                     // re-arm so the next empty can unregister
            }
            else
            {
                GroupPending.erase(it);           // clean empty -> unregister; a later spawn
            }                                   // re-registers (reuse)
        }
        if (rearm)
        {
            ArmGroupEmptyWatcher(Group);
        }
    }

    void Runtime::DrainGroups() noexcept
    {
        // Take a snapshot and clear the registry; observers see State != Running and go dormant.
        std::vector<AsyncScope*> snapshot;
        {
            std::lock_guard<std::mutex> Lock(GroupsMtx);
            snapshot.reserve(GroupPending.size());
            for (auto& Entry : GroupPending)
            {
                snapshot.push_back(Entry.first);
            }
            GroupPending.clear();
        }

        // Drain before ~async_scope, while the pool workers are still alive, so group work
        // running RT().Switch(Io/Cpu) onto the pools still has a live worker and never races
        // pool teardown. A never-terminating task here blocks forever = caller bug (same
        // contract as the main-scope drain).
        for (AsyncScope* G : snapshot)
        {
            G->request_stop();
            stdexec::sync_wait(G->on_empty());
        }
    }

}  // namespace utilpp
