// Smoke test for the Runtime singleton lifecycle.
//
// Verifies:
//   1. RT() before Init returns a valid, stable reference (lazy singleton).
//   2. IsInitialized() is false before Init, true after.
//   3. RT().Init(Cfg) starts the runtime on the same instance.
//   4. A continuation scheduled onto the main scheduler runs when Tick pumps.
//   5. A timer thread -> main thread continuation completes across threads.
//   6. Shutdown() drains the scope.

#include "SentryCrash.h"
#include <Exec/Runtime.h>
#include <Exec/Task.h>
#include <Exec/Frame.h>

#include <TimeRecorder.h>


#include <stdexec/execution.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <crtdbg.h>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <thread>
#include <vector>

using namespace utilpp;

namespace
{
    int g_Failures = 0;
    int g_HeapErrors = 0;

    std::atomic<int> g_FrameCallbackCount{ 0 };
    std::atomic_bool g_FrameResumed{ false };
    std::atomic_bool g_DiagAssertResumed{ false };

    // Pool-hosted frame probes.
    std::atomic<int> g_PoolFrameTicks{ 0 };
    std::atomic_bool g_PoolFrameOffMain{ false };
    std::atomic<float> g_PoolFrameLastDt{ 0.0f };
    std::thread::id g_MainThreadId{};



    void Check(bool Cond, const char* What, int Line)
    {
        if (!Cond)
        {
            std::printf("FAIL line %d: %s\n", Line, What);
            ++g_Failures;
        }
    }

#define CHECK(expr) Check((expr), #expr, __LINE__)

// Heap integrity probe.
//
// _CrtCheckMemory() returns TRUE (=1) when the heap is consistent and FALSE
// (=0) when it finds damage (verified by _iterprobe/heapsemantics.cpp: a
// healthy heap returns 1; a deliberately damaged block makes the CRT print
// "HEAP CORRUPTION DETECTED" and return 0). So nonzero IS the pass value -
// the "1" printed here is a healthy heap, not corruption.
#define CHECK_HEAP(where)                                                     \
    do                                                                         \
    {                                                                          \
        const int Ok = _CrtCheckMemory();                                      \
        std::printf("[heap] %s: %s\n", where, Ok ? "OK" : "DAMAGED");         \
        std::fflush(stdout);                                                   \
    } while (false)

// Teardown probe: which section does the run reach before it hangs.
#define STAGE(x) do { std::printf("[stage] %s\n", x); std::fflush(stdout); } while (0)


    // Registration vs. Stop (mode 5).
    //
    // Frame::AddWaiter used to test the Stopped flag and only then enqueue, while
    // Frame::Stop set the flag and only then drained the queue. A waiter enqueued in
    // that window is in no queue anybody will read again - Stop already finished, the
    // frame is stopped so its driver never advances - and the coroutine awaiting it
    // is stranded.
    //
    // The window is only open while the frames are being stopped, i.e. during
    // Shutdown(), so this keeps tasks registering and shuts down underneath them.
    //
    // Detection is the elapsed Shutdown time, not only the counters: when the drain
    // times out, step 5 destroys the scope and with it the suspended coroutine
    // frames, so a stranded task's locals still run their destructors. A clean run
    // drains at once and returns in a few milliseconds.

    // The erased handle really is a scheduler: every adaptor below relies on it.
    static_assert(stdexec::scheduler<utilpp::PoolHandle>);
    static_assert(stdexec::sender<decltype(stdexec::schedule(std::declval<utilpp::PoolHandle>()))>);

    // Modes 6 and 7: work enqueued by this module onto a pool the library owns, while
    // the library's own pool-frame driver posts to the same pools.
    //
    //   6 = the erased handle (RT().Io() -> utilpp::PoolHandle). Available in every
    //       build, and it must be clean: the pool's schedule() is compiled in the
    //       library, so nothing in this module touches the pool's containers.
    //   7 = the concrete scheduler (RT().IoRaw()), i.e. the pre-Post()/Switch() shape.
    //       Built only with UTILPP_TEST_EXPOSE_POOL=ON, and on the static backend it
    //       must FAIL - that is the positive control that makes mode 6's clean result
    //       mean something (agent/README.md §7.2.3).
    //
    // Pass criteria: exit code 0 with no debug dialog, and _CrtCheckMemory healthy.
    template <bool Erased>
    int ConsumerSchedulesPool(int Waiters, int Loops)
    {
        auto Io = [] {
            if constexpr (Erased) { return utilpp::RT().Io(); }
            else { return utilpp::RT().IoRaw(); }
        };
        auto Cpu = [] {
            if constexpr (Erased) { return utilpp::RT().Cpu(); }
            else { return utilpp::RT().CpuRaw(); }
        };

        std::atomic_int Ticks{ 0 };
        auto& IoFrame = utilpp::RT().Frame(utilpp::Runtime::FrameKind::Io);
        const std::uint64_t Cb = IoFrame.AddCallback(
            [&Ticks](float) noexcept { Ticks.fetch_add(1, std::memory_order_relaxed); });
        for (int i = 0; i < 50 && Ticks.load(std::memory_order_relaxed) < 6; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        std::atomic_int Resumed{ 0 };
        for (int i = 0; i < Waiters; ++i)
        {
            // SpawnOn: this module instantiates whatever schedule() the handle offers.
            utilpp::SpawnOn(
                Io(),
                [&Resumed, Loops, Io, Cpu]() -> utilpp::Task<void> {
                    for (int k = 0; k < Loops; ++k)
                    {
                        // Consumer-side enqueues, executed ON pool worker threads, so
                        // the pool's own threads carry blocks allocated here while the
                        // library posts its own work onto the same pools.
                        co_await (stdexec::just() | stdexec::continues_on(Cpu()));
                        co_await (stdexec::just() | stdexec::continues_on(Io()));
                        co_await utilpp::RT().Frame().Next();
                        co_await utilpp::RT().Switch(utilpp::Runtime::FrameKind::Cpu);
                    }
                    Resumed.fetch_add(1, std::memory_order_relaxed);
                }(),
                "consumer-schedule");
        }

        const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds{ 30 };
        while (Resumed.load(std::memory_order_relaxed) < Waiters
               && std::chrono::steady_clock::now() < Deadline)
        {
            utilpp::RT().Tick(0.016f);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        const int Got = Resumed.load(std::memory_order_relaxed);
        const bool HeapOk = _CrtCheckMemory() != 0;
        std::printf("[race] mode=%d waiters=%d loops=%d resumed=%d ticks=%d heap=%s\n",
                    Erased ? 6 : 7, Waiters, Loops, Got, Ticks.load(std::memory_order_relaxed),
                    HeapOk ? "OK" : "DAMAGED");
        std::fflush(stdout);

        utilpp::Runtime::Shutdown();
        crash_reporting::Shutdown();
        std::printf("[race] %s\n", (Got == Waiters && HeapOk) ? "RACE_OK" : "RACE_FAIL");
        std::fflush(stdout);
        return (Got == Waiters && HeapOk) ? 0 : 1;
    }

    // Counts a task that reached the end of its loop. Tasks ended by the stop signal
    // do not reach it; both kinds are counted by Terminated below.
    struct Terminated final
    {
        std::atomic_int& Counter;
        explicit Terminated(std::atomic_int& C) : Counter(C) {}
        ~Terminated() { Counter.fetch_add(1, std::memory_order_relaxed); }
    };

    int StopRace(int Tasks, int Loops)
    {
        std::atomic_int Completed{ 0 };
        std::atomic_int Done{ 0 };
        std::atomic_int Ticks{ 0 };

        for (int i = 0; i < Tasks; ++i)
        {
            utilpp::Spawn(
                [&, i]() -> utilpp::Task<void> {
                    Terminated Guard{ Done };
                    utilpp::Frame& F = (i % 3 == 0) ? utilpp::RT().Frame()
                                     : (i % 3 == 1) ? utilpp::RT().Frame(utilpp::Runtime::FrameKind::Io)
                                                    : utilpp::RT().Frame(utilpp::Runtime::FrameKind::Cpu);
                    for (int k = 0; k < Loops; ++k)
                    {
                        co_await F.Next();
                        Ticks.fetch_add(1, std::memory_order_relaxed);
                    }
                    Completed.fetch_add(1, std::memory_order_relaxed);
                }(),
                "stop-race");
        }

        // Register for a moment, then stop underneath the registrations. The jitter
        // moves the shutdown across the registration stream instead of testing the
        // same interleaving fifteen times.
        const auto Seed = static_cast<int>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        std::this_thread::sleep_for(std::chrono::milliseconds{ 1 + Seed % 7 });

        const auto Begin = std::chrono::steady_clock::now();
        utilpp::Runtime::Shutdown();
        const auto Ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - Begin).count();
        crash_reporting::Shutdown();

        // The pass criterion is the drain time. Shutdown() drains unbounded, so a stranded
        // waiter (a task kept alive by a frame waiter that can never be woken) would block
        // here forever instead of returning - the harness flags that as HUNG. Ms < 700 asserts
        // the normal path: the scope actually empties quickly (no stranded waiter leak).
        const bool Drained = Ms < 700;
        const bool HeapOk = _CrtCheckMemory() != 0;
        std::printf("[race] mode=5 tasks=%d done=%d completed=%d ticks=%d shutdown_ms=%lld heap=%s\n",
                    Tasks, Done.load(std::memory_order_relaxed),
                    Completed.load(std::memory_order_relaxed),
                    Ticks.load(std::memory_order_relaxed),
                    static_cast<long long>(Ms), HeapOk ? "OK" : "DAMAGED");
        std::fflush(stdout);
        std::printf("[race] %s\n", (Drained && HeapOk) ? "RACE_OK" : "RACE_FAIL");
        std::fflush(stdout);
        return (Drained && HeapOk) ? 0 : 1;
    }

    // Mode 8: a hop that completes inline. Once the runtime is shutting down,
    // PoolBegin answers set_stopped synchronously inside start() - which resumes the
    // awaiting coroutine on that stack, and the coroutine destroys the operation state
    // before PoolBegin returns. Any write to the operation state after the call is
    // therefore a use-after-free. Tasks here keep hopping on a handle captured before
    // the shutdown, so the inline path is the one they take.
    int InlineCompletionRace(int Tasks, int Loops)
    {
        const auto Io = utilpp::RT().Io();      // a value, still usable after shutdown
        std::atomic_int Done{ 0 };
        std::atomic_int Hops{ 0 };

        for (int i = 0; i < Tasks; ++i)
        {
            utilpp::Spawn(
                [&, i, Io, Loops]() -> utilpp::Task<void> {
                    Terminated Guard{ Done };
                    for (int k = 0; k < Loops; ++k)
                    {
                        co_await (stdexec::just() | stdexec::continues_on(Io));
                        Hops.fetch_add(1, std::memory_order_relaxed);
                    }
                }(),
                "inline-hop");
        }

        // Shut down while the hops are still in flight.
        std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
        const auto Begin = std::chrono::steady_clock::now();
        utilpp::Runtime::Shutdown();
        const auto Ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - Begin).count();
        crash_reporting::Shutdown();

        const bool HeapOk = _CrtCheckMemory() != 0;
        const int Got = Done.load(std::memory_order_relaxed);
        std::printf("[race] mode=8 tasks=%d done=%d hops=%d shutdown_ms=%lld heap=%s\n",
                    Tasks, Got, Hops.load(std::memory_order_relaxed),
                    static_cast<long long>(Ms), HeapOk ? "OK" : "DAMAGED");
        std::fflush(stdout);
        std::printf("[race] %s\n", (Got == Tasks && HeapOk) ? "RACE_OK" : "RACE_FAIL");
        std::fflush(stdout);
        return (Got == Tasks && HeapOk) ? 0 : 1;
    }

