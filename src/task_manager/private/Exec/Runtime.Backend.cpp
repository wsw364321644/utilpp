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

        // Backend-generic: a thread names itself the first time it runs one of these
        // tasks, so no per-thread scheduler handle is needed (the asio backend has
        // none). Posts are repeated in rounds until every worker has reported in,
        // because with work stealing a single round can leave an idle worker
        // untouched - the loop's exit condition IS the coverage guarantee, bounded by
        // the budget below. The index comes from a counter taken at first naming, so
        // the names are stable (utilppIO-0, utilppCPU-3, ...) without depending on
        // thread identity or creation order.
        auto NamePool = [this](ThreadPool& Pool, std::string_view Tag)
        {
            const std::uint32_t N = Pool.available_parallelism();
            if (N == 0)
            {
                return;
            }
            const std::wstring Prefix = Cfg.ThreadNamePrefix;
            const std::string TagStr(Tag);
            auto Seq = std::make_shared<std::atomic_uint>(0);

            auto Arm = [this, &Pool, Prefix, TagStr, Seq]()
            {
                ::exec::start_detached(
                    stdexec::starts_on(Pool.get_scheduler(),
                                       stdexec::just() | stdexec::then(
                                           [Prefix, TagStr, Seq]() noexcept {
                                               if (!detail::IsCurrentThreadNamed())
                                               {
                                                   detail::NameCurrentThreadOnce(
                                                       Prefix, TagStr,
                                                       Seq->fetch_add(1, std::memory_order_relaxed));
                                               }
                                           })));
            };

            const auto Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
            while (Seq->load(std::memory_order_relaxed) < N
                   && std::chrono::steady_clock::now() < Deadline)
            {
                for (std::uint32_t i = 0; i < N; ++i)
                {
                    Arm();
                }
                const auto Round = std::chrono::steady_clock::now() + std::chrono::milliseconds(15);
                while (Seq->load(std::memory_order_relaxed) < N
                       && std::chrono::steady_clock::now() < Round)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        };

        NamePool(*IoPool, "IO");
        NamePool(*CpuPool, "CPU");
    }

    // -------------------------------------------------------------------------
    // Post / Switch - the only pool entry points
    //
    // Everything that names exec::static_thread_pool lives here, so the pool's
    // schedule() (and the checked-iterator bookkeeping it performs on the pool's own
    // vectors) is compiled in exactly one module. The work item itself was allocated
    // by the caller and is freed by the caller's Destroy thunk.
    // -------------------------------------------------------------------------
    void Runtime::PostErased(FrameKind Where, ErasedWork Work)
    {
        // Announce as a producer BEFORE reading the flags (seq_cst on both sides pairs
        // with Shutdown's seq_cst exchange + WaitProducersIdle), so Shutdown either sees
        // this count and waits, or this read sees State != Running and backs off. Holding it
        // across the TaskScope->spawn below is what prevents the check-then-use race.
        ActiveProducers.fetch_add(1, std::memory_order_seq_cst);
        if (Work.Invoke == nullptr || !IsStarted()
            || State.load(std::memory_order_seq_cst) != ShutState::Running)
        {
            ActiveProducers.fetch_sub(1, std::memory_order_seq_cst);
            if (Work.Destroy != nullptr)
            {
                Work.Destroy(Work.Self);
            }
            return;
        }

        // Owned by the runtime for the life of the hop; deleted by the task itself. Posted
        // work is a detached task, so a throwing callable is logged here (the detached-task
        // error policy), not compile-time rejected like a frame callback.
        auto* Holder = new ErasedWork(Work);
        auto Run = [Holder]() noexcept {
            try
            {
                if (Holder->Invoke != nullptr)
                {
                    Holder->Invoke(Holder->Self);
                }
            }
            catch (const std::exception& E)
            {
                SIMPLELOG_LOGGER_ERROR("exec", "posted work threw: {}", E.what());
            }
            catch (...)
            {
                SIMPLELOG_LOGGER_ERROR("exec", "posted work threw an unknown exception");
            }
            if (Holder->Destroy != nullptr)
            {
                Holder->Destroy(Holder->Self);   // caller's free
            }
            delete Holder;                       // runtime's own
        };

        switch (Where)
        {
        case FrameKind::Io:
            TaskScope->spawn(stdexec::starts_on(IoPool->get_scheduler(),
                                                stdexec::just() | stdexec::then(std::move(Run))));
            break;
        case FrameKind::Cpu:
            TaskScope->spawn(stdexec::starts_on(CpuPool->get_scheduler(),
                                                stdexec::just() | stdexec::then(std::move(Run))));
            break;
        case FrameKind::Main:
        default:
            TaskScope->spawn(stdexec::starts_on(MainLoop.GetScheduler(),
                                                stdexec::just() | stdexec::then(std::move(Run))));
            break;
        }

        // The spawn is registered and the work is now owned by the scope; release the
        // producer count so Shutdown may tear the scope down.
        ActiveProducers.fetch_sub(1, std::memory_order_seq_cst);
    }

    void Runtime::PoolBegin(std::uint32_t WhichPool, ErasedDone Done) noexcept
    {
        // The hop is heap-owned by this library from here on: the caller only ever sees
        // the trampolines it passed, and nothing here may assume the operation state is
        // still alive after they run.
        struct Hop
        {
            ErasedDone R;
        };

        ActiveProducers.fetch_add(1, std::memory_order_seq_cst);
        if (Done.SetValue == nullptr || !IsStarted()
            || State.load(std::memory_order_seq_cst) != ShutState::Running)
        {
            ActiveProducers.fetch_sub(1, std::memory_order_seq_cst);
            if (Done.SetStopped != nullptr)
            {
                Done.SetStopped(Done.Self);   // may resume and destroy the caller's op state
            }
            return;
        }

        auto* H = new Hop{ Done };
        const FrameKind Kind = static_cast<FrameKind>(WhichPool);
        ThreadPool& Pool = (Kind == FrameKind::Cpu) ? *CpuPool : *IoPool;

        // Deliberately not spawned into TaskScope: the hop belongs to a task the scope
        // already accounts for. Making it scope work would let a schedule() hop count
        // as outstanding work that only exists because a tracked task awaits it.
        ::exec::start_detached(
            stdexec::starts_on(Pool.get_scheduler(),
                               stdexec::just() | stdexec::then([H]() noexcept {
                                   if (H->R.SetValue != nullptr)
                                   {
                                       H->R.SetValue(H->R.Self);
                                   }
                                   delete H;
                               })));

        // The hop is enqueued on the pool; Pool.get_scheduler() use is done. Release the
        // producer so Shutdown may free the pools.
        ActiveProducers.fetch_sub(1, std::memory_order_seq_cst);
    }

    void Runtime::SwitchAwaiter::await_suspend(std::coroutine_handle<> H) noexcept
    {
        Handle = H;

        ErasedWork W{};
        W.Self    = this;          // non-owning: the awaiter lives in the coroutine frame
        W.Invoke = &Resume;
        W.Destroy = nullptr;       // nothing to free: the handle holder is the caller's frame
        Owner->PostErased(Kind, W);
    }

    void Runtime::SwitchAwaiter::Resume(void* Self) noexcept
    {
        static_cast<SwitchAwaiter*>(Self)->Handle.resume();
    }

    std::uint32_t Runtime::PoolThreads(FrameKind Kind) noexcept
    {
        AssertStarted();
        switch (Kind)
        {
        case FrameKind::Io:
            return static_cast<std::uint32_t>(IoPool->available_parallelism());
        case FrameKind::Cpu:
            return static_cast<std::uint32_t>(CpuPool->available_parallelism());
        case FrameKind::Main:
        default:
            return 0;
        }
    }

    // -------------------------------------------------------------------------
    // Named serial streams
    // -------------------------------------------------------------------------
    // One shared node per named stream: the context (freed when this node dies) plus a
    // refcount covering the map entry ("registry") and every SerialHandle. All new/delete
    // and the shared_ptr live in THIS module, so a handle crossing a /MT boundary is just
    // a pointer whose AddRef/Release are DLL functions.
    struct Runtime::SerialNode
    {
        explicit SerialNode(std::shared_ptr<SerialContext> C) : Ctx(std::move(C)) {}
        std::shared_ptr<SerialContext> Ctx;
        std::atomic<std::uint32_t> Refs{ 0 };
    };

    void Runtime::SerialAddRef(SerialNode* N) noexcept
    {
        if (N != nullptr)
        {
            N->Refs.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void Runtime::SerialRelease(SerialNode* N) noexcept
    {
        if (N != nullptr && N->Refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            // Last owner. ~SerialNode drops the shared_ptr -> ~single_thread_context,
            // which calls finish() + join() on its thread. Runs here, in the DLL, on the
            // thread that held the final reference (same as the old ReleaseSerial did).
            delete N;
        }
    }

    SerialScheduler Runtime::SerialGetScheduler(SerialNode* N) noexcept
    {
        if (N != nullptr && N->Ctx != nullptr)
        {
            return N->Ctx->get_scheduler();
        }
        // run_loop::scheduler is not default-constructible, so an invalid handle has no
        // scheduler to hand back. Scheduling on a default-constructed SerialHandle is a
        // caller error; fail loudly rather than invent a value.
        assert(false && "schedule() on an invalid SerialHandle");
        std::terminate();
    }

    SerialHandle Runtime::Serial(std::string_view Name)
    {
        AssertStarted();

        std::string Key(Name);

        std::lock_guard<std::mutex> Lock(SerialMtx);
        auto It = Serials.find(Key);
        if (It == Serials.end())
        {
            // single_thread_context is non-movable; it lives behind a shared_ptr in the
            // node. The map entry keeps one reference for its whole registration.
            auto* N = new SerialNode{ std::make_shared<SerialContext>() };
            N->Refs.store(1, std::memory_order_relaxed);   // the registry reference
            It = Serials.emplace(std::move(Key), N).first;
        }
        SerialAddRef(It->second);                          // + the returned handle
        return SerialHandle{ It->second };
    }

    void Runtime::ReleaseSerial(std::string_view Name)
    {
        std::lock_guard<std::mutex> Lock(SerialMtx);
        auto It = Serials.find(std::string(Name));
        if (It != Serials.end())
        {
            SerialNode* N = It->second;
            Serials.erase(It);            // later Serial(name) starts a fresh stream
            SerialRelease(N);             // drop the registry ref; node survives for handles
        }
    }



}  // namespace utilpp
