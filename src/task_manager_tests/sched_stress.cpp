// Stress + correctness test for the lock-free MainScheduler queue.
//
//   1) multi-producer stress: no lost items, no duplicates, per-producer FIFO
//   2) frame boundary: an item enqueued during a pump runs in the NEXT pump
//   3) budget pump: the remainder stays queued (no head re-queue)

#include "SentryCrash.h"
#include <Exec/MainScheduler.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

namespace
{
    struct Item : utilpp::MainScheduler::WorkItem
    {
        std::uint64_t Seq{ 0 };
        std::uint32_t Producer{ 0 };
        std::atomic_bool Executed{ false };
    };

    constexpr std::uint32_t kProducers = 4;
    constexpr std::uint32_t kPerProducer = 100000;
    constexpr std::uint64_t kTotal = kProducers * kPerProducer;

    std::atomic<std::uint64_t> g_Executed{ 0 };
    std::atomic<std::uint64_t> g_Duplicates{ 0 };
    std::atomic<std::uint64_t> g_OrderErrors{ 0 };
    std::uint64_t g_LastSeq[kProducers] = {};

    void ExecuteItem(utilpp::MainScheduler::WorkItem* W) noexcept
    {
        auto* It = static_cast<Item*>(W);

        if (It->Executed.exchange(true, std::memory_order_relaxed))
        {
            g_Duplicates.fetch_add(1, std::memory_order_relaxed);
        }

        // Runs on the consumer thread only.
        if (It->Seq != g_LastSeq[It->Producer] + 1)
        {
            g_OrderErrors.fetch_add(1, std::memory_order_relaxed);
        }
        g_LastSeq[It->Producer] = It->Seq;

        g_Executed.fetch_add(1, std::memory_order_relaxed);
    }

    // --- chain / budget tests ---
    utilpp::MainScheduler* g_ChainSched = nullptr;
    utilpp::MainScheduler::WorkItem* g_ChainNext = nullptr;
    std::atomic<int> g_ChainRan{ 0 };

    void ExecuteChain(utilpp::MainScheduler::WorkItem* W) noexcept
    {
        (void)W;
        g_ChainRan.fetch_add(1, std::memory_order_relaxed);

        if (g_ChainNext != nullptr)
        {
            auto* Next = g_ChainNext;
            g_ChainNext = nullptr;
            g_ChainSched->Enqueue(Next);       // re-entrant enqueue during the pump
        }
    }

    std::atomic<int> g_BudgetRan{ 0 };

    void ExecuteBudget(utilpp::MainScheduler::WorkItem* W) noexcept
    {
        (void)W;
        g_BudgetRan.fetch_add(1, std::memory_order_relaxed);
    }

    // --- schedule() completion-contract tests (OpState::start fast path) ---
    struct StubRcv
    {
        using receiver_concept = stdexec::receiver_t;
        bool* Value;
        bool* Stopped;
        void set_value() noexcept { *Value = true; }
        void set_stopped() noexcept { *Stopped = true; }
        template <class... E> void set_error(E&&...) noexcept { *Stopped = true; }
    };
}  // namespace

