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
// thread and Frame; the scheduler accessors require Init() to have run.
//
// No virtual interface / multi-backend, no global task table / handles, no
// type-erased any_scheduler, no priority queue. Returns concrete scheduler types
// for full compile-time inlining; cross-DLL passes the Runtime& reference.
// =============================================================================

#include <task_manager_export_defs.h>

#include <simple_os_defs.h>   // NOMINMAX before MainScheduler/exec-asio pull <windows.h>
#include <TimeRecorder.h>     // FTimeRecorder, used by RunOneFrame()'s self-timed dt

#include "MainScheduler.h"

#if UTILPP_EXEC_POOL_ASIO
#include <exec/asio/asio_thread_pool.hpp>
#else
#include <exec/static_thread_pool.hpp>
#endif
#include <exec/single_thread_context.hpp>
#include <exec/timed_thread_scheduler.hpp>
#include <exec/async_scope.hpp>

#include <singleton.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <coroutine>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>

namespace utilpp
{
    class Frame;

    // -------------------------------------------------------------------------
    // Aliases so callers need not write ::exec:: everywhere
    // -------------------------------------------------------------------------
#if UTILPP_EXEC_POOL_ASIO
    using ThreadPool   = ::exec::asio::asio_thread_pool;
#else
    using ThreadPool   = ::exec::static_thread_pool;
#endif
    // Derived so both backends work: exec::thread_pool_base::scheduler is a
    // different type from exec::static_thread_pool::scheduler.
    using PoolScheduler = decltype(std::declval<ThreadPool&>().get_scheduler());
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

        // Per-frame main-thread pump budget. 0 = drain fully (Pump).
        std::chrono::steady_clock::duration MainPumpBudget{
            std::chrono::milliseconds{ 33 }
        };

        // Period of the pool frames. The runtime advances a pool frame on this
        // period (the main frame is driven by the host instead). A frame with
        // nothing to do is skipped, so an unused pool frame costs a timer tick.
        std::chrono::milliseconds IoFramePeriod{ 16 };
        std::chrono::milliseconds CpuFramePeriod{ 16 };

