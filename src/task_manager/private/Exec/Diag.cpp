#include <Exec/Diag.h>

#include <LoggerHelper.h>

#include <cassert>
#include <cstdlib>
#include <mutex>
#include <string>

namespace utilpp
{
    namespace
    {
        // Cached bound name of the current thread, to avoid locking on the hot path.
        thread_local std::string t_SelfName;

        constexpr std::string_view kUnbound = "<unbound>";
        constexpr std::string_view kMainName = "Main";

        std::string DescribeWhere(const char* Where)
        {
            return (Where != nullptr && Where[0] != '\0') ? std::string(Where)
                                                           : std::string("<unknown>");
        }
    }  // namespace

    Diag::Diag() = default;
    Diag::~Diag() = default;

    // -------------------------------------------------------------------------
    // Thread context binding
    // -------------------------------------------------------------------------
    void Diag::BindCurrentThread(std::string Name)
    {
        const std::thread::id Id = std::this_thread::get_id();
        {
            std::lock_guard<std::mutex> Lock(ThreadNameMtx);
            ThreadNames[Id] = Name;
        }
        t_SelfName = std::move(Name);
    }

    std::string_view Diag::CurrentThreadName() noexcept
    {
        if (t_SelfName.empty())
        {
            return kUnbound;   // unbound thread (e.g. caller-created)
        }
        return t_SelfName;
    }

    bool Diag::IsMainThread() noexcept
    {
        return CurrentThreadName() == kMainName;
    }

    // -------------------------------------------------------------------------
    // Assertions
    // -------------------------------------------------------------------------
    void Diag::AssertMainThread(const char* Where) noexcept
    {
        if (IsMainThread())
        {
            return;
        }

        SIMPLELOG_LOGGER_ERROR("exec", "Diag: expected MAIN thread at [{}], actual [{}]",
                               DescribeWhere(Where), std::string(CurrentThreadName()));
#if !defined(NDEBUG)
        assert(false && "expected main thread; see log for actual context");
#endif
    }

    void Diag::AssertNotMainThread(const char* Where) noexcept
    {
        if (!IsMainThread())
        {
            return;
        }

        SIMPLELOG_LOGGER_ERROR("exec",
                               "Diag: expected NON-main thread at [{}] but running on MAIN "
                               "(blocking work here will stall the frame loop)",
                               DescribeWhere(Where));
#if !defined(NDEBUG)
        assert(false && "blocking work must not run on main thread");
#endif
    }

    void Diag::AssertThread(std::string_view ExpectedName, const char* Where) noexcept
    {
        const std::string_view Actual = CurrentThreadName();
        if (Actual == ExpectedName)
        {
            return;
        }

        SIMPLELOG_LOGGER_ERROR("exec", "Diag: expected thread [{}] at [{}], actual [{}]",
                               std::string(ExpectedName), DescribeWhere(Where),
                               std::string(Actual));
#if !defined(NDEBUG)
        assert(false && "wrong execution context; see log for actual thread name");
#endif
    }

    void Diag::AssertSender::RunCheck(const AssertSender& Spec) noexcept
    {
        if (Spec.Owner == nullptr)
        {
            return;
        }

        switch (Spec.Check)
        {
        case Kind::MainThread:
            Spec.Owner->AssertMainThread(Spec.Where.empty() ? nullptr : Spec.Where.data());
            break;
        case Kind::NotMainThread:
            Spec.Owner->AssertNotMainThread(Spec.Where.empty() ? nullptr : Spec.Where.data());
            break;
        case Kind::NamedThread:
            Spec.Owner->AssertThread(Spec.ExpectedName, Spec.Where.empty() ? nullptr : Spec.Where.data());
            break;
        }
    }

    // -------------------------------------------------------------------------
    // Stats
    // -------------------------------------------------------------------------
    DiagStats Diag::Snapshot() noexcept
    {
        DiagStats S{};

        S.FrameCount = FrameCount_.load(std::memory_order_relaxed);
        S.MainQueueDepth = LastMainDepth_.load(std::memory_order_relaxed);
        S.LastFrameMs = LastFrameMs_.load(std::memory_order_relaxed);
        S.MaxFrameMs = MaxFrameMs_.load(std::memory_order_relaxed);
        S.SpawnedTasks = Spawned_.load(std::memory_order_relaxed);
        S.FailedTasks = Failed_.load(std::memory_order_relaxed);
        S.StoppedTasks = Stopped_.load(std::memory_order_relaxed);
        S.PumpBudgetExceeded = PumpBudgetExceeded_.load(std::memory_order_relaxed);

        if (S.FrameCount > 0)
        {
            // FrameMsAccum_ is written only on main; a torn read here is acceptable
            // for a diagnostic average, so no lock is added.
            S.AvgFrameMs = static_cast<float>(FrameMsAccum_) / static_cast<float>(S.FrameCount);
        }

        return S;
    }

    void Diag::SetFrameBudgetMs(float Ms) noexcept
    {
        FrameBudgetMs_.store(Ms, std::memory_order_relaxed);
    }

    float Diag::FrameBudgetMs() noexcept
    {
        return FrameBudgetMs_.load(std::memory_order_relaxed);
    }

    void Diag::RecordSpawned() noexcept
    {
        Spawned_.fetch_add(1, std::memory_order_relaxed);
    }

    void Diag::RecordFailed() noexcept
    {
        Failed_.fetch_add(1, std::memory_order_relaxed);
    }

    void Diag::RecordStopped() noexcept
    {
        Stopped_.fetch_add(1, std::memory_order_relaxed);
    }

    void Diag::RecordPumpBudgetExceeded(std::size_t Executed) noexcept
    {
        const std::uint64_t Count = PumpBudgetExceeded_.fetch_add(1, std::memory_order_relaxed) + 1;

        // Warn once every 64 times to avoid log spam.
        if ((Count & 0x3F) == 1)
        {
            SIMPLELOG_LOGGER_WARN("exec",
                                  "Diag: main-thread pump exceeded budget {} times "
                                  "(last run executed {} items); consider moving work off main",
                                  Count, static_cast<std::uint64_t>(Executed));
        }
    }

    void Diag::RecordFrame(float DeltaSeconds, std::size_t MainDepth) noexcept
    {
        const float Ms = DeltaSeconds * 1000.0f;
        LastFrameMs_.store(Ms, std::memory_order_relaxed);
        LastMainDepth_.store(static_cast<std::uint64_t>(MainDepth), std::memory_order_relaxed);

        // Called only on main in Tick, so FrameMsAccum_ writes are single-threaded;
        // FrameCount_ is atomic for cross-thread reads.
        FrameMsAccum_ += Ms;
        FrameCount_.fetch_add(1, std::memory_order_relaxed);

        // Update the maximum.
        float PrevMax = MaxFrameMs_.load(std::memory_order_relaxed);
        while (Ms > PrevMax
               && !MaxFrameMs_.compare_exchange_weak(PrevMax, Ms, std::memory_order_relaxed))
        {
            // PrevMax refreshed; retry.
        }

        const float Budget = FrameBudgetMs_.load(std::memory_order_relaxed);
        if (Budget > 0.0f && Ms > Budget)
        {
            SIMPLELOG_LOGGER_WARN("exec", "Diag: frame hitch detected {:.1f}ms (budget {:.1f}ms)",
                                  Ms, Budget);
        }
    }

}  // namespace utilpp
