#pragma once

// =============================================================================
// Runtime - execution-context runtime (singleton facade).
//
// Owns only what stdexec does not: the main-thread pump (MainScheduler), the
// frame signal (Frame), and thread naming / ordered shutdown.
//
// Usage (main thread):
//     utilpp::RT().Init(Cfg);        // once: creates pools/timer, binds main thread
//     utilpp::RT().Tick(dt);         // per frame: advance frame + pump main queue
//     utilpp::Runtime::Shutdown();   // at exit: stop, drain, report
//
// The instance is created on first access (utilpp singleton helper), so RT()
// never returns a dangling reference. Init() creates the thread pools, the timer
// thread, Diag and Frame; the scheduler accessors require Init() to have run.
//
// No virtual interface / multi-backend, no global task table / handles, no
// type-erased any_scheduler, no priority queue. Returns concrete scheduler types
// for full compile-time inlining; cross-DLL passes the Runtime& reference.
// =============================================================================

#include <task_manager_export_defs.h>

#include "Diag.h"
#include "MainScheduler.h"

#include <exec/static_thread_pool.hpp>
#include <exec/single_thread_context.hpp>
#include <exec/timed_thread_scheduler.hpp>
#include <exec/async_scope.hpp>

#include <singleton.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace utilpp
{
    class Frame;

    // -------------------------------------------------------------------------
    // Aliases so callers need not write ::exec:: everywhere
    // -------------------------------------------------------------------------
    using ThreadPool   = ::exec::static_thread_pool;
    using PoolScheduler = ::exec::static_thread_pool::scheduler;
    using TimedScheduler = ::exec::timed_thread_scheduler;
    using SerialContext = ::exec::single_thread_context;
    using AsyncScope    = ::exec::async_scope;

    using MainSchedulerT = MainScheduler;
    using MainSchedulerHandle = MainScheduler::Scheduler;

    // Derive the scheduler type of single_thread_context via decltype.
    using SerialScheduler = decltype(std::declval<SerialContext&>().get_scheduler());

    using StopSource = stdexec::inplace_stop_source;
    using StopToken  = stdexec::inplace_stop_token;

    // -------------------------------------------------------------------------
    // Configuration
    // -------------------------------------------------------------------------
    struct RuntimeConfig
    {
        // IO pool (disk, network). 2~4 recommended, not per-core.
        std::uint32_t IoThreads{ 4 };

        // CPU pool (decompress, hash, serialize). 0 = hardware concurrency.
        std::uint32_t CpuThreads{ 0 };

        // Thread pool internal queue params (defaults numBlocks=32, blockSize=8).
        ::exec::bwos_params PoolParams{};

        // Name pool threads on Windows (utilppIO-0 / utilppCPU-3 ...).
        bool NameThreads{ true };

        // Thread-name prefix.
        std::wstring ThreadNamePrefix{ L"utilpp" };

        // Budget to wait for detached tasks during shutdown.
        std::chrono::milliseconds ShutdownTimeout{ 3000 };

        // Per-frame main-thread pump budget. 0 = drain fully (Pump).
        std::chrono::steady_clock::duration MainPumpBudget{
            std::chrono::milliseconds{ 4 }
        };

        // Period of the pool frames. The runtime advances a pool frame on this
        // period (the main frame is driven by the host instead). A frame with
        // nothing to do is skipped, so an unused pool frame costs a timer tick.
        std::chrono::milliseconds IoFramePeriod{ 5 };
        std::chrono::milliseconds CpuFramePeriod{ 5 };
    };

    // -------------------------------------------------------------------------
    // Runtime
    // -------------------------------------------------------------------------
    // Exported: non-inline members (Init/Get/Tick/Serial/Shutdown) must be visible
    // to the business side under SHARED builds. Nested types export with the
    // enclosing class. std::mutex / unordered_map members trigger C4251, consistent
    // with existing exported classes in the project.
    class TASK_MANAGER_EXPORT Runtime
    {
    public:

        // The utilpp singleton helper creates the instance (private constructor).
        template <typename T> friend struct ::TClassSingletonHelper;

        // Configure and start the runtime. Call once, on the main thread.
        // Creates the thread pools, the timer thread, Diag and Frame, and binds
        // the calling thread as the main thread. Returns *this.
        Runtime& Init(const RuntimeConfig& Config = {});

        // The singleton. Created on first call, so the reference is always valid.
        // Before Init() the instance exists but is not started: use IsInitialized()
        // to test, and treat the scheduler accessors as invalid.
        [[nodiscard]] static Runtime& Get() noexcept;

        // True once Init() has completed.
        [[nodiscard]] static bool IsInitialized() noexcept;

        // Ordered shutdown. Blocks until tasks complete or timeout.
        static void Shutdown();

        // Make CRT / debug-heap failures non-interactive.
        //
        // An assertion or a heap-corruption report breaks into the debugger.
        // With no debugger attached, Windows raises the Visual Studio JIT
        // dialog or the "program has stopped working" box, and the process sits
        // there until a human clicks it - a popup nobody asked for, on the
        // desktop of whoever is running the build.
        //
        // The guard covers the whole failure path:
        //   - CRT assertion / debug heap report  -> one line on the console
        //   - access violation (corrupted heap)  -> one line, then a quiet exit
        //   - anything left unhandled             -> one line, then a quiet exit
        //
        // It is installed automatically when the runtime is loaded, so every
        // process that links it behaves the same way - the application
        // included - in debug and in release. Set UTILPP_SILENT_CRASHES=0 to
        // restore the normal behaviour (break into the debugger) when debugging
        // on purpose.
        static void EnableSilentCrashes();

        // Non-copyable / non-movable (holds async_scope / run_loop members).
        Runtime(const Runtime&) = delete;
        Runtime& operator=(const Runtime&) = delete;
        Runtime(Runtime&&) = delete;
        Runtime& operator=(Runtime&&) = delete;

        // Public destructor: the singleton owns the instance through a
        // std::shared_ptr, whose deleter is not a friend of Runtime.
        ~Runtime();

        // =====================================================================
        // Execution contexts
        // =====================================================================

        // Main thread: advanced each frame by Tick(); non-blocking. For UI / game
        // state / callbacks that must run on the main thread.
        [[nodiscard]] MainSchedulerHandle Main() noexcept
        {
            AssertStarted();
            return MainLoop.GetScheduler();
        }

        [[nodiscard]] MainScheduler& MainRaw() noexcept
        {
            AssertStarted();
            return MainLoop;
        }

        [[nodiscard]] PoolScheduler Io() noexcept
        {
            AssertStarted();
            return IoPool->get_scheduler();
        }

        [[nodiscard]] PoolScheduler Cpu() noexcept
        {
            AssertStarted();
            return CpuPool->get_scheduler();
        }

        // Timer: use with exec::schedule_after / schedule_at. The timer thread
        // is joined by Shutdown() (timer context destroyed first), so a call
        // after Shutdown is a programming error, not a fallback.
        [[nodiscard]] TimedScheduler Timer() noexcept
        {
            AssertStarted();
            assert(TimerCtx != nullptr && "Timer() after Shutdown()");
            return TimerCtx->get_scheduler();
        }

        // Named serial stream: tasks under the same name run strictly in order
        // (downloader, DB writes, log flush). Backed by single_thread_context.
        [[nodiscard]] SerialScheduler Serial(std::string_view Name);

        void ReleaseSerial(std::string_view Name);

        // Raw pool refs for available_parallelism() / get_scheduler_on_thread().
        [[nodiscard]] ThreadPool& IoPoolRaw() noexcept { AssertStarted(); return *IoPool; }
        [[nodiscard]] ThreadPool& CpuPoolRaw() noexcept { AssertStarted(); return *CpuPool; }

        // =====================================================================
        // Lifetime
        // =====================================================================

        // Diagnostics: statistics, assertions and thread naming.
        [[nodiscard]] utilpp::Diag& Diag() noexcept
        {
            AssertStarted();
            return *DiagState;
        }

        // Frame signal: the per-frame wake-up and the per-frame callback table.
        [[nodiscard]] utilpp::Frame& Frame() noexcept
        {
            return *FrameState;
        }

        // ---------------------------------------------------------------------
        // Frames
        //
        // Which context hosts a frame.
        //
        //  - Main: the main thread. Driven by the host (RT().Tick(dt)), so the
        //    frame advances when the host says so and its callbacks run on the
        //    main thread.
        //  - Io / Cpu: a thread pool. Driven by the runtime itself: it advances
        //    on the period from RuntimeConfig and its callbacks run on a worker
        //    of that pool.
        //
        // Every frame exists once Init() has returned. Use a pool frame to
        // replace hand-rolled "tick this context every N ms" loops - e.g.
        // driving a network stack:
        //
        //     RT().Frame(utilpp::Runtime::FrameKind::Io)
        //        .AddCallback(&TickNetworkThunk, Http);
        //
        // The callback runs on an idle worker of the IO pool, like the task it
        // replaces.
        // ---------------------------------------------------------------------
        enum class FrameKind : std::uint8_t
        {
            Main,
            Io,
            Cpu,
        };

        // The frame of a context.
        [[nodiscard]] utilpp::Frame& Frame(FrameKind Kind);


        // Detached-task scope. All spawns attach here and are awaited at shutdown.
        // Do not use exec::start_detached directly - it holds no operation_state,
        // so a Runtime destroyed before completion is UB.
        [[nodiscard]] AsyncScope& Scope() noexcept
        {
            AssertStarted();
            assert(TaskScope && "the task scope has been destroyed: the runtime has been shut down");
            return *TaskScope;
        }

        // Global stop token; signaled at Shutdown for cooperative early exit.
        [[nodiscard]] StopToken GlobalStopToken() const noexcept
        {
            AssertStarted();
            return TaskScope->get_stop_token();
        }

        // Call once per frame on the main thread. Order matters: advance the frame,
        // then pump the scheduler, so same-frame NextFrame registrants are not
        // woken in that frame (avoids re-entry).
        void Tick(float DeltaSeconds);

        [[nodiscard]] const RuntimeConfig& Config() const noexcept
        {
            return Cfg;
        }

    private:
        // Unstarted instance; Init() creates the resources.
        Runtime();

        void NamePoolThreads();

        // Create the frame of a pool and start its driver. Called on first use
        // of that pool's frame, so a runtime that does not use a pool frame
        // never starts the driver.
        std::shared_ptr<utilpp::Frame> CreatePoolFrame(FrameKind Kind);

        // The frame of a pool, created on first use.
        utilpp::Frame& PoolFrame(FrameKind Kind);

        // Wake the waiters of every pool frame with set_stopped.
        void StopPoolFrames() noexcept;

        // Arm the next advance of a pool-hosted frame: the timer fires, then the
        // advance is scheduled onto the pool, so the frame's callbacks run on a
        // worker of that pool.
        void SchedulePoolFrameAdvance(std::shared_ptr<utilpp::Frame> F, PoolScheduler Pool,
                                      std::chrono::steady_clock::duration Period);

        void AssertStarted() const noexcept
        {
            assert(Started.load(std::memory_order_acquire)
                && "Runtime is not initialized; call utilpp::RT().Init() on the main thread first");
        }

        [[nodiscard]] bool IsStarted() const noexcept
        {
            return Started.load(std::memory_order_acquire);
        }

        RuntimeConfig Cfg;

        // Declaration order == construction order == dependency order. Do not reorder.
        MainScheduler MainLoop;

        // Created by Init(): they own threads, and they ARE destroyed - by
        // Shutdown() (or by ~Runtime when Shutdown was never called).
        //
        // exec::static_thread_pool frees its internal bookkeeping (the NUMA ->
        // thread map) in its destructor, and that destructor only joins the
        // pool's own workers: a thread outside the pool may still be scheduling
        // onto it at that moment, and the schedule path reads that bookkeeping.
        // The pool does not synchronize with outside callers, so the overlap is
        // a use-after-free - it shows up as MSVC's "ITERATOR LIST CORRUPTED!"
        // and as an access violation inside _static_thread_pool::num_threads.
        //
        // Destruction is therefore only safe once every external producer is
        // gone, in this order: frames stopped -> tasks drained -> timer thread
        // joined (its destructor is the only public way; armed timers complete
        // with set_stopped) -> driver handshake drained -> pools destroyed.
        // The pool-frame driver handshake: incremented on the timer thread
        // BEFORE the transfer onto the pool, decremented on the pool worker
        // after the transfer (and its enqueue) has completed. Shutdown joins
        // the timer thread first and then drains this counter, so no enqueue
        // can be in flight while a pool destructor runs.
        std::atomic_int DriverInFlight{ 0 };

        std::unique_ptr<ThreadPool> IoPool;
        std::unique_ptr<ThreadPool> CpuPool;
        std::unique_ptr<::exec::timed_thread_context> TimerCtx;

        std::unique_ptr<AsyncScope> TaskScope;

        // Named serial streams. single_thread_context is non-movable -> unique_ptr.
        mutable std::mutex SerialMtx;
        std::unordered_map<std::string, std::unique_ptr<SerialContext>> Serials;

        std::unique_ptr<utilpp::Frame> FrameState;
        std::unique_ptr<utilpp::Diag> DiagState;

        // The pool schedulers, captured in Init(). A pool frame's dispatch
        // context points at one of them, so it must stay alive as long as the
        // frame does.
        std::optional<PoolScheduler> IoFrameSched;
        std::optional<PoolScheduler> CpuFrameSched;

        // Pool frames, created on first use - one per pool, no lazy creation
        // race (the mutex below) and therefore no lock on the hot path.
        // The shared_ptr is what the driver keeps alive: a pending timer callback
        // may still fire after the Runtime released its own reference.
        mutable std::mutex PoolFrameMtx;
        std::shared_ptr<utilpp::Frame> IoFrameState;
        std::shared_ptr<utilpp::Frame> CpuFrameState;



        std::atomic_bool Started{ false };
        std::atomic_bool ShuttingDown{ false };
    };

    [[nodiscard]] inline Runtime& RT() noexcept
    {
        return Runtime::Get();
    }

}  // namespace utilpp