        // Target frame rate for the built-in Runtime::Run() loop (0 -> 60). Run()
        // drives RT().Tick(dt) at ~1/FpsTarget seconds until a shutdown is requested.
        unsigned FpsTarget{ 60 };
    };

    // -------------------------------------------------------------------------
    // ErasedDone - the two completions a type-erased schedule() may deliver
    //
    // The trampolines are instantiated where the receiver lives (the caller's
    // module), which is what keeps the receiver's own storage owned by the module
    // that allocated it. Everything on the pool side stays behind Runtime::PoolBegin.
    // -------------------------------------------------------------------------
    struct ErasedDone
    {
        void* Self{ nullptr };
        void (*SetValue)(void*) noexcept{ nullptr };
        void (*SetStopped)(void*) noexcept{ nullptr };
    };

    class PoolHandle;
    class SerialHandle;

    // -------------------------------------------------------------------------
    // EnsureMainAwaiter - co_await-able "resume on the main thread".
    //
    // await_ready short-circuits when the awaiting coroutine is already on the
    // bound main thread (no enqueue, no frame delay). Otherwise it enqueues a
    // resume through MainScheduler's own schedule() sender (op-state lives in the
    // coroutine frame, so no heap per hop); the continuation runs on the next pump.
    // await_resume yields true = now on main; false = runtime is stopping (the
    // scheduler completed set_stopped) and the caller should bail.
    //
    // Deliberately single-threaded (main) only -- not offered for the Io/Cpu pools:
    // a real work-stealing pool never inline-completes, and "already on the pool"
    // is not a well-defined "return here" there.
    // -------------------------------------------------------------------------
    class EnsureMainAwaiter
    {
        struct Receiver
        {
            using receiver_concept = stdexec::receiver_tag;
            EnsureMainAwaiter* Self;

            void set_value() noexcept
            {
                Self->Result = true;
                Self->Handle.resume();
            }
            void set_stopped() noexcept
            {
                Self->Result = false;
                Self->Handle.resume();
            }
            void set_error(std::exception_ptr) noexcept
            {
                Self->Result = false;
                Self->Handle.resume();
            }
        };

        using Sender = MainScheduler::Sender;
        using OpT = decltype(std::declval<const Sender&>().connect(std::declval<Receiver>()));

        MainScheduler*          Sched;
        std::coroutine_handle<> Handle;
        bool                    Result = false;
        OpT                     Op;

    public:
        explicit EnsureMainAwaiter(MainScheduler& S)
            : Sched(&S)
            , Handle{}
            , Op(S.GetScheduler().schedule().connect(Receiver{ this }))
        {
        }

        EnsureMainAwaiter(const EnsureMainAwaiter&) = delete;
        EnsureMainAwaiter& operator=(const EnsureMainAwaiter&) = delete;

        bool await_ready() noexcept
        {
            if (Sched->IsMainThread())
            {
                Result = true;      // already on main: no suspend, no frame delay
                return true;
            }
            return false;
        }

        void await_suspend(std::coroutine_handle<> H) noexcept
        {
            Handle = H;
            Op.start();             // enqueues; runs on next MainScheduler::Pump
        }

        bool await_resume() const noexcept { return Result; }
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
        // Creates the thread pools, the timer thread and Frame, and binds
        // the calling thread as the main thread. Returns *this.
        Runtime& Init(const RuntimeConfig& Config = {});

        // The singleton. Created on first call, so the reference is always valid.
        // Before Init() the instance exists but is not started: use IsInitialized()
        // to test, and treat the scheduler accessors as invalid.
        [[nodiscard]] static Runtime& Get() noexcept;

        // True once Init() has completed.
        [[nodiscard]] static bool IsInitialized() noexcept;

        // Ordered shutdown: unbounded drain of the task scope, caller groups and pool-frame
        // drivers, then frees the timer and pools. No-op if never started.
        static void Shutdown();

        // Transition state Running -> Requested; Run() exits at its next check. Thread-safe.
        // Does not tear anything down (Run() calls Shutdown()). No-op if never started.
        static void RequestShutDown();

        // Main-thread frame loop: Tick(dt) at ~Cfg.FpsTarget until state leaves Running,
        // then Shutdown(). Call after Init(), on the main thread. Presentation and OS-message
        // pumping are the host's job (drive them from a main-frame callback / Frame().Next()).
        static void Run();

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

        // co_await RT().EnsureMain() -> bool: true once running on the main thread
        // (returns immediately, without suspending, if already there); false when the
        // runtime is shutting down and the hop could not be taken. Main only, by design.
        [[nodiscard]] EnsureMainAwaiter EnsureMain() noexcept
        {
            AssertStarted();
            return EnsureMainAwaiter{ MainLoop };
        }

        // The pools, as consumer-safe handles. These satisfy stdexec::scheduler, so
        // ex::on(RT().Io(), ...), SpawnOn(RT().Io(), ...) and when_all over them work
        // as they would with a concrete pool scheduler - but the caller never compiles
        // the pool's own schedule(). See PoolHandle below and agent/README.md §7.2.3.
        [[nodiscard]] PoolHandle Io() noexcept;

        [[nodiscard]] PoolHandle Cpu() noexcept;

#if UTILPP_TEST_EXPOSE_POOL
        // The concrete scheduler, for the positive control only: handing this out is
        // what produced ITERATOR LIST CORRUPT! on the static backend under /MT.
        [[nodiscard]] PoolScheduler IoRaw() noexcept
        {
            AssertStarted();
            return IoPool->get_scheduler();
        }

        [[nodiscard]] PoolScheduler CpuRaw() noexcept
        {
            AssertStarted();
            return CpuPool->get_scheduler();
        }
#endif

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
        // Returns a SerialHandle that shares ownership of the context: the stream's
        // thread lives until the runtime's registry entry AND every outstanding handle
        // are gone, so ReleaseSerial can no longer dangle a scheduler a caller still
        // holds. SerialHandle satisfies stdexec::scheduler (SpawnOn / continues_on work
        // on it directly).
        [[nodiscard]] SerialHandle Serial(std::string_view Name);

        // Drops the runtime's registry entry for the name. The context survives while any
        // handle is alive. Safe to call with outstanding handles - that is the point of the
        // handle. A later Serial(name) starts a fresh stream.
        void ReleaseSerial(std::string_view Name);

        // Internal: shared-ownership plumbing for SerialHandle. Every shared_ptr here is
        // allocated, ref-counted and freed in THIS module; a handle only ever passes an
        // opaque node pointer, so no std::shared_ptr is constructed or destroyed in a
        // consumer module (which would be a cross-CRT free under /MT).
        struct SerialNode;
        static void SerialAddRef(SerialNode* N) noexcept;
        static void SerialRelease(SerialNode* N) noexcept;
        [[nodiscard]] static SerialScheduler SerialGetScheduler(SerialNode* N) noexcept;

        // Io() / Cpu() hand out a PoolHandle, not the pool's own scheduler: under
        // /MT the caller must never compile exec::static_thread_pool::schedule(),
        // whose checked-iterator bookkeeping on the pool's vectors would then be
        // guarded by two different CRT locks (agent/README.md §7.2.3). Thread counts
        // are queried through PoolThreads().

        // =====================================================================
        // Lifetime
        // =====================================================================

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

        // ---------------------------------------------------------------------
        // Pool access that keeps exec::static_thread_pool inside this library
        //
        // /MT gives every module its own CRT, and at _ITERATOR_DEBUG_LEVEL=2 a
        // container's live-iterator chain is guarded by a lock that lives in the CRT.
        // So a pool scheduler handed to consumers would be scheduled from two modules
        // under two locks over one chain. Neither entry point names the pool type:
        // Post() erases the caller's work item (its new/delete pair stays in the
        // caller's module), and PoolHandle routes schedule() through PoolBegin here.
        // ---------------------------------------------------------------------

        // A work item whose storage belongs to the module that created it.
        struct ErasedWork
        {
            void* Self{ nullptr };
            void (*Invoke)(void* Self) noexcept{ nullptr };
            void (*Destroy)(void* Self) noexcept{ nullptr };   // null for non-owning
        };

        // Resume the awaiting coroutine on a worker of a pool.
        class TASK_MANAGER_EXPORT SwitchAwaiter
        {
        public:
            SwitchAwaiter(Runtime& R, FrameKind K) noexcept : Owner(&R), Kind(K) {}

            SwitchAwaiter(const SwitchAwaiter&) = delete;
            SwitchAwaiter& operator=(const SwitchAwaiter&) = delete;

            // Always suspends: even on a matching thread the hop is what callers ask
            // for, and skipping it would make the resume site depend on the caller.
            bool await_ready() const noexcept { return false; }
            void await_suspend(std::coroutine_handle<> H) noexcept;
            void await_resume() const noexcept {}

        private:
            Runtime*  Owner;
            FrameKind Kind;
            std::coroutine_handle<> Handle{};

            static void Resume(void* Self) noexcept;
        };

        //     co_await utilpp::RT().Switch(utilpp::Runtime::FrameKind::Io);
        [[nodiscard]] SwitchAwaiter Switch(FrameKind Where) noexcept
        {
            AssertStarted();
            return SwitchAwaiter(*this, Where);
        }

        // Run F on a pool worker. Posted work is tracked by the runtime's scope, so
        // Shutdown() drains it. F must be invocable as void() and be movable.
        template <class Fn>
        void Post(FrameKind Where, Fn F)
        {
            static_assert(std::is_invocable_r_v<void, Fn&>, "posted work must be void()");
            ErasedWork W{};
            W.Self    = new Fn(std::move(F));                       // caller's heap
            W.Invoke = [](void* S) noexcept { (*static_cast<Fn*>(S))(); };
            W.Destroy = [](void* S) noexcept { delete static_cast<Fn*>(S); };   // caller's heap
            PostErased(Where, W);
        }

        // Threads backing a pool; 0 for FrameKind::Main.
        [[nodiscard]] std::uint32_t PoolThreads(FrameKind Kind) noexcept;

        // Enqueue one schedule() hop on a pool; calls exactly one of Done's
        // trampolines. Compiled here, so the pool type never reaches the caller.
        //
        // The completion may run INLINE, before this call returns - that is what
        // happens once the runtime is shutting down. Nothing on this path may write
        // to the operation state afterwards: the resumed coroutine can destroy it.
        void PoolBegin(std::uint32_t WhichPool, ErasedDone Done) noexcept;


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

        // Advance exactly one frame, self-timed with a persistent FTimeRecorder, paced to
        // Cfg.FpsTarget (0 -> 60): a frame runs only once at least 1/FpsTarget seconds have elapsed
        // since the last real Tick, and dt passed to Tick is that accumulated elapsed time. Unlike
        // Runtime::Run() it does NOT block/wait - call it freely from a host loop; sub-interval calls
        // are cheap no-ops. Does nothing unless started & running.
        void RunOneFrame() noexcept;

        [[nodiscard]] const RuntimeConfig& Config() const noexcept
        {
            return Cfg;
        }

        // =====================================================================
        // Caller-managed task groups (cancellable sub-scopes)
        //
        // A caller owns an exec::async_scope and hands it here so the runtime
        // tracks its lifetime and drains it at Shutdown before freeing the pools.
        // Registration ref-counts per group, so N spawns into one group register
        // once; it auto-unregisters when the group goes empty (armed by observing
        // on_empty after a real empty->non-empty transition, so no register/
        // unregister race); a later spawn into the same group reuses/re-registers
        // it. The group object must outlive its registration (its dtor asserts
        // async_scope is empty). request_stop on the group cancels at the next
        // stop-checkpoint (a continues_on/schedule hop).
        // =====================================================================
        void RegisterGroup(AsyncScope& Group);
        void UnregisterGroup(AsyncScope& Group);
        [[nodiscard]] std::size_t DebugGroupCount() noexcept;

        // Spawn `Sndr` into a caller-owned scope, tracked as above. Mirrors the
        // global Spawn error policy. Defined in Task.h so scope.spawn is emitted
        // in the caller's module (async_scope op-state new/delete stay /MT-local).
        template <class Sndr>
        void SpawnInto(AsyncScope& Group, Sndr&& SndrArg, const char* Context = "<anonymous>");

    private:
        // Unstarted instance; Init() creates the resources.
        Runtime();

        void NamePoolThreads();

        // Out-of-line half of Post(): spawns the erased work item on the chosen pool.
        // Kept out of the header so exec::static_thread_pool is never named there.
        void PostErased(FrameKind Where, ErasedWork Work);

        // Create the frame of a pool and start its driver. Called on first use
        // of that pool's frame, so a runtime that does not use a pool frame
        // never starts the driver.
        std::shared_ptr<utilpp::Frame> CreatePoolFrame(FrameKind Kind);

        // The frame of a pool, created on first use.
        utilpp::Frame& PoolFrame(FrameKind Kind);

        // Wake the waiters of every pool frame with set_stopped.
        void StopPoolFrames() noexcept;

        // Wait until no pool-frame driver hop is in flight (DriverInFlight == 0). Called only
        // from Shutdown(), which has already request_stop'd the scope and drained it while the
        // workers are alive, so the count provably reaches zero and the last body's ~Released
        // notifies this. Event-driven (no sampling); a once-a-second heartbeat is logged while
        // waiting so a genuinely stuck frame callback is diagnosable rather than silent. Waits
        // until zero - a task that never completes is a caller bug, not something to wait out.
        void WaitForDriversToIdle() noexcept;

        // Wait until no caller sits between passing its started/not-shutting check and
        // finishing the synchronous use of TaskScope / IoPool / CpuPool (PostErased,
        // PoolBegin). A producer holds the count only across a non-blocking spawn (no user
        // callback runs while it is held), so this is a short yield spin that always reaches
        // zero. Closes the check-then-use race with Shutdown tearing those members down.
        void WaitProducersIdle() noexcept;

        // Arm a one-shot on_empty observer for a caller group. Runs after the group has
        // gone empty at least once since registration, so it only unregisters on a real
        // empty->non-empty->empty cycle (no check-arm race). Non-blocking.
        void ArmGroupEmptyWatcher(AsyncScope& Group);

        // Drain every registered caller group: request_stop, then wait for on_empty, so no
        // group work can hop onto the pools after Shutdown frees them. Called while the
        // process (and its worker threads) are healthy, so the wait terminates.
        void DrainGroups() noexcept;

        // Observer callback: the group reported empty. Unregister if nothing is pending
        // after this; otherwise (a spawn raced the empty) clear pending and re-arm.
        void OnGroupSettled(AsyncScope& Group) noexcept;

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
        // gone, in this order: frames stopped -> tasks drained -> driver handshake
        // drained -> timer thread joined (its destructor is the only public way;
        // armed timers complete with set_stopped) -> pools destroyed.
        // The pool-frame driver handshake: incremented on the timer thread
        // BEFORE the transfer onto the pool, decremented on the pool worker
        // after the transfer (and its enqueue) has completed. The handshake is
        // drained BEFORE the timer context is destroyed, because the last
        // statement of a driver body arms the next timer, and arming touches the
        // context.
        std::atomic_int DriverInFlight{ 0 };

        // Wake-up path for WaitForDriversToIdle. Hot path cost is one relaxed-ish
        // atomic load: the lock and the notify are only taken when somebody is
        // actually waiting, which happens during shutdown.
        std::atomic_bool DriverWaiting{ false };
        std::mutex DriverMtx;
        std::condition_variable DriverCv;

        std::unique_ptr<ThreadPool> IoPool;
        std::unique_ptr<ThreadPool> CpuPool;
        std::unique_ptr<::exec::timed_thread_context> TimerCtx;

        std::unique_ptr<AsyncScope> TaskScope;

        // Named serial streams. The map owns one reference to each node (the "registry"
        // ref); each outstanding SerialHandle owns another. A node frees its
        // single_thread_context only when the last of these goes, so ReleaseSerial cannot
        // dangle a scheduler a caller still holds. single_thread_context is non-movable, so
        // it lives behind a shared_ptr owned by the node.
        mutable std::mutex SerialMtx;
        std::unordered_map<std::string, SerialNode*> Serials;

        std::unique_ptr<utilpp::Frame> FrameState;

        // Drives RunOneFrame()'s dt. Reset at Init so the first frame's dt is measured from the
        // start of the run, not from singleton construction.
        FTimeRecorder OneFrameClock;
        // RunOneFrame() pacing interval (1/FpsTarget, FpsTarget 0 -> 60). Computed once in Init.
        std::chrono::steady_clock::duration OneFrameInterval{};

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

        // Monotonic shutdown state: Running -> Requested -> Started. Producers/drivers check
        // `State != Running` (reject new work, stop re-arming) as soon as a shutdown is
        // requested. Run() loops while `State == Running`. RequestShutDown() only promotes
        // Running->Requested; Shutdown()/~Runtime move it to Started, and only the call that
        // performs that transition runs the teardown (exchange == Started -> already done).
        enum class ShutState : std::uint8_t { Running = 0, Requested = 1, Started = 2 };
        std::atomic<ShutState> State{ ShutState::Running };

        // Producers currently between their guard check and finishing the synchronous use
        // of TaskScope / IoPool / CpuPool. See WaitProducersIdle.
        std::atomic<unsigned> ActiveProducers{ 0 };

        // Caller-managed groups: raw scope pointers owned by callers, tracked for
        // Shutdown draining. GroupRefs counts outstanding Register calls per group so
        // N spawns register once and it auto-unregisters when that count hits zero.
        // Caller-managed groups. Presence in the map == registered for Shutdown.
        // The bool is `pending`: a group stays registered until an on_empty observer,
        // connected when its active count was already >0, confirms it actually went
        // empty (a connect that saw it empty re-arms instead) -> covers a spawn that
        // raced with an earlier observer's empty event, so it can never be left
        // active-but-unregistered.
        std::mutex GroupsMtx;
        std::unordered_map<AsyncScope*, bool> GroupPending;
    };

    [[nodiscard]] inline Runtime& RT() noexcept
    {
        return Runtime::Get();
    }

    // =========================================================================
    // PoolHandle / PoolSender - a pool scheduler that is safe to hand out
    //
    // Why this exists: exec::static_thread_pool::schedule() walks the pool's own
    // std::vectors (NUMA -> thread index). With _ITERATOR_DEBUG_LEVEL=2 every iterator
    // registers itself in a container chain guarded by a per-CRT lock, and /MT gives
    // each module its own CRT - a consumer compiling that code and the library that
    // owns the pool would walk one chain under two locks (agent/README.md §7.2.3).
    //
    // A PoolHandle is just an index of a pool. schedule() returns a sender whose
    // enqueue goes through Runtime::PoolBegin, compiled into this library, so the pool
    // type never appears in the consumer. It satisfies stdexec::scheduler, so ex::on /
    // starts_on / continues_on / when_all behave as with the concrete scheduler, and
    // the pool backend (UTILPP_EXEC_POOL) can change without any caller noticing.
    // =========================================================================
    class PoolSender;

    class PoolHandle final
    {
    public:
        using scheduler_concept = stdexec::scheduler_tag;

        PoolHandle() noexcept = default;
        explicit constexpr PoolHandle(std::uint32_t InWhichPool) noexcept
            : WhichPool(InWhichPool)
        {
        }

        [[nodiscard]] auto schedule() const noexcept -> PoolSender;

        // The pool this names, as a Runtime::FrameKind value. Only RT().Io() and
        // RT().Cpu() construct a handle, so the numbering is not repeated here.
        [[nodiscard]] constexpr std::uint32_t pool_kind() const noexcept { return WhichPool; }

        bool operator==(const PoolHandle&) const = default;

    private:
        std::uint32_t WhichPool{ 0 };
    };

    class PoolSender final
    {
    public:
        using sender_concept = stdexec::sender_tag;

        explicit PoolSender(PoolHandle InHandle) noexcept : Handle(InHandle) {}

        template <class Rcvr>
        struct Op final
        {
            PoolHandle               H;
            std::decay_t<Rcvr>       R;

            static void OnValue(void* S) noexcept
            {
                stdexec::set_value(std::move(static_cast<Op*>(S)->R));
            }

            static void OnStopped(void* S) noexcept
            {
                stdexec::set_stopped(std::move(static_cast<Op*>(S)->R));
            }

            void start() noexcept
            {
                // 'this' is the operation's final address: start() runs after the
                // parent moved the state into its own storage.
                //
                // Nothing may be written to *this afterwards. PoolBegin can complete
                // the hop inline (shutting down), which resumes the awaiting
                // coroutine on this stack - and that coroutine destroys this
                // operation state before PoolBegin returns.
                RT().PoolBegin(H.pool_kind(), ErasedDone{ this, &OnValue, &OnStopped });
            }
        };

        template <class Rcvr>
        [[nodiscard]] auto connect(Rcvr R) const -> Op<Rcvr>
        {
            return Op<Rcvr>{ Handle, std::move(R) };
        }

        // Answering this is what lets adapters (and get_completion_scheduler) see the
        // hop as coming from a real scheduler.
        //
        // The vendored stdexec's scheduler concept (see __schedulers.hpp) does NOT
        // currently require this to satisfy stdexec::scheduler<PoolHandle>, so removing
        // it today compiles and passes tests. It is kept anyway because:
        //   (a) every other stdexec scheduler sender (static_thread_pool.hpp:366,
        //       thread_pool_base.hpp:835, run_loop.hpp, trampoline_scheduler.hpp,
        //       windows_thread_pool.hpp:1376) advertises the same property, so omitting
        //       it here would make PoolSender diverge from any real scheduler sender;
        //   (b) it establishes the semantic invariant
        //       get_completion_scheduler<set_value_t>(RT().Io().schedule()) == RT().Io(),
        //       which future adaptors (or a tightened scheduler concept) may rely on;
        //   (c) cost is a compile-time prop construction; no runtime overhead.
        [[nodiscard]] auto get_env() const noexcept
        {
            return stdexec::prop<stdexec::get_completion_scheduler_t<stdexec::set_value_t>,
                                 PoolHandle>{ stdexec::get_completion_scheduler<stdexec::set_value_t>,
                                              Handle };
        }

        template <class RcvrEnv>
        [[nodiscard]] static consteval auto get_completion_signatures() noexcept
            -> stdexec::completion_signatures<stdexec::set_value_t(),
                                              stdexec::set_stopped_t()>
        {
            return {};
        }

    private:
        PoolHandle Handle;
    };

    inline auto PoolHandle::schedule() const noexcept -> PoolSender
    {
        return PoolSender{ *this };
    }

    inline PoolHandle Runtime::Io() noexcept
    {
        AssertStarted();
        return PoolHandle{ static_cast<std::uint32_t>(FrameKind::Io) };
    }

    inline PoolHandle Runtime::Cpu() noexcept
    {
        AssertStarted();
        return PoolHandle{ static_cast<std::uint32_t>(FrameKind::Cpu) };
    }

    // =========================================================================
    // SerialHandle - shared ownership of a named serial stream
    //
    // Replaces handing out a raw scheduler that pointed into a context the runtime could
    // destroy under it (ReleaseSerial erased the map entry immediately). A handle shares
    // ownership: the single_thread_context lives until both the registry entry and every
    // handle are gone. The handle only carries an opaque node pointer; all shared_ptr work
    // is done in the runtime's module, so no shared_ptr is constructed/destroyed in a
    // consumer (which would be a cross-CRT free under /MT).
    // =========================================================================
    class SerialHandle final
    {
    public:
        using scheduler_concept = stdexec::scheduler_tag;

        SerialHandle() noexcept = default;

        SerialHandle(const SerialHandle& O) : Node(O.Node)
        {
            if (Node != nullptr) Runtime::SerialAddRef(Node);
        }
        SerialHandle(SerialHandle&& O) noexcept : Node(O.Node) { O.Node = nullptr; }

        SerialHandle& operator=(const SerialHandle& O)
        {
            if (this != &O)
            {
                if (Node != nullptr) Runtime::SerialRelease(Node);
                Node = O.Node;
                if (Node != nullptr) Runtime::SerialAddRef(Node);
            }
            return *this;
        }
        SerialHandle& operator=(SerialHandle&& O) noexcept
        {
            if (this != &O)
            {
                if (Node != nullptr) Runtime::SerialRelease(Node);
                Node = O.Node;
                O.Node = nullptr;
            }
            return *this;
        }

        ~SerialHandle()
        {
            if (Node != nullptr) Runtime::SerialRelease(Node);
        }

        // schedule() must yield a SENDER (the concept's contract), so it delegates to the
        // stream scheduler's own schedule(). The scheduler itself is built in the runtime's
        // module, so a consumer never instantiates single_thread_context.
        [[nodiscard]] auto schedule() const noexcept
        {
            return Runtime::SerialGetScheduler(Node).schedule();
        }

        // The underlying stream scheduler, for callers that want to pass it to a stdexec
        // adaptor directly (some adaptor forms constrain on the concrete scheduler type).
        [[nodiscard]] SerialScheduler scheduler() const noexcept
        {
            return Runtime::SerialGetScheduler(Node);
        }

        [[nodiscard]] bool valid() const noexcept { return Node != nullptr; }
        explicit operator bool() const noexcept { return Node != nullptr; }

        // Two handles are equal iff they name the same stream node.
        bool operator==(const SerialHandle& O) const noexcept { return Node == O.Node; }

    private:
        friend class Runtime;
        explicit SerialHandle(Runtime::SerialNode* N) noexcept : Node(N) {}
        Runtime::SerialNode* Node{ nullptr };
    };

}  // namespace utilpp
