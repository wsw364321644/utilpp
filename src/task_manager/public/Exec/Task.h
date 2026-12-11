#pragma once

// =============================================================================
// Task - coroutine task alias and spawn helpers
//
// Reuses exec::task<T> directly; provides only a shorter alias, a uniform error
// policy (no std::terminate on detached exceptions), and async_scope lifetime
// management (no UB from Runtime destroyed before task completion).
//
// Programming model:
//   - multi-step flow (download->verify->write->UI): task<T> + co_await
//   - fixed-topology data pipeline: sender combinators (then/on/when_all/bulk)
//   - per-frame hot path: Frame::AddCallback (coroutines allocate per call)
// =============================================================================

#include "Runtime.h"
#include "Diag.h"

#include <exec/task.hpp>
#include <exec/async_scope.hpp>
#include <exec/start_detached.hpp>
#include <stdexec/execution.hpp>

#include <chrono>
#include <exception>
#include <type_traits>
#include <utility>

namespace utilpp
{
    // -------------------------------------------------------------------------
    // Coroutine task alias
    //
    // The task does NOT stick to the scheduler it was started on: after every
    // await the coroutine continues on the thread that completed the await.
    // Thread changes are therefore always explicit (continues_on / starts_on),
    // which is what the rest of this runtime assumes.
    //
    // exec::task's default context is the sticky one, and it re-schedules the
    // coroutine back to its starting scheduler after every await. That is not
    // used here: the reschedule costs a cross-thread transfer the caller never
    // asked for, and it keeps a reference to that scheduler alive across the
    // await, which the shutdown sequence then has to account for
    // (agent/README.md §7.2.3). The no-affinity context does not reschedule.
    // -------------------------------------------------------------------------
    template <class T>
    using Task = ::exec::basic_task<T, ::exec::__task::inline_task_context<T>>;

    // Timer scheduler duration type (steady_clock::duration). Delay/DelayUntil
    // convert to it: exec::schedule_after / schedule_at require that exact type.
    using TimerDuration = TimedScheduler::duration;

    using StopSource = stdexec::inplace_stop_source;
    using StopToken  = stdexec::inplace_stop_token;

    // -------------------------------------------------------------------------
    // Error policy
    //
    // WithErrorPolicy logs exceptions and stopped instead of terminating. It
    // intercepts exception_ptr only; senders with a custom error type must be
    // converted by the caller before Spawn (intentional compile-time constraint).
    // -------------------------------------------------------------------------
    namespace detail
    {
        // Exported: the Spawn template in this header calls it, so consumers of
        // the shared library must be able to link it.
        TASK_MANAGER_EXPORT void ReportTaskException(const std::exception_ptr& E, const char* Context) noexcept;

        template <class Sndr>
        [[nodiscard]] auto WithErrorPolicy(Sndr&& S, const char* Context)
        {
            return std::forward<Sndr>(S)
                 | stdexec::upon_error([Context](const std::exception_ptr& E) noexcept {
                       ReportTaskException(E, Context);
                   })
                 | stdexec::upon_stopped([]() noexcept {
                       RT().Diag().RecordStopped();
                   });
        }
    }  // namespace detail

    // -------------------------------------------------------------------------
    // Spawn - start a detached task (fire-and-forget) under the runtime scope.
    //
    // Context must have static storage (a string literal): error handling may run
    // after the caller's frame is gone. async_scope::spawn nests internally; do
    // not nest manually or when_empty will never observe empty.
    // -------------------------------------------------------------------------
    template <class Sndr>
    void Spawn(Sndr&& S, const char* Context = "<anonymous>")
    {
        RT().Diag().RecordSpawned();
        auto Guarded = detail::WithErrorPolicy(std::forward<Sndr>(S), Context);

        RT().Scope().spawn(std::move(Guarded));
    }

    // -------------------------------------------------------------------------
    // SpawnOn - start on a given scheduler
    // -------------------------------------------------------------------------
    template <class Sched, class Sndr>
    void SpawnOn(Sched Where, Sndr&& S, const char* Context = "<anonymous>")
    {
        Spawn(stdexec::starts_on(std::move(Where), std::forward<Sndr>(S)), Context);
    }

    template <class Sndr>
    void SpawnOnMain(Sndr&& S, const char* Context = "<anonymous>")
    {
        SpawnOn(RT().Main(), std::forward<Sndr>(S), Context);
    }

    // SpawnOn accepts RT().Main() / RT().Timer() / RT().Serial(name) and the pool
    // handles below. RT().Io() / RT().Cpu() return a utilpp::PoolHandle, not the pool's
    // own scheduler: the handle satisfies stdexec::scheduler while the pool's
    // schedule() - and the std::vector bookkeeping it walks - stays compiled in this
    // library, which is what makes it safe across a /MT module boundary
    // (agent/README.md §7.2.3).
    template <class Sndr>
    void SpawnOnIo(Sndr&& S, const char* Context = "<anonymous>")
    {
        SpawnOn(RT().Io(), std::forward<Sndr>(S), Context);
    }