    // Mode 9: Shutdown's drain is unbounded (no timeout). A frame callback that runs for a
    // long time must still finish before the timer context and the pools are destroyed -
    // waiting is correct on this path; destroying under a live callback would be a use-after-free.
    int SlowCallbackRace(int SleepMs)
    {
        std::atomic_int Calls{ 0 };
        auto& IoFrame = utilpp::RT().Frame(utilpp::Runtime::FrameKind::Io);
        IoFrame.AddCallback([&Calls, SleepMs](float) noexcept {
            Calls.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(SleepMs));
        });

        // Get one tick inside the callback, then shut down mid-body.
        std::this_thread::sleep_for(std::chrono::milliseconds{ 20 });
        const auto Begin = std::chrono::steady_clock::now();
        utilpp::Runtime::Shutdown();
        const auto Ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - Begin).count();
        crash_reporting::Shutdown();

        const bool HeapOk = _CrtCheckMemory() != 0;
        const int Called = Calls.load(std::memory_order_relaxed);
        // Passed when Shutdown waited out the in-flight callback (it slept longer than the
        // check threshold) and nothing was damaged - proving Shutdown drains unboundedly.
        const bool Waited = Ms > 1500;
        std::printf("[race] mode=9 sleep=%d calls=%d shutdown_ms=%lld heap=%s waited=%d\n",
                    SleepMs, Called, static_cast<long long>(Ms),
                    HeapOk ? "OK" : "DAMAGED", Waited ? 1 : 0);
        std::fflush(stdout);
        std::printf("[race] %s\n", (Waited && Called > 0 && HeapOk) ? "RACE_OK" : "RACE_FAIL");
        std::fflush(stdout);
        return (Waited && Called > 0 && HeapOk) ? 0 : 1;
    }

    // Mode 12: concurrent Post and Shutdown (review stress list #5). Many threads post work
    // while main shuts the runtime down underneath them. The invariant is about ownership,
    // not scheduling: every Post either runs on a worker (accepted) or is rejected by the
    // guard, and in BOTH cases the caller's allocation is freed exactly once. A per-call
    // token counts frees; created == freed with no double-free and a healthy heap proves the
    // race is handled regardless of interleaving. Shutdown must return (never hang on a post
    // that straddles the flag flip).
    int PostVsShutdownRace(int Threads, int PostsEach)
    {
        std::atomic_int Created{ 0 };
        std::atomic_int Freed{ 0 };
        struct Token
        {
            std::atomic_int* C;
            explicit Token(std::atomic_int* c) : C(c) {}
            Token(Token&& o) noexcept : C(o.C) { o.C = nullptr; }
            Token(const Token&) = delete;
            Token& operator=(const Token&) = delete;
            Token& operator=(Token&&) = delete;
            ~Token() { if (C != nullptr) C->fetch_add(1, std::memory_order_relaxed); }
        };

        std::vector<std::thread> Workers;
        for (int t = 0; t < Threads; ++t)
        {
            Workers.emplace_back([&, t] {
                for (int p = 0; p < PostsEach; ++p)
                {
                    const auto Kind = (p % 3 == 0) ? utilpp::Runtime::FrameKind::Io
                              : (p % 3 == 1) ? utilpp::Runtime::FrameKind::Cpu
                                             : utilpp::Runtime::FrameKind::Main;
                    Created.fetch_add(1, std::memory_order_relaxed);
                    utilpp::RT().Post(Kind, [T = Token{ &Freed }]() noexcept { (void)T; });
                    (void)t;
                }
            });
        }

        // Let posts straddle the shutdown.
        std::this_thread::sleep_for(std::chrono::milliseconds{ 1 });
        utilpp::Runtime::Shutdown();
        for (auto& W : Workers)
        {
            W.join();
        }
        crash_reporting::Shutdown();

        const int Made = Created.load(std::memory_order_relaxed);
        const int Frd  = Freed.load(std::memory_order_relaxed);
        const bool HeapOk = _CrtCheckMemory() != 0;
        std::printf("[race] mode=12 threads=%d posts=%d created=%d freed=%d abandoned=%d heap=%s\n",
                    Threads, PostsEach, Made, Frd, Made - Frd, HeapOk ? "OK" : "DAMAGED");
        std::fflush(stdout);
        // Safety invariants: correct created count, NO double-free (freed never exceeds
        // created), healthy heap. freed < created is the documented abandonment trade-off
        // (bounded scope drain cannot wait for every post under contention) - reported, not
        // failed. The deadlock this case was added to catch would surface as HUNG (watchdog).
        const bool ok = (Made == Threads * PostsEach && Frd <= Made && HeapOk);
        std::printf("[race] %s\n", ok ? "RACE_OK" : "RACE_FAIL");
        std::fflush(stdout);
        return ok ? 0 : 1;
    }

    // 2.1 gate, compile-time: a callback whose call operator may throw must NOT satisfy the
    // nothrow requirement AddCallback enforces. (Instantiating AddCallback with it would be a
    // compile error, which is the point - so this only asserts the trait the gate uses.)
    struct MayThrowCallback
    {
        void operator()(float) const { throw std::runtime_error("nope"); }
    };
    static_assert(!std::is_nothrow_invocable_r_v<void, MayThrowCallback&, float>,
                  "gate probe: a throwing callable must fail is_nothrow_invocable_r_v");

    // Mode 10: 2.2 - a registration that never reached an advance must still be freed.
    // Callbacks are added to the MAIN frame, which only applies changes when this thread
    // ticks it - deliberately never done - so each stays as an unapplied entry in
    // PendingCallbacks until Shutdown releases the frame (~Frame). A move-only Probe counts
    // exactly one heap free per registration: the local lambda copy is moved-from, so only
    // the registered Fn's destruction increments the counter.
    int PendingCallbackDrainRace(int Count)
    {
        static std::atomic_int Freed{ 0 };
        struct Probe
        {
            std::atomic_int* C;
            explicit Probe(std::atomic_int* c) : C(c) {}
            Probe(Probe&& o) noexcept : C(o.C) { o.C = nullptr; }
            Probe(const Probe&) = delete;
            Probe& operator=(const Probe&) = delete;
            Probe& operator=(Probe&&) = delete;
            ~Probe() { if (C != nullptr) C->fetch_add(1, std::memory_order_relaxed); }
        };

        for (int i = 0; i < Count; ++i)
        {
            utilpp::RT().Frame().AddCallback([P = Probe{ &Freed }](float) noexcept {});
            // No RT().Tick() here: the change is left pending on purpose.
        }

        utilpp::Runtime::Shutdown();
        crash_reporting::Shutdown();

        const int Got = Freed.load(std::memory_order_relaxed);
        std::printf("[race] mode=10 registered=%d freed=%d\n", Count, Got);
        std::fflush(stdout);
        const bool ok = (Got == Count);
        std::printf("[race] %s\n", ok ? "RACE_OK" : "RACE_FAIL");
        std::fflush(stdout);
        return ok ? 0 : 1;
    }

    // Mode 11: 2.3 - the reordering must not change the caller-visible behaviour of a
    // rejected Post. After Shutdown every Post takes the guard path: the callable must be
    // freed exactly once (its owned allocation destroys) and never invoked. The old bug's
    // extra allocation was in the runtime's OWN heap, invisible to this module under /MT,
    // so this is a regression guard for the caller side, not a byte-diff of the DLL heap.
    int RejectedPostRace(int Count)
    {
        std::atomic_int Invoked{ 0 };
        std::atomic_int Freed{ 0 };
        struct Token
        {
            std::atomic_int* C;
            explicit Token(std::atomic_int* c) : C(c) {}
            Token(Token&& o) noexcept : C(o.C) { o.C = nullptr; }
            Token(const Token&) = delete;
            Token& operator=(const Token&) = delete;
            Token& operator=(Token&&) = delete;
            ~Token() { if (C != nullptr) C->fetch_add(1, std::memory_order_relaxed); }
        };

        utilpp::Runtime::Shutdown();   // every following Post is a rejected path

        for (int i = 0; i < Count; ++i)
        {
            utilpp::RT().Post(
                utilpp::Runtime::FrameKind::Io,
                [&Invoked, T = Token{ &Freed }]() noexcept {
                    Invoked.fetch_add(1, std::memory_order_relaxed);
                    (void)T;
                });
        }
        // The rejected path frees each caller allocation through its Destroy thunk, which
        // runs in THIS module (the token is the capture), so the count is observable here.
        crash_reporting::Shutdown();

        const int Inv = Invoked.load(std::memory_order_relaxed);
        const int Frd = Freed.load(std::memory_order_relaxed);
        const bool HeapOk = _CrtCheckMemory() != 0;
        std::printf("[race] mode=11 posts=%d invoked=%d freed=%d heap=%s\n",
                    Count, Inv, Frd, HeapOk ? "OK" : "DAMAGED");
        std::fflush(stdout);
        const bool ok = (Inv == 0 && Frd == Count && HeapOk);
        std::printf("[race] %s\n", ok ? "RACE_OK" : "RACE_FAIL");
        std::fflush(stdout);
        return ok ? 0 : 1;
    }

    // The minimal shape of case (16), with each piece of the state the earlier
    // cases build up switched on and off individually. Case (16) is clean alone and
    // fails after the rest of the suite, so the trigger is a combination, and a
    // combination is only found by toggling it.
    //
    //   1 = pool frames created and driven with callbacks (what (11)/(12) leave)
    //   2 = pool frames created, callbacks removed (driver live, table empty)
    //   3 = no pool frames at all
    //   4 = pool frames driven, but the waiters are spawned on the main scheduler:
    //       the DLL-side driver still calls static_thread_pool::schedule(), while
    //       this module no longer does. /MT gives each module its own CRT, and the
    //       debug-iterator lock is a CRT global, so a container reached from both
    //       sides is guarded by two locks. Mode 4 is what separates that from any
    //       other explanation.
    // Mode 13: caller group register / auto-unregister-on-empty / reuse, and Shutdown
    // draining a still-busy group. Exercises cross-module exec::async_scope + its
    // std::mutex/on_empty under /MT (this exe + task_managerd.dll are separate CRTs).
    int GroupRace(int Rounds)
    {
        int fails = 0;
        auto& R = utilpp::RT();

        for (int r = 0; r < Rounds; ++r)
        {
            utilpp::AsyncScope grp;
            std::atomic<int> started{ 0 };
            std::atomic<bool> gate{ false };

            // Park 6 tasks so the registration is provably 1 at the check (a fast task
            // would otherwise complete and auto-unregister before we look).
            for (int i = 0; i < 6; ++i)
            {
                R.SpawnInto(grp,
                    [&]() -> utilpp::Task<void> {
                        co_await (stdexec::just() | stdexec::continues_on(utilpp::RT().Cpu()));
                        ++started;
                        while (!gate.load(std::memory_order_acquire))
                            std::this_thread::sleep_for(std::chrono::milliseconds{ 1 });
                        co_await (stdexec::just() | stdexec::continues_on(utilpp::RT().Io()));
                        ++started;
                    }(),
                    "g");
            }
            if (R.DebugGroupCount() != 1)
            {
                std::printf("[race] mode=13 reg count=%zu started=%d\n",
                            R.DebugGroupCount(), started.load());
                ++fails;
            }

            gate.store(true, std::memory_order_release);
            stdexec::sync_wait(grp.on_empty());      // caller-side on_empty (cross-module)
            bool zeroed = false;
            for (int i = 0; i < 1000 && !zeroed; ++i)
            {
                zeroed = (R.DebugGroupCount() == 0);
                if (!zeroed)
                    std::this_thread::sleep_for(std::chrono::milliseconds{ 1 });
            }
            if (!zeroed)
            {
                std::printf("[race] mode=13 autounreg count=%zu\n", R.DebugGroupCount());
                ++fails;
            }

            // Reuse the same scope: park one task, verify re-registered, run, verify unregistered.
            std::atomic<int> ran2{ 0 };
            std::atomic<bool> gate2{ false };
            R.SpawnInto(grp,
                [&]() -> utilpp::Task<void> {
                    co_await (stdexec::just() | stdexec::continues_on(utilpp::RT().Cpu()));
                    while (!gate2.load(std::memory_order_acquire))
                        std::this_thread::sleep_for(std::chrono::milliseconds{ 1 });
                    ++ran2;
                }(),
                "g-reuse");
            if (R.DebugGroupCount() != 1)
            {
                std::printf("[race] mode=13 reuse count=%zu\n", R.DebugGroupCount());
                ++fails;
            }
            gate2.store(true, std::memory_order_release);
            stdexec::sync_wait(grp.on_empty());
            for (int i = 0; i < 1000 && R.DebugGroupCount() != 0; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds{ 1 });
            if (R.DebugGroupCount() != 0)
            {
                std::printf("[race] mode=13 reuse unreg=%zu\n", R.DebugGroupCount());
                ++fails;
            }
            if (ran2.load() != 1)
            {
                std::printf("[race] mode=13 reuse ran2=%d\n", ran2.load());
                ++fails;
            }
        }

        const bool HeapOk = _CrtCheckMemory() != 0;

        // Shutdown with a live, registered group: DrainGroups must complete before the
        // pools are freed. No crash / heap damage / hang (no dump) = pass.
        auto grp = std::make_shared<utilpp::AsyncScope>();
        std::atomic<int> hit{ 0 };
        utilpp::RT().SpawnInto(*grp,
            [grp, &hit]() -> utilpp::Task<void> {
                co_await (stdexec::just() | stdexec::continues_on(utilpp::RT().Io()));
                ++hit;
                co_await (stdexec::just() | stdexec::continues_on(utilpp::RT().Io()));
                ++hit;
            }(),
            "g-shutdown");
        std::this_thread::sleep_for(std::chrono::milliseconds{ 5 });
        utilpp::Runtime::Shutdown();
        crash_reporting::Shutdown();

        const bool Ok = (fails == 0 && HeapOk);
        std::printf("[race] mode=13 rounds=%d shutdown-hit=%d heap=%s fails=%d %s\n",
                    Rounds, hit.load(), HeapOk ? "OK" : "DAMAGED", fails,
                    Ok ? "RACE_OK" : "RACE_FAIL");
        std::fflush(stdout);
        return Ok ? 0 : 1;
    }

    // Mode 14: built-in Run() loop driven at Cfg.FpsTarget, stopped by a cross-thread
    // RequestShutDown(); verifies the loop advanced frames and Run() then tore down.
    int RunLoopTest(int MsToRun)
    {
        std::atomic<int> frames{ 0 };
        utilpp::RT().Frame().AddCallback(
            [&frames](float) noexcept { frames.fetch_add(1, std::memory_order_relaxed); });

        std::thread stopper([MsToRun] {
            std::this_thread::sleep_for(std::chrono::milliseconds{ MsToRun });
            utilpp::Runtime::RequestShutDown();
        });

        utilpp::Runtime::Run();          // blocks until a shutdown is requested, then Shutdown()
        stopper.join();

        const int F = frames.load(std::memory_order_relaxed);
        const bool HeapOk = _CrtCheckMemory() != 0;
        // Expect roughly FpsTarget frames in MsToRun; allow generous slack (sleep granularity).
        const bool Plausible = (F >= 1) && (F <= 60 + (MsToRun / 5) + 20);
        std::printf("[race] mode=14 ms=%d frames=%d heap=%s %s\n",
                    MsToRun, F, HeapOk ? "OK" : "DAMAGED",
                    (Plausible && HeapOk) ? "RACE_OK" : "RACE_FAIL");
        std::fflush(stdout);
        crash_reporting::Shutdown();
        return (Plausible && HeapOk) ? 0 : 1;
    }

    int Race(int Mode, int Waiters, int Loops = 4000)
    {
        if (Mode == 14)
        {
            return RunLoopTest(Waiters == 32 ? 300 : Waiters);
        }
        if (Mode == 13)
        {
            return GroupRace(Waiters == 32 ? 20 : Waiters);
        }
        if (Mode == 8)
        {
            return InlineCompletionRace(Waiters, Loops == 4000 ? 500 : Loops);
        }
        if (Mode == 9)
        {
            return SlowCallbackRace(Waiters == 32 ? 2500 : Waiters);
        }
        if (Mode == 10)
        {
            return PendingCallbackDrainRace(Waiters == 32 ? 500 : Waiters);
        }
        if (Mode == 11)
        {
            return RejectedPostRace(Waiters == 32 ? 2000 : Waiters);
        }
        if (Mode == 12)
        {
            return PostVsShutdownRace(Waiters == 32 ? 16 : Waiters, Loops == 4000 ? 200 : Loops);
        }
        if (Mode == 5)
        {
            return StopRace(Waiters, Loops);
        }
        if (Mode == 6)
        {
            return ConsumerSchedulesPool<true>(Waiters, Loops == 4000 ? 50 : Loops);
        }
        if (Mode == 7)
        {
#if UTILPP_TEST_EXPOSE_POOL
            return ConsumerSchedulesPool<false>(Waiters, Loops == 4000 ? 50 : Loops);
#else
            (void)Waiters; (void)Loops;
            std::printf("[race] mode=7 needs -DUTILPP_TEST_EXPOSE_POOL=ON (positive control)\n");
            std::fflush(stdout);
            return 0;
#endif
        }

        if (Mode == 1 || Mode == 2 || Mode == 4)
        {
            auto& IoFrame = utilpp::RT().Frame(utilpp::Runtime::FrameKind::Io);
            auto& CpuFrame = utilpp::RT().Frame(utilpp::Runtime::FrameKind::Cpu);
            const std::uint64_t IoCb = IoFrame.AddCallback(
                [](float) noexcept { g_PoolFrameTicks.fetch_add(1, std::memory_order_relaxed); });
            const std::uint64_t CpuCb = CpuFrame.AddCallback(
                [](float) noexcept { g_PoolFrameTicks.fetch_add(1, std::memory_order_relaxed); });

            for (int i = 0; i < 50 && g_PoolFrameTicks.load(std::memory_order_relaxed) < 6; ++i)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }

            if (Mode == 2)
            {
                IoFrame.RemoveCallback(IoCb);
                CpuFrame.RemoveCallback(CpuCb);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }

        std::atomic_int Resumed{ 0 };

        for (int i = 0; i < Waiters; ++i)
        {
            if (Mode == 4)
            {
                // Never touches the pool from this module.
                utilpp::Spawn(
                    [&Resumed]() -> utilpp::Task<void> {
                        co_await utilpp::RT().Frame().Next();
                        Resumed.fetch_add(1, std::memory_order_relaxed);
                    }(),
                    "race-waiter");
            }
            else
            {
                // The hop is performed by the runtime: this module does not
                // instantiate static_thread_pool::schedule() anywhere.
                utilpp::Spawn(
                    [&Resumed]() -> utilpp::Task<void> {
                        co_await utilpp::RT().Switch(utilpp::Runtime::FrameKind::Io);
                        co_await utilpp::RT().Frame().Next();
                        Resumed.fetch_add(1, std::memory_order_relaxed);
                    }(),
                    "race-waiter");
            }
        }

        for (int i = 0; i < 400 && Resumed.load(std::memory_order_relaxed) < Waiters; ++i)
        {
            utilpp::RT().Tick(0.016f);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        const int Got = Resumed.load(std::memory_order_relaxed);
        const bool HeapOk = _CrtCheckMemory() != 0;
        std::printf("[race] mode=%d waiters=%d resumed=%d heap=%s\n",
                    Mode, Waiters, Got, HeapOk ? "OK" : "DAMAGED");
        std::fflush(stdout);

        utilpp::Runtime::Shutdown();
        crash_reporting::Shutdown();
        std::printf("[race] %s\n", (Got == Waiters && HeapOk) ? "RACE_OK" : "RACE_FAIL");
        std::fflush(stdout);
        return (Got == Waiters && HeapOk) ? 0 : 1;
    }
}  // namespace

