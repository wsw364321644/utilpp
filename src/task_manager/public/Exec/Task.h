#pragma once

#include "Runtime.h"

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

    // Coroutine task alias: after every await the coroutine continues on the thread
    // that completed the await (no scheduler stickiness; hops are explicit).
    template <class T>
    using Task = ::exec::basic_task<T, ::exec::__task::inline_task_context<T>>;

    using TimerDuration = TimedScheduler::duration;

    using StopSource = stdexec::inplace_stop_source;
    using StopToken  = stdexec::inplace_stop_token;

    namespace detail
    {
        // Logs instead of std::terminate; linkable across the shared boundary.
        TASK_MANAGER_EXPORT void ReportTaskException(const std::exception_ptr& E, const char* Context) noexcept;

        // Exceptions and cancellation are swallowed after logging. Senders with a
        // custom error type must be converted by the caller first.
        template <class Sndr>
        [[nodiscard]] auto WithErrorPolicy(Sndr&& S, const char* Context)
        {
            return std::forward<Sndr>(S)
                 | stdexec::upon_error([Context](const std::exception_ptr& E) noexcept {
                       ReportTaskException(E, Context);
                   })
                     | stdexec::upon_stopped([]() noexcept {});
    }
    }

    // Fire-and-forget under the runtime scope. Context must be static storage
    // (error handling may run after the caller frame is gone). Do not nest spawn
    // calls manually - when_empty would never observe empty.
    template <class Sndr>
    void Spawn(Sndr&& S, const char* Context = "<anonymous>")
    {
        auto Guarded = detail::WithErrorPolicy(std::forward<Sndr>(S), Context);

        RT().Scope().spawn(std::move(Guarded));
    }

    // Start on a given scheduler (Main/Timer/Serial/Io/Cpu handles).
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

    // Caller-owned drainable group: spawn first, then register (the empty-watcher
    // arms against active work; a group that later empties unregisters itself, and
    // a later SpawnInto re-registers). Shutdown drains still-registered groups
    // before releasing pools. Header template keeps the op-state alloc on the
    // caller's heap across the /MT boundary.
    template <class Sndr>
    void Runtime::SpawnInto(AsyncScope& Group, Sndr&& S, const char* Context)
    {
        auto Guarded = detail::WithErrorPolicy(std::forward<Sndr>(S), Context);
        Group.spawn(std::move(Guarded));
        RT().RegisterGroup(Group);   // after spawn, so the watcher sees active work
    }

    // Start and return an awaitable future: caller can co_await/take the result;
    // destroying the future requests cancellation; exceptions reach the caller.
    // Never block the main thread on it - co_await it.
    template <class Sndr>
    [[nodiscard]] auto SpawnFuture(Sndr&& S)
    {
        return RT().Scope().spawn_future(std::forward<Sndr>(S));
    }

    template <class T>
    [[nodiscard]] auto SpawnFuture(Task<T> Work)
    {
        return RT().Scope().spawn_future(std::move(Work));
    }

    // Timers: complete on the timer thread. To continue on main afterwards, hop
    // explicitly: co_await stdexec::continues_on(Delay(...), RT().Main()).
    // Duration must convert exactly to steady_clock::duration (ms->ns ok, ms->s is a
    // compile error - implicit-truncating conversions are rejected by chrono).
    template <class Rep, class Period>
    [[nodiscard]] auto Delay(std::chrono::duration<Rep, Period> D)
    {
        return ::exec::schedule_after(RT().Timer(), D);
    }

    // Deadline variant; non-steady clocks are converted through the remaining interval.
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
            const auto Delta = Tp - Clock::now();
            return ::exec::schedule_at(RT().Timer(),
                                       std::chrono::steady_clock::now()
                                           + std::chrono::duration_cast<TimerDuration>(Delta));
        }
    }

    // Completes S when the runtime scope drains. Test/debug only - calling it on the
    // main thread blocks the frame loop that must pump the drain.
    template <class Sndr>
    [[nodiscard]] auto WhenIdle(Sndr&& S)
    {
        return RT().Scope().when_empty(std::forward<Sndr>(S));
    }

}
