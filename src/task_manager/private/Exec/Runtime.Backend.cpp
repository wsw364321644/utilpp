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

    // Name pool workers from inside their own threads (SetThreadDescription is
    // per-caller): re-arms N jobs per round until every worker named itself, 500ms cap.
    void Runtime::NamePoolThreads()
    {
        if (!Cfg.NameThreads)
        {
            return;
        }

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

    // Producer window (seq_cst count) paired with Shutdown's WaitProducersIdle:
    // not running -> free the payload; running -> spawn onto the chosen scheduler,
    // exceptions logged, payload freed on the worker.
    void Runtime::PostErased(FrameKind Where, ErasedWork Work)
    {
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
                Holder->Destroy(Holder->Self);
            }
            delete Holder;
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

        ActiveProducers.fetch_sub(1, std::memory_order_seq_cst);
    }

    // Producer window as PostErased. Not running (or no-op handle): SetStopped is
    // invoked INLINE on this thread before returning. Running: detached hop onto the
    // pool, SetValue on a worker.
    void Runtime::PoolBegin(std::uint32_t WhichPool, ErasedDone Done) noexcept
    {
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
                Done.SetStopped(Done.Self);
            }
            return;
        }

        auto* H = new Hop{ Done };
        const FrameKind Kind = static_cast<FrameKind>(WhichPool);
        ThreadPool& Pool = (Kind == FrameKind::Cpu) ? *CpuPool : *IoPool;

        ::exec::start_detached(
            stdexec::starts_on(Pool.get_scheduler(),
                               stdexec::just() | stdexec::then([H]() noexcept {
                                   if (H->R.SetValue != nullptr)
                                   {
                                       H->R.SetValue(H->R.Self);
                                   }
                                   delete H;
                               })));

        ActiveProducers.fetch_sub(1, std::memory_order_seq_cst);
    }

    void Runtime::SwitchAwaiter::await_suspend(std::coroutine_handle<> H) noexcept
    {
        Handle = H;

        ErasedWork W{};
        W.Self    = this;
        W.Invoke = &Resume;
        W.Destroy = nullptr;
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

    // Ref-counted named serial context: Runtime::Serial() finds-or-creates + add-refs,
    // SerialHandle copy/move adjust refs, the last release deletes the node (which stops
    // the single-thread context).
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

            delete N;
        }
    }

    SerialScheduler Runtime::SerialGetScheduler(SerialNode* N) noexcept
    {
        if (N != nullptr && N->Ctx != nullptr)
        {
            return N->Ctx->get_scheduler();
        }

        // Assert text meaning: scheduling through a SerialHandle that was released
        // (default-constructed or already released) - invalid(), check before use.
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

            auto* N = new SerialNode{ std::make_shared<SerialContext>() };
            N->Refs.store(1, std::memory_order_relaxed);
            It = Serials.emplace(std::move(Key), N).first;
        }
        SerialAddRef(It->second);
        return SerialHandle{ It->second };
    }

    void Runtime::ReleaseSerial(std::string_view Name)
    {
        std::lock_guard<std::mutex> Lock(SerialMtx);
        auto It = Serials.find(std::string(Name));
        if (It != Serials.end())
        {
            SerialNode* N = It->second;
            Serials.erase(It);
            SerialRelease(N);
        }
    }

}
