#include <Exec/Runtime.h>
#include <Exec/Frame.h>
#include <Exec/Diag.h>

#include "ThreadNaming.h"

#include <exec/start_detached.hpp>
#include <stdexec/execution.hpp>

#include <LoggerHelper.h>

#if defined(_WIN32)
#include <Windows.h>
#include <crtdbg.h>
#include <dbghelp.h>
#endif

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>

namespace utilpp
{
#if defined(_WIN32)
    namespace
    {
        constexpr DWORD kFatalExceptionCodes[] = {
            EXCEPTION_ACCESS_VIOLATION,
            EXCEPTION_DATATYPE_MISALIGNMENT,
            EXCEPTION_ILLEGAL_INSTRUCTION,
            EXCEPTION_IN_PAGE_ERROR,
            EXCEPTION_INT_DIVIDE_BY_ZERO,
            EXCEPTION_INT_OVERFLOW,
            EXCEPTION_PRIV_INSTRUCTION,
            EXCEPTION_FLT_DIVIDE_BY_ZERO,
            EXCEPTION_FLT_OVERFLOW,
            EXCEPTION_FLT_STACK_CHECK,
            EXCEPTION_FLT_UNDERFLOW,
        };

        bool IsFatalException(DWORD Code) noexcept
        {
            for (DWORD Fatal : kFatalExceptionCodes)
            {
                if (Code == Fatal)
                {
                    return true;
                }
            }
            return false;
        }

        // Terminates the process without going through the unhandled-exception
        // path. That path is what opens the "program has stopped working" box
        // and the Visual Studio just-in-time debugger prompt.
        void TerminateQuietly(const char* What) noexcept
        {
            std::fprintf(stderr, "[exec] %s - terminating the process quietly\n", What);
            std::fflush(stderr);
            ::TerminateProcess(::GetCurrentProcess(), 3);
        }

        // ---------------------------------------------------------------------
        // Stack dump for the failure path.
        //
        // dbghelp is loaded when the module is loaded, not from the crash
        // handler: a crash can happen while the loader lock is held, and
        // LoadLibrary would fail there. Loading it dynamically keeps the module
        // free of a link-time dependency on dbghelp.
        // ---------------------------------------------------------------------
        using SymInitializeFn  = BOOL(WINAPI*)(HANDLE, PCSTR, BOOL);
        using SymFromAddrFn    = BOOL(WINAPI*)(HANDLE, DWORD64, DWORD64*, PVOID);
        using SymCleanupFn     = BOOL(WINAPI*)(HANDLE);
        using SymSetOptionsFn  = DWORD(WINAPI*)(DWORD);
        using SymFunctionTableFn = BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD64, PDWORD64);
        using SymGetModuleBaseFn = DWORD64(WINAPI*)(HANDLE, DWORD64);
        using SymLoadModuleExFn = DWORD64(WINAPI*)(HANDLE, HANDLE, PCSTR, DWORD, DWORD,
                                                   PMODLOAD_DATA, DWORD);
        using StackWalkFn      = BOOL(WINAPI*)(DWORD64, HANDLE, HANDLE, LPSTACKFRAME64,
                                                PVOID, PVOID, SymFunctionTableFn,
                                                SymGetModuleBaseFn, PVOID);

        HMODULE         g_Dbghelp = nullptr;
        SymInitializeFn g_SymInit = nullptr;
        SymFromAddrFn   g_SymFrom = nullptr;
        SymCleanupFn    g_SymDone = nullptr;
        SymSetOptionsFn g_SymOpts = nullptr;
        SymFunctionTableFn g_SymFuncTable = nullptr;
        SymGetModuleBaseFn g_SymModuleBase = nullptr;
        SymLoadModuleExFn g_SymLoadModule = nullptr;
        StackWalkFn     g_StackWalk = nullptr;
        bool            g_SymbolsReady = false;

