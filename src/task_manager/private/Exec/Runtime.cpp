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

    Runtime& Runtime::Get() noexcept
    {
        return *TClassSingletonHelper<Runtime>::GetClassSingleton();
    }

    bool Runtime::IsInitialized() noexcept
    {
        const auto Ptr = TClassSingletonHelper<Runtime>::AtomicPtr.load(std::memory_order_acquire);
        return Ptr != nullptr && Ptr->IsStarted();
    }

    // Build pools/timer/frame/scope; bind the calling thread as main; start accepting
    // work. Idempotent-after-start is assert-only; the second call returns early.
    Runtime& Runtime::Init(const RuntimeConfig& Config)
    {
        // Assert text meaning: double Init - the main-thread binding and all owners
        // are established once; a second Init would rebind/reset live resources.
        assert(!IsStarted() && "Runtime::Init called twice");
        if (IsStarted())
        {
            return *this;
        }

        Cfg = Config;

#if UTILPP_EXEC_POOL_ASIO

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

        IoFrameSched = IoPool->get_scheduler();
        CpuFrameSched = CpuPool->get_scheduler();

        FrameState.reset(new utilpp::Frame(*this));

        TaskScope = std::make_unique<AsyncScope>();

        MainLoop.BindCurrentThreadAsMain();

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

    Runtime::Runtime() = default;

    Runtime::~Runtime()
    {
        // UNSUPPORTED path (Shutdown was never called): workers are already gone at
        // static destruction, so nothing is waited - stop frames, then RELEASE (not
        // destroy) the threaded resources to avoid terminating on join of dead threads.
        // gracefulAlreadyRan: Shutdown() nulls IoPool; skipping the releases then keeps
        // normal unique_ptr teardown.
        const bool gracefulAlreadyRan = (IoPool == nullptr);

        State.store(ShutState::Started, std::memory_order_seq_cst);

        StopPoolFrames();
        IoFrameState.reset();
        CpuFrameState.reset();
        if (FrameState)
        {
            FrameState.reset();
        }

        if (TaskScope)
        {
            TaskScope.release();
        }
        IoFrameSched.reset();
        CpuFrameSched.reset();
        if (IoPool)
        {
            IoPool.release();
        }
        if (CpuPool)
        {
            CpuPool.release();
        }
        if (TimerCtx)
        {
            TimerCtx.release();
        }

        {
            std::lock_guard<std::mutex> Lock(SerialMtx);
            Serials.clear();
        }

        MainLoop.RequestStop();

        // Assert text meaning: ~Runtime reached without Shutdown() - the graceful
        // teardown contract was skipped. Deliberately an assert, not a log: this runs
        // during static destruction, where the logger may already be destroyed. The
        // Release build keeps falling through the leak-on-purpose path above.
        assert(gracefulAlreadyRan
               && "~Runtime: Shutdown() was never called; pools/timer/scope/serials leaked "
                  "on purpose instead of joined. Call Runtime::Shutdown() before main returns");
    }

    // Yield-spin until all in-flight producer windows (Post/PoolBegin between the
    // state check and their enqueue) drop to zero. Shutdown-only.
    void Runtime::WaitProducersIdle() noexcept
    {
        while (ActiveProducers.load(std::memory_order_seq_cst) != 0)
        {
            std::this_thread::yield();
        }
    }

    // Graceful teardown, exactly once (State exchange elects the runner; a call that
    // sees Requested came from Run()'s exit and still performs it). Order:
    //   1. WaitProducersIdle (close check-then-use windows before touching members)
    //   2. stop main frame + pool frames (waiters complete stopped)
    //   3. TaskScope request_stop, then pump the main loop until when_empty fires
    //      (unbounded: a task that never completes is a caller bug; 1s heartbeat logs it)
    //   4. free scope -> drain caller groups -> drain driver handshake
    //   5. frames, timer, pools; main scheduler RequestStop last.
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

        const auto Prev = Self.State.exchange(ShutState::Started, std::memory_order_seq_cst);
        if (Prev == ShutState::Started)
        {
            return;
        }

        Self.WaitProducersIdle();

        if (Self.FrameState)
        {
            Self.FrameState->Stop();
        }

        Self.StopPoolFrames();

        Self.TaskScope->request_stop();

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

        Self.TaskScope.reset();

        Self.DrainGroups();

        Self.WaitForDriversToIdle();

        Self.IoFrameState.reset();
        Self.CpuFrameState.reset();
        Self.FrameState.reset();

        Self.TimerCtx.reset();

        Self.IoFrameSched.reset();
        Self.CpuFrameSched.reset();
        Self.IoPool.reset();
        Self.CpuPool.reset();
        Self.MainLoop.RequestStop();

        {
            std::lock_guard<std::mutex> Lock(Self.SerialMtx);
            for (auto& Entry : Self.Serials)
            {
                Runtime::SerialRelease(Entry.second);
            }
            Self.Serials.clear();
        }

        SIMPLELOG_LOGGER_INFO("exec", "Runtime::Shutdown completed cleanly");

    }

    // Running -> Requested only; Run() observes it, exits, and calls Shutdown().
    void Runtime::RequestShutDown()
    {
        const auto Ptr = TClassSingletonHelper<Runtime>::AtomicPtr.load(std::memory_order_acquire);
        if (Ptr)
        {

            auto Expected = ShutState::Running;
            Ptr->State.compare_exchange_strong(Expected, ShutState::Requested,
                                               std::memory_order_seq_cst);
        }
    }

    // Main-thread frame loop at ~FpsTarget until state leaves Running, then Shutdown().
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
            const float Dt = Frame.Tick();
            Self.Tick(Dt);
            Frame.Wait();
        }

        Shutdown();
    }

    // Observe one genuine empty -> OnGroupSettled unregisters. Detached: not counted
    // by the scope it observes, so it cannot self-block the drain.
    void Runtime::ArmGroupEmptyWatcher(AsyncScope& Group)
    {
        ::exec::start_detached(Group.on_empty() | stdexec::then([&Group]() noexcept {
            Runtime::Get().OnGroupSettled(Group);
        }));
    }

    // Called after a spawn into Group. New entry: mark pending + arm watcher. Existing
    // entry: mark work-added-so-then (the armed watcher will re-arm at the next empty).
    void Runtime::RegisterGroup(AsyncScope& Group)
    {
        bool arm;
        {
            std::lock_guard<std::mutex> Lock(GroupsMtx);
            auto it = GroupPending.find(&Group);
            if (it == GroupPending.end())
            {
                GroupPending.emplace(&Group, true);
                arm = true;
            }
            else
            {
                it->second = true;
                arm = false;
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

    // Watcher fired: clean empty -> unregister; a spawn raced the empty -> keep the
    // entry and re-arm. Once shutdown started, stay dormant: DrainGroups waits instead,
    // so the observer cannot self-perpetuate against that wait.
    void Runtime::OnGroupSettled(AsyncScope& Group) noexcept
    {
        bool rearm = false;
        {
            std::lock_guard<std::mutex> Lock(GroupsMtx);
            auto it = GroupPending.find(&Group);
            if (it == GroupPending.end())
            {
                return;
            }

            if (State.load(std::memory_order_acquire) != ShutState::Running)
            {
                GroupPending.erase(it);
                return;
            }
            if (it->second)
            {
                it->second = false;
                rearm = true;
            }
            else
            {
                GroupPending.erase(it);
            }
        }
        if (rearm)
        {
            ArmGroupEmptyWatcher(Group);
        }
    }

    // Shutdown step: snapshot+clear the registry (observers go dormant), then
    // request_stop + wait each group empty WHILE pools are still alive (group work may
    // hop onto them). A never-terminating group task blocks here forever = caller bug.
    void Runtime::DrainGroups() noexcept
    {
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

        for (AsyncScope* G : snapshot)
        {
            G->request_stop();
            stdexec::sync_wait(G->on_empty());
        }
    }

}