int main()
{
    crash_reporting::Install(SENTRY_DB_PATH, SENTRY_HANDLER_PATH);
    int Failures = 0;


    // ---------------------------------------------------------------------
    // 1) multi-producer stress
    // ---------------------------------------------------------------------
    {
        utilpp::MainScheduler Sched;
        Sched.BindCurrentThreadAsMain();

        std::vector<std::unique_ptr<Item>> Items;
        Items.reserve(kTotal);
        for (std::uint64_t i = 0; i < kTotal; ++i)
        {
            Items.push_back(std::make_unique<Item>());
        }

        std::vector<std::thread> Threads;
        Threads.reserve(kProducers);
        for (std::uint32_t p = 0; p < kProducers; ++p)
        {
            Threads.emplace_back([&Sched, &Items, p] {
                for (std::uint32_t i = 0; i < kPerProducer; ++i)
                {
                    Item* It = Items[p * kPerProducer + i].get();
                    It->Producer = p;
                    It->Seq = i + 1;
                    It->Execute = &ExecuteItem;
                    Sched.Enqueue(It);
                }
            });
        }

        const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
        while (g_Executed.load(std::memory_order_relaxed) < kTotal
               && std::chrono::steady_clock::now() < Deadline)
        {
            Sched.Pump();
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }

        for (auto& T : Threads)
        {
            T.join();
        }

        const std::uint64_t Executed = g_Executed.load();
        const std::uint64_t Dupes = g_Duplicates.load();
        const std::uint64_t OrderErrors = g_OrderErrors.load();

        std::printf("stress: executed=%llu/%llu duplicates=%llu orderErrors=%llu depth=%zu\n",
                    (unsigned long long)Executed,
                    (unsigned long long)kTotal,
                    (unsigned long long)Dupes,
                    (unsigned long long)OrderErrors,
                    Sched.GetDepth());

        if (Executed != kTotal) { std::printf("FAIL: item count\n"); ++Failures; }
        if (Dupes != 0) { std::printf("FAIL: duplicate execution\n"); ++Failures; }
        if (OrderErrors != 0) { std::printf("FAIL: per-producer order\n"); ++Failures; }
        if (!Sched.IsEmpty()) { std::printf("FAIL: queue not empty\n"); ++Failures; }
    }

    // ---------------------------------------------------------------------
    // 2) frame boundary
    // ---------------------------------------------------------------------
    {
        utilpp::MainScheduler Sched;
        Sched.BindCurrentThreadAsMain();
        g_ChainSched = &Sched;
        g_ChainNext = nullptr;
        g_ChainRan.store(0);

        Item A;
        Item B;
        A.Execute = &ExecuteChain;
        B.Execute = &ExecuteChain;
        g_ChainNext = &B;

        Sched.Enqueue(&A);

        const std::size_t First = Sched.Pump();
        const std::size_t Second = Sched.Pump();
        const std::size_t Third = Sched.Pump();

        std::printf("boundary: first=%zu second=%zu third=%zu ran=%d\n",
                    First, Second, Third, g_ChainRan.load());

        if (First != 1) { std::printf("FAIL: first pump must run exactly the frame-start item\n"); ++Failures; }
        if (Second != 1) { std::printf("FAIL: the re-entrant item must run in the next pump\n"); ++Failures; }
        if (Third != 0) { std::printf("FAIL: nothing left to run\n"); ++Failures; }
        if (g_ChainRan.load() != 2) { std::printf("FAIL: chain item count\n"); ++Failures; }
    }

    // ---------------------------------------------------------------------
    // 3) budget pump keeps the remainder queued
    // ---------------------------------------------------------------------
    {
        utilpp::MainScheduler Sched;
        Sched.BindCurrentThreadAsMain();
        g_BudgetRan.store(0);

        Item Items[3];
        for (Item& I : Items)
        {
            I.Execute = &ExecuteBudget;
            Sched.Enqueue(&I);
        }

        const std::size_t First = Sched.PumpFor(std::chrono::nanoseconds{ 0 });
        const std::size_t Second = Sched.Pump();

        std::printf("budget: first=%zu second=%zu ran=%d\n",
                    First, Second, g_BudgetRan.load());

        if (First != 1) { std::printf("FAIL: budget pump must stop after one item\n"); ++Failures; }
        if (Second != 2) { std::printf("FAIL: the remainder must stay queued\n"); ++Failures; }
        if (g_BudgetRan.load() != 3) { std::printf("FAIL: budget item count\n"); ++Failures; }
    }

    // ---------------------------------------------------------------------
    // 4) schedule() completion contract (OpState::start fast path)
    // ---------------------------------------------------------------------
    {
        // a) start on main, running scheduler -> completes INLINE before start returns.
        {
            utilpp::MainScheduler Sched;
            Sched.BindCurrentThreadAsMain();
            bool v = false, s = false;
            auto op = stdexec::connect(stdexec::schedule(Sched.GetScheduler()), StubRcv{ &v, &s });
            stdexec::start(op);
            if (!v) { std::printf("FAIL: main-thread schedule must complete inline\n"); ++Failures; }
            if (!Sched.IsEmpty()) { std::printf("FAIL: inline completion must not enqueue\n"); ++Failures; }
        }

        // b) start on main AFTER RequestStop -> not inline; delivered set_stopped by the pump.
        {
            utilpp::MainScheduler Sched;
            Sched.BindCurrentThreadAsMain();
            Sched.RequestStop();
            bool v = false, s = false;
            auto op = stdexec::connect(stdexec::schedule(Sched.GetScheduler()), StubRcv{ &v, &s });
            stdexec::start(op);
            if (v || s) { std::printf("FAIL: stopped scheduler must not complete inline\n"); ++Failures; }
            Sched.Pump();
            if (v || !s) { std::printf("FAIL: stopped schedule must be pumped as set_stopped\n"); ++Failures; }
        }

        // c) start off-thread -> enqueued, runs on the next pump (not inline anywhere).
        {
            utilpp::MainScheduler Sched;
            Sched.BindCurrentThreadAsMain();
            bool v = false, s = false;
            auto op = stdexec::connect(stdexec::schedule(Sched.GetScheduler()), StubRcv{ &v, &s });
            std::thread([&op] { stdexec::start(op); }).join();
            if (v) { std::printf("FAIL: off-thread schedule must not run before Pump\n"); ++Failures; }
            Sched.Pump();
            if (!v) { std::printf("FAIL: off-thread schedule must run on Pump\n"); ++Failures; }
        }
    }

    if (Failures == 0)
    {
        std::printf("SCHED_OK\n");
        return 0;
    }

    std::printf("SCHED_FAILED (%d)\n", Failures);
    return 1;
}