        void InitSymbols() noexcept
        {
            if (g_Dbghelp != nullptr)
            {
                return;
            }

            // The dbghelp that ships with Windows is often too old to read a
            // current toolchain's PDB, so the copy from the installed SDK is
            // preferred; the system one is the fallback.
            //
            // Loaded on demand (at the first crash) rather than when the module
            // is loaded: doing it at load time walks every module of the
            // process, which is not free and is not worth it for a path that
            // usually never runs.
            static constexpr wchar_t kSdkDbgHelp[] =
                L"C:\\Program Files (x86)\\Windows Kits\\10\\Debuggers\\x64\\dbghelp.dll";
            g_Dbghelp = ::LoadLibraryW(kSdkDbgHelp);
            if (g_Dbghelp == nullptr)
            {
                g_Dbghelp = ::LoadLibraryW(L"dbghelp.dll");
            }
            if (g_Dbghelp == nullptr)
            {
                return;
            }

            g_SymInit = reinterpret_cast<SymInitializeFn>(::GetProcAddress(g_Dbghelp, "SymInitialize"));
            g_SymFrom = reinterpret_cast<SymFromAddrFn>(::GetProcAddress(g_Dbghelp, "SymFromAddr"));
            g_SymDone = reinterpret_cast<SymCleanupFn>(::GetProcAddress(g_Dbghelp, "SymCleanup"));
            g_SymOpts = reinterpret_cast<SymSetOptionsFn>(::GetProcAddress(g_Dbghelp, "SymSetOptions"));
            g_SymFuncTable =
                reinterpret_cast<SymFunctionTableFn>(::GetProcAddress(g_Dbghelp, "SymFunctionTableAccess64"));
            g_SymModuleBase =
                reinterpret_cast<SymGetModuleBaseFn>(::GetProcAddress(g_Dbghelp, "SymGetModuleBase64"));
            g_SymLoadModule =
                reinterpret_cast<SymLoadModuleExFn>(::GetProcAddress(g_Dbghelp, "SymLoadModuleEx"));
            g_StackWalk = reinterpret_cast<StackWalkFn>(::GetProcAddress(g_Dbghelp, "StackWalk64"));

            if (g_SymInit != nullptr && g_SymFrom != nullptr)
            {
                if (g_SymOpts != nullptr)
                {
                    g_SymOpts(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
                }
                // The PDBs sit next to the binaries; the CRT's own symbols are not
                // available offline, so those frames stay unresolved on purpose.
                g_SymbolsReady = g_SymInit(::GetCurrentProcess(), nullptr, TRUE) != FALSE;

                // DbgHelp does not register the modules of a process it did not
                // debug, so they have to be loaded explicitly for their symbols to
                // be found.
                if (g_SymbolsReady && g_SymLoadModule != nullptr)
                {
                    char Path[MAX_PATH] = {};
                    ::GetModuleFileNameA(nullptr, Path, MAX_PATH);
                    g_SymLoadModule(::GetCurrentProcess(), nullptr, Path, 0, 0, nullptr, 0);

                    HMODULE Self = nullptr;
                    if (::GetModuleHandleExA(
                            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                                | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(&InitSymbols), &Self) != 0)
                    {
                        ::GetModuleFileNameA(Self, Path, MAX_PATH);
                        g_SymLoadModule(::GetCurrentProcess(), nullptr, Path, 0, 0, nullptr, 0);
                    }
                }
            }
        }

        void PrintFrame(const char* Prefix, DWORD64 Address) noexcept
        {
            char Name[512] = {};
            DWORD64 Displacement = 0;
            if (g_SymbolsReady && g_SymFrom != nullptr
                && g_SymFrom(::GetCurrentProcess(), Address, &Displacement, Name) != FALSE)
            {
                std::fprintf(stderr, "    %s %s + 0x%llx\n", Prefix, Name,
                             static_cast<unsigned long long>(Displacement));
                return;
            }

            HMODULE Module = nullptr;
            char Path[MAX_PATH] = {};
            unsigned long long Offset = 0;
            if (::GetModuleHandleExA(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCSTR>(static_cast<uintptr_t>(Address)), &Module) != 0)
            {
                ::GetModuleFileNameA(Module, Path, MAX_PATH);
                Offset = static_cast<unsigned long long>(Address)
                    - reinterpret_cast<unsigned long long>(reinterpret_cast<unsigned char*>(Module));
            }
            std::fprintf(stderr, "    %s %s+0x%llx  %s\n", Prefix, Path, Offset, Path);
        }

        // Walks the stack of the faulting context, not the handler's own stack:
        // the handler runs inside the exception dispatch, and its frames say
        // nothing about where the fault happened.
        void DumpFaultingStack(const EXCEPTION_POINTERS* Info) noexcept
        {
            if (Info == nullptr || Info->ContextRecord == nullptr || g_StackWalk == nullptr
                || g_SymFuncTable == nullptr || g_SymModuleBase == nullptr)
            {
                return;
            }

            CONTEXT Context = *Info->ContextRecord;
            STACKFRAME64 Frame = {};
            Frame.AddrPC.Offset = Context.Rip;
            Frame.AddrPC.Mode = AddrModeFlat;
            Frame.AddrStack.Offset = Context.Rsp;
            Frame.AddrStack.Mode = AddrModeFlat;
            Frame.AddrFrame.Offset = Context.Rbp;
            Frame.AddrFrame.Mode = AddrModeFlat;

            for (int i = 0; i < 40; ++i)
            {
                if (g_StackWalk(IMAGE_FILE_MACHINE_AMD64, ::GetCurrentProcess(), ::GetCurrentThread(),
                                &Frame, &Context, nullptr, g_SymFuncTable, g_SymModuleBase, nullptr) == 0)
                {
                    break;
                }
                if (Frame.AddrPC.Offset == 0)
                {
                    break;
                }
                char Prefix[16];
                std::snprintf(Prefix, sizeof(Prefix), "#%d", i);
                PrintFrame(Prefix, Frame.AddrPC.Offset);
            }
        }

        void DumpStack(const char* What) noexcept
        {
            InitSymbols();

            std::fprintf(stderr, "[exec] %s - stack:\n", What);
            std::fprintf(stderr, "[exec] symbols: dbghelp=%p ready=%d\n",
                         static_cast<void*>(g_Dbghelp), g_SymbolsReady ? 1 : 0);
            std::fflush(stderr);

            void* Frames[48] = {};
            const USHORT Captured = ::CaptureStackBackTrace(0, 48, Frames, nullptr);
            for (USHORT i = 0; i < Captured; ++i)
            {
                char Prefix[16];
                std::snprintf(Prefix, sizeof(Prefix), "#%u", i);
                PrintFrame(Prefix, reinterpret_cast<DWORD64>(Frames[i]));
            }
            std::fflush(stderr);
        }

        // The debug heap reports a corrupted block through the CRT report
        // mechanism, not through an exception - so the vectored handler never
        // sees it. This hook prints where the report came from.
        int __cdecl OnCrtReport(int Type, char* Message, int* User)
        {
            (void)User;
            static const char* kNames[] = { "?", "?", "assert", "error", "warn" };
            const char* Name = (Type >= 0 && Type < 5) ? kNames[Type] : "?";
            std::fprintf(stderr, "[exec] CRT report (%s): %s\n", Name, Message ? Message : "");
            std::fflush(stderr);
            DumpStack("CRT report");
            return 0;       // let the CRT continue its normal handling
        }

        LONG WINAPI OnVectoredException(EXCEPTION_POINTERS* Info)
        {
            if (Info == nullptr || Info->ExceptionRecord == nullptr)
            {
                return EXCEPTION_CONTINUE_SEARCH;
            }

            const DWORD Code = Info->ExceptionRecord->ExceptionCode;

            if (Code == EXCEPTION_BREAKPOINT)
            {
                // A CRT debug assertion. The CRT already printed the message
                // (its report mode is the console), so the breakpoint only has
                // to keep the process from opening a window.
                //
                // The process is terminated instead of continued: the heap may
                // already be damaged, and running on is how a failing run turns
                // into a hung one.
                DumpStack("EXCEPTION_BREAKPOINT (CRT debug assertion)");
                DumpFaultingStack(Info);
                TerminateQuietly("EXCEPTION_BREAKPOINT (CRT debug assertion)");
                return EXCEPTION_CONTINUE_EXECUTION;
            }

            if (Code == EXCEPTION_STACK_OVERFLOW)
            {
                // No stack left to format a message on.
                ::TerminateProcess(::GetCurrentProcess(), 3);
                return EXCEPTION_CONTINUE_EXECUTION;
            }

            if (IsFatalException(Code))
            {
                // Heap corruption surfaces here as an access violation. Handling
                // it in this process keeps it away from WER and the JIT prompt.
                char What[64];
                std::snprintf(What, sizeof(What), "fatal exception 0x%08lX",
                              static_cast<unsigned long>(Code));
                DumpStack(What);
                DumpFaultingStack(Info);
                TerminateQuietly(What);
                return EXCEPTION_CONTINUE_EXECUTION;
            }

            return EXCEPTION_CONTINUE_SEARCH;
        }

        // Last line of defence: anything that still reaches the unhandled
        // exception path is terminated here instead of being handed to Windows.
        LONG WINAPI OnUnhandledException(EXCEPTION_POINTERS* Info)
        {
            const DWORD Code = (Info != nullptr && Info->ExceptionRecord != nullptr)
                ? Info->ExceptionRecord->ExceptionCode
                : 0;

            char What[64];
            std::snprintf(What, sizeof(What), "unhandled exception 0x%08lX",
                          static_cast<unsigned long>(Code));
            TerminateQuietly(What);
            return TRUE;           // handled: the default handler never runs
        }
    }
#endif

