#pragma once

#include <task_manager_export_defs.h>

#include <simple_os_defs.h>
#include <TimeRecorder.h>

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

#if UTILPP_EXEC_POOL_ASIO
    using ThreadPool   = ::exec::asio::asio_thread_pool;
#else
    using ThreadPool   = ::exec::static_thread_pool;
#endif

    using PoolScheduler = decltype(std::declval<ThreadPool&>().get_scheduler());
    using TimedScheduler = ::exec::timed_thread_scheduler;
    using SerialContext = ::exec::single_thread_context;
    using AsyncScope    = ::exec::async_scope;

    using MainSchedulerT = MainScheduler;
    using MainSchedulerHandle = MainScheduler::Scheduler;

    using SerialScheduler = decltype(std::declval<SerialContext&>().get_scheduler());

    using StopSource = stdexec::inplace_stop_source;
    using StopToken  = stdexec::inplace_stop_token;

    struct RuntimeConfig
    {
        std::uint32_t IoThreads{ 4 };                     // IO pool size
        std::uint32_t CpuThreads{ 0 };                    // 0 = hardware_concurrency

        ::exec::bwos_params PoolParams{};                 // pool work-stealing tuning

        bool NameThreads{ true };                         // SetThreadDescription names
        std::wstring ThreadNamePrefix{ L"utilpp" };

        std::chrono::steady_clock::duration MainPumpBudget{
            std::chrono::milliseconds{ 33 }
        };                                                // per-Tick MainLoop.PumpFor budget

        std::chrono::milliseconds IoFramePeriod{ 16 };    // pool-frame advance period
        std::chrono::milliseconds CpuFramePeriod{ 16 };

        unsigned FpsTarget{ 60 };                         // Run()/RunOneFrame() pacing
    };

    struct ErasedDone
    {
        void* Self{ nullptr };
        void (*SetValue)(void*) noexcept{ nullptr };
        void (*SetStopped)(void*) noexcept{ nullptr };
    };

    class PoolHandle;
    class SerialHandle;

    // co_await awaiter for "continue on main": inline pass when already there,
    // otherwise enqueued via MainScheduler::schedule. Result false = stopped/error
    // (runtime shutting down).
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
                Result = true;
                return true;
            }
            return false;
        }

        void await_suspend(std::coroutine_handle<> H) noexcept
        {
            Handle = H;
            Op.start();
        }

        bool await_resume() const noexcept { return Result; }
    };

    // Process runtime: main scheduler + IO/Cpu pools + timer + task scope + frames.
    // Singleton per linked module (a static link embeds one instance per module).
    // Flow: Init on the process main thread (binds it) -> host drives Run()/Tick()/
    // RunOneFrame() -> RequestShutDown flips state (non-blocking; Run() exits at its
    // next check and calls Shutdown()) -> Shutdown drains scope/groups/driver handshakes,
    // then frees timer and pools. ~Runtime without Shutdown does NOT wait.
    class TASK_MANAGER_EXPORT Runtime
    {
    public:

        template <typename T> friend struct ::TClassSingletonHelper;

        Runtime& Init(const RuntimeConfig& Config = {});

        [[nodiscard]] static Runtime& Get() noexcept;

        [[nodiscard]] static bool IsInitialized() noexcept;

        // Ordered teardown (see class flow). Safe to call twice; only the first runs.
        static void Shutdown();

        // Running -> Requested only; no teardown here. Thread-safe.
        static void RequestShutDown();

        // Main-thread frame loop: Tick at ~Cfg.FpsTarget until state leaves Running,
        // then Shutdown(). Returns on the thread that called it.
        static void Run();

        Runtime(const Runtime&) = delete;
        Runtime& operator=(const Runtime&) = delete;
        Runtime(Runtime&&) = delete;
        Runtime& operator=(Runtime&&) = delete;

        ~Runtime();

        [[nodiscard]] MainSchedulerHandle Main() noexcept   // explicit hop to main
        {
            AssertStarted();
            return MainLoop.GetScheduler();
        }

        [[nodiscard]] MainScheduler& MainRaw() noexcept
        {
            AssertStarted();
            return MainLoop;
        }

        // co_await RT().EnsureMain(): true = now on main; false = runtime stopping.
        [[nodiscard]] EnsureMainAwaiter EnsureMain() noexcept
        {
            AssertStarted();
            return EnsureMainAwaiter{ MainLoop };
        }

        [[nodiscard]] PoolHandle Io() noexcept;

        [[nodiscard]] PoolHandle Cpu() noexcept;

#if UTILPP_TEST_EXPOSE_POOL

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

        [[nodiscard]] TimedScheduler Timer() noexcept
        {
            AssertStarted();
            // Assert text meaning: timer context already freed -> Shutdown() ran;
            // a timer scheduled now would never fire.
            assert(TimerCtx != nullptr && "Timer() after Shutdown()");
            return TimerCtx->get_scheduler();
        }

        // Named single-thread contexts, ref-counted: Serial() add-refs, ReleaseSerial()
        // releases; the last release destroys the context.
        [[nodiscard]] SerialHandle Serial(std::string_view Name);

        void ReleaseSerial(std::string_view Name);

        struct SerialNode;
        static void SerialAddRef(SerialNode* N) noexcept;
        static void SerialRelease(SerialNode* N) noexcept;
        [[nodiscard]] static SerialScheduler SerialGetScheduler(SerialNode* N) noexcept;

        [[nodiscard]] utilpp::Frame& Frame() noexcept   // main frame
        {
            return *FrameState;
        }

        // Main = host-driven (Tick/RunOneFrame); Io/Cpu = pool-hosted frames advanced
        // by timer-armed pool jobs (created on first use).
        enum class FrameKind : std::uint8_t
        {
            Main,
            Io,
            Cpu,
        };

        [[nodiscard]] utilpp::Frame& Frame(FrameKind Kind);

        struct ErasedWork
        {
            void* Self{ nullptr };
            void (*Invoke)(void* Self) noexcept{ nullptr };
            void (*Destroy)(void* Self) noexcept{ nullptr };
        };

        // Queue one-shot work onto a frame's thread (runs at the frame's next advance).
        template <class Fn>
        void Post(FrameKind Where, Fn F)
        {
            // Assert text meaning: Post payload must be callable as void(); a
            // parametered/returning callable has no dispatch signature here.
            static_assert(std::is_invocable_r_v<void, Fn&>, "posted work must be void()");
            ErasedWork W{};
            W.Self    = new Fn(std::move(F));
            W.Invoke = [](void* S) noexcept { (*static_cast<Fn*>(S))(); };
            W.Destroy = [](void* S) noexcept { delete static_cast<Fn*>(S); };
            PostErased(Where, W);
        }

        [[nodiscard]] std::uint32_t PoolThreads(FrameKind Kind) noexcept;

        // Pool hop entry: producer-counted enqueue into the pool. Once the runtime is
        // shutting down the completion may run INLINE, before this call returns.
        void PoolBegin(std::uint32_t WhichPool, ErasedDone Done) noexcept;

        // Runtime task scope (Spawn attaches here). Assert text meaning: scope freed
        // after Shutdown - spawning now would never be drained.
        [[nodiscard]] AsyncScope& Scope() noexcept
        {
            AssertStarted();
            assert(TaskScope && "the task scope has been destroyed: the runtime has been shut down");
            return *TaskScope;
        }

        // Stopped by Shutdown before the drain: handed to tasks so in-flight work unwinds.
        [[nodiscard]] StopToken GlobalStopToken() const noexcept
        {
            AssertStarted();
            return TaskScope->get_stop_token();
        }

        // Advance the main frame, then PumpFor(MainPumpBudget). Main thread only.
        void Tick(float DeltaSeconds);

        // One paced Tick (>= 1/FpsTarget since last); cheap no-op when not due or not running.
        void RunOneFrame() noexcept;

        [[nodiscard]] const RuntimeConfig& Config() const noexcept
        {
            return Cfg;
        }

        // Caller-managed task groups: RegisterGroup arms an empty-watcher that
        // auto-unregisters on a real empty; Shutdown drains still-registered groups
        // before releasing the pools. SpawnInto = spawn + register (see Task.h).
        void RegisterGroup(AsyncScope& Group);
        void UnregisterGroup(AsyncScope& Group);
        [[nodiscard]] std::size_t DebugGroupCount() noexcept;

        template <class Sndr>
        void SpawnInto(AsyncScope& Group, Sndr&& SndrArg, const char* Context = "<anonymous>");

    private:

        Runtime();

        void NamePoolThreads();

        void PostErased(FrameKind Where, ErasedWork Work);

        std::shared_ptr<utilpp::Frame> CreatePoolFrame(FrameKind Kind);

        utilpp::Frame& PoolFrame(FrameKind Kind);

        void StopPoolFrames() noexcept;

        void WaitForDriversToIdle() noexcept;

        void WaitProducersIdle() noexcept;

        void ArmGroupEmptyWatcher(AsyncScope& Group);

        void DrainGroups() noexcept;

        void OnGroupSettled(AsyncScope& Group) noexcept;

        void SchedulePoolFrameAdvance(std::shared_ptr<utilpp::Frame> F, PoolScheduler Pool,
                                      std::chrono::steady_clock::duration Period);

        void AssertStarted() const noexcept
        {
            // Assert text meaning: any RT() use before Init() - call RT().Init() once,
            // on the process main thread (that thread becomes "main").
            assert(Started.load(std::memory_order_acquire)
                && "Runtime is not initialized; call utilpp::RT().Init() on the main thread first");
        }

        [[nodiscard]] bool IsStarted() const noexcept
        {
            return Started.load(std::memory_order_acquire);
        }

        RuntimeConfig Cfg;

        MainScheduler MainLoop;

        std::atomic_int DriverInFlight{ 0 };

        std::atomic_bool DriverWaiting{ false };
        std::mutex DriverMtx;
        std::condition_variable DriverCv;

        std::unique_ptr<ThreadPool> IoPool;
        std::unique_ptr<ThreadPool> CpuPool;
        std::unique_ptr<::exec::timed_thread_context> TimerCtx;

        std::unique_ptr<AsyncScope> TaskScope;

        mutable std::mutex SerialMtx;
        std::unordered_map<std::string, SerialNode*> Serials;

        std::unique_ptr<utilpp::Frame> FrameState;

        FTimeRecorder OneFrameClock;

        std::chrono::steady_clock::duration OneFrameInterval{};

        std::optional<PoolScheduler> IoFrameSched;
        std::optional<PoolScheduler> CpuFrameSched;

        mutable std::mutex PoolFrameMtx;
        std::shared_ptr<utilpp::Frame> IoFrameState;
        std::shared_ptr<utilpp::Frame> CpuFrameState;

        std::atomic_bool Started{ false };

        enum class ShutState : std::uint8_t { Running = 0, Requested = 1, Started = 2 };
        std::atomic<ShutState> State{ ShutState::Running };

        std::atomic<unsigned> ActiveProducers{ 0 };

        std::mutex GroupsMtx;
        std::unordered_map<AsyncScope*, bool> GroupPending;
    };

    [[nodiscard]] inline Runtime& RT() noexcept
    {
        return Runtime::Get();
    }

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
                auto* o = static_cast<Op*>(S);
                // Re-check the external stop source at run time: a stop requested while this
                // hop sat in the pool queue still delivers set_stopped (mirrors MainScheduler,
                // which checks at pop). R is alive here because the coroutine is suspended.
                const auto Token = stdexec::get_stop_token(stdexec::get_env(o->R));
                if constexpr (!stdexec::unstoppable_token<decltype(Token)>)
                {
                    if (Token.stop_requested())
                    {
                        stdexec::set_stopped(std::move(o->R));
                        return;
                    }
                }
                stdexec::set_value(std::move(o->R));
            }

            static void OnStopped(void* S) noexcept
            {
                stdexec::set_stopped(std::move(static_cast<Op*>(S)->R));
            }

            void start() noexcept
            {
                // Priority: consult the external stop source before dispatching, so an
                // already-requested cancellation short-circuits to set_stopped without
                // touching the pool. (Runtime shutdown latch is still handled in PoolBegin.)
                const auto Token = stdexec::get_stop_token(stdexec::get_env(R));
                if constexpr (!stdexec::unstoppable_token<decltype(Token)>)
                {
                    if (Token.stop_requested())
                    {
                        stdexec::set_stopped(std::move(R));
                        return;
                    }
                }
                // PoolBegin: enqueues unless the runtime is stopping, then may complete
                // inline (set_stopped) on THIS thread before returning.
                RT().PoolBegin(H.pool_kind(), ErasedDone{ this, &OnValue, &OnStopped });
            }
        };

        template <class Rcvr>
        [[nodiscard]] auto connect(Rcvr R) const -> Op<Rcvr>
        {
            return Op<Rcvr>{ Handle, std::move(R) };
        }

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

        [[nodiscard]] auto schedule() const noexcept
        {
            return Runtime::SerialGetScheduler(Node).schedule();
        }

        [[nodiscard]] SerialScheduler scheduler() const noexcept
        {
            return Runtime::SerialGetScheduler(Node);
        }

        [[nodiscard]] bool valid() const noexcept { return Node != nullptr; }
        explicit operator bool() const noexcept { return Node != nullptr; }

        bool operator==(const SerialHandle& O) const noexcept { return Node == O.Node; }

    private:
        friend class Runtime;
        explicit SerialHandle(Runtime::SerialNode* N) noexcept : Node(N) {}
        Runtime::SerialNode* Node{ nullptr };
    };

}