    template <class Sndr>
    void SpawnOnCpu(Sndr&& S, const char* Context = "<anonymous>")
    {
        SpawnOn(RT().Cpu(), std::forward<Sndr>(S), Context);
    }

    // ---------------------------------------------------------------------
    // SpawnInto - start a task into a caller-owned exec::async_scope "group".
    //
    // Header template => `Group.spawn(...)` (and its op-state new/delete) are
    // instantiated in the CALLER's module, so they stay in the caller's /MT heap.
    // Register AFTER spawning: the on_empty watcher utilpp arms then connects with the
    // task already active, so it observes a real empty - and the group auto-unregisters
    // once drained; a later SpawnInto reuses/re-registers it. Shutdown drains still-
    // registered groups before releasing the pools.
    // ---------------------------------------------------------------------
    template <class Sndr>
    void Runtime::SpawnInto(AsyncScope& Group, Sndr&& S, const char* Context)
    {
        RT().Diag().RecordSpawned();
        auto Guarded = detail::WithErrorPolicy(std::forward<Sndr>(S), Context);
        Group.spawn(std::move(Guarded));
        RT().RegisterGroup(Group);   // after spawn, so the watcher sees active work
    }

    // A task may also hop itself, which avoids one transfer at the start:
    //
    //     utilpp::Spawn([&]() -> utilpp::Task<void> {
    //         co_await utilpp::RT().Switch(utilpp::Runtime::FrameKind::Io);
    //         ...
    //     }(), "io-work");

    // -------------------------------------------------------------------------
    // SpawnFuture - start and return an awaitable, cancellable future.
    //
    // Differs from Spawn: caller can wait/take the result; destroying the future
    // requests cancellation; exceptions propagate to the caller instead of being
    // swallowed. Never block the main thread on the returned future - co_await it.
    // (This is async_scope::spawn_future, not the stdexec sender adaptor.)
    // -------------------------------------------------------------------------
    template <class Sndr>
    [[nodiscard]] auto SpawnFuture(Sndr&& S)
    {
        RT().Diag().RecordSpawned();
        return RT().Scope().spawn_future(std::forward<Sndr>(S));
    }

    template <class T>
    [[nodiscard]] auto SpawnFuture(Task<T> Work)
    {
        RT().Diag().RecordSpawned();
        return RT().Scope().spawn_future(std::move(Work));
    }

    // -------------------------------------------------------------------------
    // Delay - co_await-able timers, complete on the timer thread.
    //
    // Any std::chrono duration is accepted (milliseconds, seconds, chrono
    // literals). It is converted to the timer scheduler's duration type
    // (steady_clock::duration); the conversion is implicit because std::chrono
    // only converts implicitly when it is exact - e.g. ms -> ns is fine,
    // ms -> s (truncating) is a compile error.
    //
    // exec::task restores a coroutine to the scheduler it was started on, not the
    // pre-await context. To continue on the main thread after a delay, write
    // explicitly: co_await stdexec::continues_on(Delay(...), RT().Main()).
    // -------------------------------------------------------------------------
    template <class Rep, class Period>
    [[nodiscard]] auto Delay(std::chrono::duration<Rep, Period> D)
    {
        return ::exec::schedule_after(RT().Timer(), D);
    }

    // Deadline timer. Accepts a time point on any clock and converts it to the
    // timer scheduler's clock (steady_clock).
    template <class Clock, class Duration>
    [[nodiscard]] auto DelayUntil(std::chrono::time_point<Clock, Duration> Tp)
    {
        if constexpr (std::is_same_v<Clock, std::chrono::steady_clock>)
        {
            return ::exec::schedule_at(RT().Timer(),
                                       std::chrono::time_point_cast<TimerDuration>(Tp));
        }
        else
        {
            // Different clock: convert through the remaining interval.
            const auto Delta = Tp - Clock::now();
            return ::exec::schedule_at(RT().Timer(),
                                       std::chrono::steady_clock::now()
                                           + std::chrono::duration_cast<TimerDuration>(Delta));
        }
    }

    // -------------------------------------------------------------------------
    // WhenIdle - sender that completes when the scope drains (test/debug).
    // Never call on the main thread (blocks the frame loop).
    // -------------------------------------------------------------------------
    template <class Sndr>
    [[nodiscard]] auto WhenIdle(Sndr&& S)
    {
        return RT().Scope().when_empty(std::forward<Sndr>(S));
    }

}  // namespace utilpp