    void Runtime::EnableSilentCrashes()
    {
#if defined(_WIN32)
        // Silent by default: a failing build must not put a window on someone's
        // desktop. UTILPP_SILENT_CRASHES=0 restores the normal behaviour (break
        // into the debugger), which is what you want when debugging on purpose.
        //
        // Active in release builds too: the failure mode this guards against
        // (a corrupted heap) is not a debug-only problem.
        const char* Override = std::getenv("UTILPP_SILENT_CRASHES");
        bool Silent = true;
        if (Override != nullptr
            && (Override[0] == '0' || Override[0] == 'n' || Override[0] == 'N'))
        {
            Silent = false;      // never swallow
        }

        if (!Silent)
        {
            return;
        }

        // No "program has stopped working" box.
        ::SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);

        // CRT reports go to stdout, not to a message box.
        //
        // _WRITE_ABORT_MSG only: _CALL_REPORTFAULT would make abort() call
        // ReportFault(), which is the Windows Error Reporting path - the very
        // thing that opens a dialog on someone's desktop.
        _set_abort_behavior(0, _WRITE_ABORT_MSG);
        _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDOUT);
        _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDOUT);
        _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDOUT);

        // A corrupted heap block is reported through the CRT report mechanism,
        // not through an exception, so the vectored handler never sees it. Hook
        // the reports to print where they come from.
        _CrtSetReportHook(&OnCrtReport);

        // EXCEPTION_VECTORED_HANDLER_FIRST: the exception is handled before a
        // debugger or the default handler can break on it.
        ::AddVectoredExceptionHandler(1, &OnVectoredException);

        // Nothing that reaches the unhandled-exception path may reach Windows:
        // that is what offers the just-in-time debugger.
        ::SetUnhandledExceptionFilter(&OnUnhandledException);