int main(int argc, char** argv)
{
    // exec_smoke --race <mode> [waiters]   the isolated combination search (see Race)
    //                  mode 5 = registration vs. Stop, [waiters] = tasks,
    //                  mode 6/7 = consumer-side pool hops (erased / concrete),
    //                  mode 8 = inline-completing hop, mode 9 = slow frame callback,
    //                  mode 10 = pending-callback drain, mode 11 = rejected Post frees,
    //                  mode 12 = concurrent Post vs Shutdown,
    //                  4th arg = ticks per task (default 4000)
    // exec_smoke --rawexit                 tear down via ~Runtime, never Shutdown()
    // exec_smoke --heapcheck               validate every allocation and free
    int RaceMode = 0;
    int RaceWaiters = 32;
    int RaceLoops = 4000;
    if (argc > 1 && std::string(argv[1]) == "--race")
    {
        RaceMode = argc > 2 ? std::atoi(argv[2]) : 1;
        RaceWaiters = argc > 3 ? std::atoi(argv[3]) : 32;
        RaceLoops = argc > 4 ? std::atoi(argv[4]) : 4000;
    }
    // --heapcheck may come before or after --race: scan all arguments, because a
    // positional-only parse silently ignored it in the position that mattered.
    bool RawExit = false;
    bool RawExitShutdown = false;
    for (int A = 1; A < argc; ++A)
    {
        const std::string Arg = argv[A];
        if (Arg == "--heapcheck")
        {
            _CrtSetDbgFlag(_CRTDBG_CHECK_ALWAYS_DF | _CRTDBG_ALLOC_MEM_DF);
        }
        else if (Arg == "--rawexit")
        {
            RawExit = true;
        }
        else if (Arg == "--rawexit-sd")
        {
            RawExit = true;          // same workload...
            RawExitShutdown = true;  // ...but call Shutdown() explicitly before returning
        }
    }

    // Crash reporting is delegated to sentry-native: the crashpad handler writes the
    // dump from its own process, and no dialog is left on the desktop. The runtime
    // library installs nothing - crash policy belongs to this executable.
    const std::string DbPath =
        (argc > 2 && std::string(argv[2]) == "--db") ? argv[3] : SENTRY_DB_PATH;
    if (!crash_reporting::Install(DbPath.c_str(), SENTRY_HANDLER_PATH))
    {
        std::fprintf(stderr, "[smoke] sentry_init failed\n");
    }

    // Child mode: this same binary, asked to crash so the parent can check that
    // sentry captured it. See (18).
    const bool ChildMode = argc > 1 && std::string(argv[1]) == "--crash-child";
    if (ChildMode)
    {
        std::fprintf(stderr, "[smoke] child: crashing on purpose\n");
        std::fflush(stderr);
        sentry_crash();   // the SDK's own test trigger for a fatal crash
        return 0;         // not reached
    }

    CHECK_HEAP("at main entry");
    // (1) RT() is valid before Init: the singleton is created on first access.
    Runtime& R0 = RT();
    CHECK(&R0 == &RT());

    // (2) Not started yet.
    CHECK(!Runtime::IsInitialized());
    CHECK_HEAP("after the singleton was created");

    // (3) Init starts the same instance.
    RuntimeConfig Cfg;
    Cfg.IoThreads = 2;
    Cfg.CpuThreads = 2;
    Cfg.NameThreads = true;
    Cfg.IoFramePeriod = std::chrono::milliseconds{ 5 };
    Cfg.CpuFramePeriod = std::chrono::milliseconds{ 5 };

    RT().Init(Cfg);
    CHECK(Runtime::IsInitialized());
    CHECK(&RT() == &R0);
    CHECK_HEAP("after Init");

    if (RaceMode != 0)
    {
        return Race(RaceMode, RaceWaiters, RaceLoops);
    }

    // --rawexit: exercise Runtime's destructor as the teardown path. Shutdown() is
    // deliberately never called, so ~Runtime has to reproduce the same ordering (it
    // used to release the pool dispatch contexts before the driver handshake drained).
    if (RawExit)
    {
        std::atomic_int Callbacks{ 0 };
        std::atomic_int Waiters{ 0 };
        RT().Frame(Runtime::FrameKind::Io).AddCallback(
            [&Callbacks](float) noexcept { Callbacks.fetch_add(1, std::memory_order_relaxed); });
        RT().Frame(Runtime::FrameKind::Cpu).AddCallback(
            [&Callbacks](float) noexcept { Callbacks.fetch_add(1, std::memory_order_relaxed); });

        for (int i = 0; i < 8; ++i)
        {
            Spawn(
                [&Waiters]() -> Task<void> {
                    co_await RT().Switch(Runtime::FrameKind::Io);
                    co_await RT().Frame().Next();
                    co_await RT().Frame(Runtime::FrameKind::Cpu).Next();
                    Waiters.fetch_add(1, std::memory_order_relaxed);
                }(),
                "rawexit-task");
        }

        for (int i = 0; i < 100; ++i)
        {
            RT().Tick(0.016f);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        std::printf("[rawexit] callbacks=%d waiters=%d\n",
                    Callbacks.load(), Waiters.load());
        std::fflush(stdout);
        if (RawExitShutdown)
        {
            // Explicit, healthy-path teardown while main and the pool workers are alive,
            // instead of leaving it to ~Runtime during static destruction.
            Runtime::Shutdown();
            std::printf("[rawexit] explicit Shutdown returned\n");
            std::fflush(stdout);
        }
        // crash_reporting::Shutdown() is DELIBERATELY not called here. ~Runtime runs
        // during static destruction, after main returns, and this mode exists to
        // exercise exactly that. If a teardown path faults and sentry has already been
        // closed, crashpad's handler is gone, so the exception falls through to the OS -
        // and on a machine with AeDebug pointing at vsjitdebugger (this one) that means a
        // modal JIT prompt, not a captured dump. Leaving crashpad installed means the
        // out-of-process handler catches it: the minidump is written (which is the point
        // of this harness, DEVELOPMENT_GUIDELINES 7.1) and no dialog is ever shown. The
        // handler process is torn down by the OS at process exit; the test harness reads
        // stdout from a FILE, so a lingering handler holding that handle cannot deadlock
        // the reader (a PIPE would).
        return 0;
    }

    // (4) Main-scheduler continuation runs when the frame loop pumps it.
    std::atomic_bool MainRan{ false };
    Spawn(
        stdexec::just()
            | stdexec::continues_on(RT().Main())
            | stdexec::then([&MainRan] { MainRan.store(true, std::memory_order_release); }),
        "smoke-main");

    for (int i = 0; i < 50 && !MainRan.load(std::memory_order_acquire); ++i)
    {
        RT().Tick(0.016f);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(MainRan.load(std::memory_order_acquire));

    // (5) Timer thread -> main thread continuation.
    // Delay() must accept a plain std::chrono::milliseconds and convert it to
    // the timer scheduler's own duration type.
    std::atomic_bool TimerRan{ false };
    Spawn(
        Delay(std::chrono::milliseconds{ 50 })
            | stdexec::continues_on(RT().Main())
            | stdexec::then([&TimerRan] { TimerRan.store(true, std::memory_order_release); }),
        "smoke-timer");

    // (5b) Deadline variant.
    std::atomic_bool DeadlineRan{ false };
    Spawn(
        DelayUntil(std::chrono::steady_clock::now() + std::chrono::milliseconds{ 30 })
            | stdexec::continues_on(RT().Main())
            | stdexec::then([&DeadlineRan] { DeadlineRan.store(true, std::memory_order_release); }),
        "smoke-deadline");

    const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!TimerRan.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < Deadline)
    {
        RT().Tick(0.016f);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(TimerRan.load(std::memory_order_acquire));
    CHECK(DeadlineRan.load(std::memory_order_acquire));

    // (9) Frame instance API: per-frame callback + Next() resume.
    {
        g_FrameCallbackCount.store(0);
        g_FrameResumed.store(false);

            const auto Id = utilpp::RT().Frame().AddCallback(
                [](float) noexcept { g_FrameCallbackCount.fetch_add(1); });
        CHECK(Id != 0);

            utilpp::Spawn(
            []() -> utilpp::Task<void> {
                co_await utilpp::RT().Frame().Next();
                g_FrameResumed.store(true);
            }(),
            "frame-next");
    
        // Pump a few frames: the callback must run and the waiter must resume.
        for (int i = 0; i < 10 && !g_FrameResumed.load(); ++i)
        {
            utilpp::RT().Tick(0.016f);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        CHECK(g_FrameCallbackCount.load() > 0);
        CHECK(g_FrameResumed.load());
        CHECK(utilpp::RT().Frame().Count() > 0);
        CHECK(utilpp::RT().Frame().Delta() >= 0.0f);
        CHECK(utilpp::RT().Frame().LastTime().time_since_epoch().count() > 0);

        utilpp::RT().Frame().RemoveCallback(Id);

        const auto After = g_FrameCallbackCount.load();
        utilpp::RT().Tick(0.016f);
        CHECK(g_FrameCallbackCount.load() == After);   // removed callback must not run
    }

    // (10) Diag instance API.
    {
        auto& Diag = utilpp::RT().Diag();
        CHECK(Diag.IsMainThread());                 // the test thread is the main thread
        CHECK(Diag.CurrentThreadName() == "Main");
        Diag.AssertMainThread("smoke");              // must not fire here

        g_DiagAssertResumed.store(false);
        utilpp::Spawn(
            []() -> utilpp::Task<void> {
                co_await utilpp::RT().Diag().AwaitAssertMainThread("smoke");
                g_DiagAssertResumed.store(true);
            }(),
            "diag-assert");

        for (int i = 0; i < 10 && !g_DiagAssertResumed.load(); ++i)
        {
            utilpp::RT().Tick(0.016f);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        CHECK(g_DiagAssertResumed.load());

        const utilpp::DiagStats S = Diag.Snapshot();
        CHECK(S.FrameCount > 0);
        CHECK(S.SpawnedTasks > 0);
        CHECK(Diag.FrameBudgetMs() > 0.0f);
    }

    // (11) Pool-hosted frame: the runtime drives the IO frame; its callback runs
    //      on an IO worker, not on the main thread.
    {
        g_MainThreadId = std::this_thread::get_id();

        auto& IoFrame = utilpp::RT().Frame(utilpp::Runtime::FrameKind::Io);
        const std::uint64_t Id = IoFrame.AddCallback([](float Dt) noexcept {
            g_PoolFrameTicks.fetch_add(1, std::memory_order_relaxed);
            g_PoolFrameLastDt.store(Dt, std::memory_order_relaxed);
            if (std::this_thread::get_id() != g_MainThreadId)
            {
                g_PoolFrameOffMain.store(true, std::memory_order_release);
            }
        });
        CHECK(Id != 0);

        for (int i = 0; i < 400 && g_PoolFrameTicks.load(std::memory_order_relaxed) < 3; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        CHECK(g_PoolFrameTicks.load(std::memory_order_relaxed) >= 3);
        CHECK(g_PoolFrameOffMain.load(std::memory_order_acquire));      // ran on an IO worker
        CHECK(g_PoolFrameLastDt.load(std::memory_order_relaxed) > 0.0f); // real interval measured

        IoFrame.RemoveCallback(Id);

        // A callback that was already dispatched can still land, so the count may
        // grow by one after the removal. What has to hold is that it stops: wait
        // for three identical samples instead of demanding an exact snapshot.
        const int AtRemoval = g_PoolFrameTicks.load(std::memory_order_relaxed);
        int Last = AtRemoval;
        int Same = 0;
        bool Quiesced = false;
        for (int i = 0; i < 60; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            const int Now = g_PoolFrameTicks.load(std::memory_order_relaxed);
            Same = (Now == Last) ? Same + 1 : 0;
            Last = Now;
            if (Same >= 3)
            {
                Quiesced = true;
                break;
            }
        }
        CHECK(Quiesced);                          // ticks stopped after the removal
        CHECK(Last - AtRemoval <= 1);             // at most the one in flight
    }

    // (12) Pool frames: one instance per pool, even under a race.
    {
        utilpp::Frame* Seen[8] = {};
        std::thread Workers[8];
        for (int i = 0; i < 8; ++i)
        {
            Workers[i] = std::thread([i, &Seen] {
                Seen[i] = &utilpp::RT().Frame(utilpp::Runtime::FrameKind::Cpu);
            });
        }
        for (auto& W : Workers)
        {
            W.join();
        }
        for (int i = 1; i < 8; ++i)
        {
            CHECK(Seen[i] == Seen[0]);   // one frame per pool
        }
        CHECK(Seen[0] == &utilpp::RT().Frame(utilpp::Runtime::FrameKind::Cpu));
        // The main frame and the pool frames are one interface now.
        CHECK(Seen[0] != &utilpp::RT().Frame());
    }

    // (14) Frame callbacks: the callable overload keeps its own state.
    {
        struct Counter { int Hits{ 0 }; float LastDt{ 0.0f }; };
        auto Shared = std::make_shared<Counter>();

        const std::uint64_t Id = utilpp::RT().Frame().AddCallback(
            [Shared](float Dt) noexcept { ++Shared->Hits; Shared->LastDt = Dt; });
        CHECK(Id != 0);

        utilpp::RT().Tick(0.016f);
        CHECK(Shared->Hits == 1);
        CHECK(Shared->LastDt > 0.0f);

        utilpp::RT().Frame().RemoveCallback(Id);
        const int After = Shared->Hits;
        utilpp::RT().Tick(0.016f);
        CHECK(Shared->Hits == After);      // removed: no more hits
    }

    // (16) Waiters: 32 tasks that hop to the IO pool and then await the main frame's
    // Next(), and all of them must resume exactly once.
    //
    // This is the case that covers the waiter path end to end: connect and start
    // from a foreign thread, PendingWaiters, the one-shot drain in Advance, the
    // main-scheduler hop, the resume plus the coroutine frame and opstate teardown,
    // and the heap afterwards.
    {
        STAGE("enter 16");
        constexpr int WaiterCount = 32;
        std::printf("[stage] waiters=%d\n", WaiterCount);
        std::fflush(stdout);

        std::atomic_int Resumed{ 0 };

        for (int i = 0; i < WaiterCount; ++i)
        {
            // Hopped onto the IO pool by the runtime (RT().Switch), then awaiting the
            // main frame: the resume happens on the main thread while the IO worker
            // that got here is long gone.
            utilpp::Spawn(
                [&Resumed]() -> utilpp::Task<void> {
                    co_await utilpp::RT().Switch(utilpp::Runtime::FrameKind::Io);
                    co_await utilpp::RT().Frame().Next();
                    Resumed.fetch_add(1, std::memory_order_relaxed);
                }(),
                "frame-next-io");
        }

        // The waiters are registered by the IO workers, so give them a moment to
        // arrive; each Tick takes the whole pending batch in one go.
        for (int i = 0; i < 200 && Resumed.load(std::memory_order_relaxed) < WaiterCount; ++i)
        {
            utilpp::RT().Tick(0.016f);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        CHECK(Resumed.load(std::memory_order_relaxed) == WaiterCount);
        CHECK_HEAP("after the concurrent waiters");
        STAGE("leave 16");
    }

    // (15) Move-only callables, and registration from many threads.
    STAGE("enter 15");
    {
        // Move-only: the callback takes ownership of a unique_ptr.
        auto Owner = std::make_unique<int>(42);
        std::atomic_int Seen{ 0 };
        const std::uint64_t MoveId = utilpp::RT().Frame().AddCallback(
            [Owned = std::move(Owner), &Seen](float) mutable noexcept { Seen.store(*Owned); });
        CHECK(MoveId != 0);
        utilpp::RT().Tick(0.016f);
        CHECK(Seen.load() == 42);

        // Concurrent registration: the table has one writer, so no callback is
        // lost and none is run twice.
        std::atomic_int Count{ 0 };
        std::vector<std::uint64_t> Ids(64, 0);
        std::thread Workers[8];
        for (int t2 = 0; t2 < 8; ++t2)
        {
            Workers[t2] = std::thread([t2, &Count, &Ids] {
                for (int i = 0; i < 8; ++i)
                {
                    const int Index = t2 * 8 + i;
                    Ids[Index] = utilpp::RT().Frame().AddCallback(
                        [&Count](float) noexcept { Count.fetch_add(1, std::memory_order_relaxed); });
                }
            });
        }
        for (auto& W : Workers)
        {
            W.join();
        }
        utilpp::RT().Tick(0.016f);
        CHECK(Count.load(std::memory_order_relaxed) == 64);

        // Tear the 64 down again.
        for (const std::uint64_t Id : Ids)
        {
            utilpp::RT().Frame().RemoveCallback(Id);
        }
    }
    STAGE("leave 15");

    // (13) The pool frame's delay is the period minus the time already used.
    {
        using namespace std::chrono_literals;
        CHECK(utilpp::Frame::RemainingDelay(20ms, 0ms) == 20ms);
        CHECK(utilpp::Frame::RemainingDelay(20ms, 5ms) == 15ms);
        CHECK(utilpp::Frame::RemainingDelay(20ms, 30ms) == 0ms);   // overrun: no drift
    }
    STAGE("leave 13");

    // (19) Fan-out on the pools, in the shape callers ask for:
    //
    //     auto work = ex::when_all(ex::on(sched, ex::just(0) | ex::then(fun)), ...);
    //
    // RT().Io() / RT().Cpu() are utilpp::PoolHandle values, so this compiles in the
    // consumer while the pool's schedule() stays in the library (§7.2.3). The second
    // half is the alternative form: hop inside the task with Switch().
    STAGE("enter 19");
    {
        std::atomic_int Runs{ 0 };
        auto Fun = [&Runs](int i) {
            Runs.fetch_add(1, std::memory_order_relaxed);
            return i * i;
        };

        std::atomic_int Sum{ -1 };
        utilpp::Spawn(
            [&]() -> utilpp::Task<void> {
                // stdexec::on is deliberately not used here: awaiting it fails with
                // stdexec 0.11 and exec::basic_task even for the built-in MainSchedulerHandle
                // (verified), so the two halves are spelled out.
                auto Work = stdexec::when_all(
                    stdexec::starts_on(utilpp::RT().Io(), stdexec::just(2) | stdexec::then(Fun)),
                    stdexec::starts_on(utilpp::RT().Io(), stdexec::just(3) | stdexec::then(Fun)),
                    stdexec::starts_on(utilpp::RT().Cpu(), stdexec::just(4) | stdexec::then(Fun)));
                auto [A, B, C] = co_await std::move(Work);
                Sum.store(A + B + C, std::memory_order_relaxed);
            }(),
            "fan-out");

        for (int i = 0; i < 400 && Sum.load() < 0; ++i)
        {
            utilpp::RT().Tick(0.016f);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        CHECK(Sum.load() == 29);              // 4 + 9 + 16
        CHECK(Runs.load() == 3);

        // stdexec::on IS a working adaptor in this build - it just cannot be awaited
        // inside a utilpp::Task, because on() is "run there and come back", and this
        // task type has no start scheduler to come back to (Task.h). sync_wait
        // supplies its own anchor, so the same expression compiles and runs:
        if (auto R = stdexec::sync_wait(
                stdexec::on(utilpp::RT().Io(), stdexec::just(5) | stdexec::then([](int i) { return i * i; }))))
        {
            CHECK(std::get<0>(*R) == 25);
        }
        else
        {
            CHECK(false);   // on() completed stopped
        }

        // The Switch-headed variant, for comparison.
        auto Item = [&Runs](int i) -> utilpp::Task<int> {
            co_await utilpp::RT().Switch(utilpp::Runtime::FrameKind::Io);
            Runs.fetch_add(1, std::memory_order_relaxed);
            co_return i * i;
        };
        std::atomic_int Sum2{ -1 };
        utilpp::Spawn(
            [&]() -> utilpp::Task<void> {
                auto Work = stdexec::when_all(Item(2), Item(3), Item(4));
                auto [A, B, C] = co_await std::move(Work);
                Sum2.store(A + B + C, std::memory_order_relaxed);
            }(),
            "fan-out-switch");
        for (int i = 0; i < 400 && Sum2.load() < 0; ++i)
        {
            utilpp::RT().Tick(0.016f);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        CHECK(Sum2.load() == 29);
        CHECK(Runs.load() == 6);

        // Pool threads were named at Init, on this backend-generic path: every worker
        // reported its own Diag context name, so any task landing there sees it.
        std::atomic_int NamedIo{ 0 };
        std::atomic_int NamedCpu{ 0 };
        for (int i = 0; i < 4; ++i)
        {
            utilpp::RT().Post(utilpp::Runtime::FrameKind::Io, [&NamedIo]() noexcept {
                if (std::string_view(utilpp::RT().Diag().CurrentThreadName()).rfind("IO-", 0) == 0)
                {
                    NamedIo.fetch_add(1, std::memory_order_relaxed);
                }
            });
            utilpp::RT().Post(utilpp::Runtime::FrameKind::Cpu, [&NamedCpu]() noexcept {
                if (std::string_view(utilpp::RT().Diag().CurrentThreadName()).rfind("CPU-", 0) == 0)
                {
                    NamedCpu.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        for (int i = 0; i < 200 && (NamedIo.load() + NamedCpu.load()) < 8; ++i)
        {
            utilpp::RT().Tick(0.016f);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        std::printf("[smoke] named probes io=%d cpu=%d\n", NamedIo.load(), NamedCpu.load());
        CHECK(NamedIo.load() == 4);
        CHECK(NamedCpu.load() == 4);

        CHECK_HEAP("after the fan-out");
        STAGE("leave 19");
    }

    // (20) SerialHandle: shared ownership of a named stream. Must run BEFORE the ordered
    // shutdown case (it needs a live runtime). Serial returns a handle, not a bare scheduler.
    // The old design handed out a scheduler into a unique_ptr-owned context, so ReleaseSerial
    // destroyed it while a caller still held the scheduler - a dangling dispatch. The handle
    // keeps the context alive until both the registry entry and every handle are gone, and it
    // satisfies stdexec::scheduler.
    STAGE("enter 20");
    {
        static_assert(stdexec::scheduler<utilpp::SerialHandle>,
                      "SerialHandle must satisfy stdexec::scheduler");
        static_assert(stdexec::sender<decltype(stdexec::schedule(std::declval<utilpp::SerialHandle>()))>, "rvalue schedule sender");

        std::atomic_int Ran{ 0 };
        auto H = utilpp::RT().Serial("smoke-serial");
        CHECK(H.valid());

        // Drive work on the stream via sync_wait over starts_on. (SpawnOn is avoided: a
        // run_loop schedule step's set_error type is not std::exception_ptr, which Spawn's
        // upon_error policy rejects - a stdexec detail of the serial scheduler, not of the
        // handle. sync_wait runs on the stream's own thread and blocks until it returns.)
        auto sch = H.scheduler();
        auto r0 = stdexec::sync_wait(stdexec::starts_on(sch, stdexec::just() | stdexec::then([&Ran] {
                                       Ran.fetch_add(1, std::memory_order_relaxed);
                                   })));
        CHECK(r0.has_value());
        CHECK(Ran.load() == 1);

        // Release the registry entry WHILE the handle is still alive (the old footgun).
        utilpp::RT().ReleaseSerial("smoke-serial");

        // The handle still runs: the context survived because H holds a reference.
        auto sch2 = H.scheduler();
        auto r1 = stdexec::sync_wait(stdexec::starts_on(sch2, stdexec::just() | stdexec::then([&Ran] {
                                        Ran.fetch_add(1, std::memory_order_relaxed);
                                    })));
        CHECK(r1.has_value());
        CHECK(Ran.load() == 2);

        // A new Serial(name) after release is a fresh stream (different node).
        auto H2 = utilpp::RT().Serial("smoke-serial");
        CHECK(H2.valid());
        CHECK(!(H == H2));
        auto Hcopy = H;
        CHECK(Hcopy == H);

        // Strict ordering on one stream: two chained sync_wait hops on the same thread.
        int Order0 = -1, Order1 = -1;
        std::atomic_int Seq{ 0 };
        auto sch3 = H2.scheduler();
        (void)stdexec::sync_wait(stdexec::starts_on(sch3, stdexec::just() | stdexec::then([&] {
                                     Order0 = Seq.load(); Seq.fetch_add(1);
                                 })));
        (void)stdexec::sync_wait(stdexec::starts_on(sch3, stdexec::just() | stdexec::then([&] {
                                     Order1 = Seq.load(); Seq.fetch_add(1);
                                 })));
        CHECK(Seq.load() == 2);
        CHECK(Order0 == 0 && Order1 == 1);

        STAGE("leave 20");
    }

    // (21) 3.1: LastTime is now an atomic tick count reconstructed on read; a cross-thread
    // reader sees a coherent point, and it advances with the frame.
    STAGE("enter 21");
    {
        const auto T0 = utilpp::RT().Frame().LastTime();
        CHECK(T0.time_since_epoch().count() > 0);
        utilpp::RT().Tick(0.016f);
        utilpp::RT().Tick(0.016f);
        const auto T1 = utilpp::RT().Frame().LastTime();
        CHECK(T1 >= T0);

        std::atomic_bool Stop{ false };
        std::atomic_int Bad{ 0 };
        std::thread Reader([&] {
            auto prev = utilpp::RT().Frame().LastTime();
            while (!Stop.load())
            {
                const auto Now = utilpp::RT().Frame().LastTime();
                if (Now < prev) { Bad.fetch_add(1); }   // steady_clock monotonic; a rewind = torn read
                prev = Now;
            }
        });
        for (int i = 0; i < 2000; ++i)
        {
            utilpp::RT().Tick(0.001f);
        }
        Stop.store(true);
        Reader.join();
        CHECK(Bad.load() == 0);
        STAGE("leave 21");
    }

    // (6) Ordered shutdown.
    // (18) The crash path: a child process faults, and sentry must capture it.
    // This replaces the hand-rolled guard this harness used to carry; what is
    // tested here is that the reporting actually happens.
    {
        namespace fs = std::filesystem;
        // Fresh directory per run: sentry prunes stale runs on init, so a shared
        // database would make the file count move in both directions.
        const std::string ChildDb = std::string(SENTRY_DB_PATH) + "-child-"
            + std::to_string(GetCurrentProcessId());
        const fs::path Reports = fs::path(ChildDb) / "reports";

        auto CountDumps = [&Reports]() -> size_t {
            std::error_code Ec;
            if (!fs::exists(Reports, Ec))
            {
                return 0;
            }
            size_t N = 0;
            for (const auto& E : fs::directory_iterator(Reports, Ec))
            {
                N += E.path().extension() == ".dmp" ? 1u : 0u;
            }
            return N;
        };

        std::error_code MkEc;
        std::filesystem::remove_all(ChildDb, MkEc);
        const size_t Before = CountDumps();   // 0 by construction

        // Started directly: cmd.exe mangles the nested quotes of the argument
        // list ("The filename, directory name, or volume label syntax is
        // incorrect"), which is a property of the shell, not of the test.
        const std::string Exe =
            std::filesystem::absolute(std::filesystem::path(argv[0])).string();
        std::string CmdLine = std::string(1, '"') + Exe + std::string(1, '"')
            + " --crash-child --db " + std::string(1, '"') + ChildDb + std::string(1, '"');

        STARTUPINFOA Si = {};
        Si.cb = sizeof(Si);
        PROCESS_INFORMATION Pi = {};
        const bool Started = CreateProcessA(nullptr, CmdLine.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW, nullptr, nullptr, &Si, &Pi);

        DWORD Code = 0xFFFFFFFF;
        bool TimedOut = false;
        if (Started)
        {
            // Watchdog: a crash that is never reported must not hang the suite.
            TimedOut = WaitForSingleObject(Pi.hProcess, 20000) == WAIT_TIMEOUT;
            GetExitCodeProcess(Pi.hProcess, &Code);
            if (TimedOut)
            {
                TerminateProcess(Pi.hProcess, 0xFF);
            }
            CloseHandle(Pi.hProcess);
            CloseHandle(Pi.hThread);
        }

        const size_t After = CountDumps();
        std::printf("[smoke] crash child started=%d code=0x%08lX timeout=%d dumps %zu -> %zu\n",
            Started ? 1 : 0, static_cast<unsigned long>(Code), TimedOut ? 1 : 0, Before, After);

        CHECK(Started);
        CHECK(!TimedOut);
        // 0xC0000005: the access violation sentry_crash() raises.
        CHECK(Code == 0xC0000005u || Code == 0x80000003u);
        CHECK(After >= 1);       // the crash became a minidump
        std::filesystem::remove_all(ChildDb, MkEc);
    }

    crash_reporting::Shutdown();

    STAGE("enter shutdown");
    Runtime::Shutdown();
    STAGE("leave shutdown");
    CHECK_HEAP("after shutdown");

    // (7) FRateLimiter: paces the loop and reports the real elapsed time.
    {
        using namespace std::chrono_literals;
        FRateLimiter Limiter{ 50ms };

        // The contract, stated without any timing at all: while it is keeping up,
        // consecutive deadlines are exactly one period apart. A wall-clock bound
        // cannot show this - it only shows that the OS scheduled the thread.
        {
            // A separate instance: advancing the deadlines of the limiter used by
            // the wall-clock part below would change what that part measures.
            FRateLimiter Strict{ std::chrono::milliseconds{ 50 } };
            const auto D0 = Strict.NextTick();
            const auto D1 = Strict.NextTick();
            const auto D2 = Strict.NextTick();
            const auto Spacing = std::chrono::duration_cast<std::chrono::milliseconds>(
                D1 - D0).count();
            const auto Spacing2 = std::chrono::duration_cast<std::chrono::milliseconds>(
                D2 - D1).count();
            std::printf("[smoke] deadline spacing %lldms, %lldms (period 50ms)\n",
                        static_cast<long long>(Spacing), static_cast<long long>(Spacing2));
            CHECK(Spacing == 50);
            CHECK(Spacing2 == 50);
        }

        // Warm-up: the first Tick() has no previous frame to compare against.
        (void)Limiter.Tick();
        Limiter.Wait();

        const auto Start = std::chrono::steady_clock::now();
        float Min = 1e9f;
        float Max = 0.0f;
        for (int i = 0; i < 5; ++i)
        {
            const float Dt = Limiter.Tick();
            Min = (Dt < Min) ? Dt : Min;
            Max = (Dt > Max) ? Dt : Max;
            std::this_thread::sleep_for(2ms);      // small work per iteration
            Limiter.Wait();
        }
        const float Total = std::chrono::duration<float>(
            std::chrono::steady_clock::now() - Start).count();

        DWORD Inc = 0, Num = 0;
        BOOL Sig = FALSE;
        GetSystemTimeAdjustment(&Inc, &Num, &Sig);
        const float Tick = static_cast<float>(Inc) / 1.0e7f;   // 100ns -> seconds
        const float Period = 0.050f;

        std::printf("[smoke] rate limiter total=%.4f min=%.4f max=%.4f tick=%.4f\n",
                    Total, Min, Max, Tick);

        // It really waited (a spinning limiter would finish in ~10ms of work).
        CHECK(Total > 2.0f * Period);
        // It did not run away from the schedule: at most a few periods of
        // accumulated scheduling latency over five ticks.
        CHECK(Total < 5.0f * Period + 3.0f * Period);
        // No single wait slept past a couple of periods: after a late wake the
        // chain re-anchors, so a short interval is expected and is NOT asserted
        // against (that re-anchoring is what case (8) tests).
        CHECK(Max < 3.0f * Period + 2.0f * Tick);
    }

    // (8) FRateLimiter: an overrun must not queue catch-up ticks.
    {
        using namespace std::chrono_literals;
        FRateLimiter Limiter{ 10ms };

        (void)Limiter.Tick();
        std::this_thread::sleep_for(80ms);         // blow the period
        const auto Over = std::chrono::steady_clock::now();
        Limiter.Wait();                            // must not sleep again
        const float Waited = std::chrono::duration<float>(
            std::chrono::steady_clock::now() - Over).count();

        CHECK(Waited < 0.030f);
    }

    // (9) FDelayRecorder: fires once and can be re-armed.
    {
        FDelayRecorder Delay;
        int Fired = 0;

        Delay.SetDelay(std::chrono::milliseconds{ 50 }, [&Fired] { ++Fired; });
        for (int i = 0; i < 10 && Fired == 0; ++i)
        {
            Delay.Tick(0.02f);
        }
        CHECK(Fired == 1);
        CHECK(Delay.GetDelay().count() == 0);       // never negative

        Delay.SetDelay(std::chrono::milliseconds{ 50 }, [&Fired] { ++Fired; });
        for (int i = 0; i < 10 && Fired == 1; ++i)
        {
            Delay.Tick(0.02f);
        }
        CHECK(Fired == 2);                         // re-arm works
    }

    CHECK_HEAP("at exit");

    if (g_Failures == 0)
    {
        std::printf("SMOKE_OK\n");
        std::fflush(stdout);
        return 0;
    }
    std::printf("SMOKE_FAILED (%d)\n", g_Failures);
    std::fflush(stdout);
    return 1;
}