#endif
    }

#if defined(_WIN32)
    namespace
    {
        // Installed when the runtime is loaded, so every process that links it
        // (the application included) fails the same way: no dialog on a
        // developer's desktop.
        struct SilentCrashInstaller
        {
            SilentCrashInstaller()
            {
                Runtime::EnableSilentCrashes();
            }
        };
        const SilentCrashInstaller g_SilentCrashInstaller;
    }
#endif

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

        if (TimerCtx)
        {
            TimerCtx.reset();            // joins the timer thread
        }

        {
            const auto DrainDeadline = std::chrono::steady_clock::now() + Cfg.ShutdownTimeout;
            while (DriverInFlight.load(std::memory_order_acquire) > 0
                   && std::chrono::steady_clock::now() < DrainDeadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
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
                  Self->DriverInFlight.fetch_sub(1, std::memory_order_acq_rel);
                  if (F->IsStopped())
                  {
                      return;   // the frame was stopped: do not re-arm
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

        // 6. Stop the timer context. Its destructor is the only public way to
        //    stop the timer thread: the armed timers complete with set_stopped
        //    instead of firing, so no timer completion can transfer onto a pool
        //    that is about to go away.
        Self.TimerCtx.reset();

        // 7. Now that no producer can reach the pools any more, destroy them.
        //    Every producer is accounted for:
        //      - the pool-frame drivers: stopped in step 1, and their armed
        //        timers are cancelled in step 6;
        //      - the tasks' exit cleanups: run in step 5, while the pools are
        //        alive;
        //      - anything else holding a PoolScheduler: the runtime is shut
        //        down, so there is nothing left to schedule.
        // 7. Destroy the pools. The timer thread is gone (step 6 joined it) and
        //    the driver handshake brackets every transfer, so drain the counter
        //    as a belt-and-braces check: a non-zero count here would mean an
        //    enqueue is still in flight against a pool about to be destructed.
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
                                      "Runtime::Shutdown: driver handshake did not drain; "
                                      "destroying the pools anyway");
            }
        }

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
