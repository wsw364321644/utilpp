#pragma once
#include <stdint.h>
#include <chrono>
#include <functional>
#include <std_ext.h>
#include "simple_export_ppdefs.h"

// FTimeRecorder - measures the time between ticks.
//
// Tick() advances the window and returns the time since the previous Tick().
// All accessors are relative to the last Tick(), so the order is
// Tick() -> GetDelta().
class SIMPLE_UTIL_EXPORT FTimeRecorder {
public:
    FTimeRecorder();

    // Advances the window; returns the time since the previous Tick().
    std::chrono::steady_clock::duration Tick();

    // Resets every window (the total time restarts as well).
    void Reset();

    // Seconds since the previous Tick().
    [[nodiscard]] float GetDeltaSec() const;

    template<class T ,std::enable_if_t<is_specialization_v<T,std::chrono::duration>,int> = 0>
    [[nodiscard]] constexpr T GetDelta()const {
        return std::chrono::duration_cast<T>(CurTickTime - LastTickTime);
    }
    template<class T, std::enable_if_t<is_specialization_v<T, std::chrono::duration>, int> = 0>
    [[nodiscard]] T GetDeltaToNow()const {
        return std::chrono::duration_cast<T>(std::chrono::steady_clock::now() - CurTickTime);
    }
    template<class T, std::enable_if_t<is_specialization_v<T, std::chrono::duration>, int> = 0>
    [[nodiscard]] T GetTotalTime()const {
        return std::chrono::duration_cast<T>(CurTickTime - StartTime);
    }
private:
    std::chrono::steady_clock::time_point StartTime;
    std::chrono::steady_clock::time_point LastTickTime;
    std::chrono::steady_clock::time_point CurTickTime;
};

// FDelayRecorder - one-shot countdown, driven by Tick().
//
// The delegate fires once, when the accumulated time reaches the configured
// delay. SetDelay() re-arms the countdown; Clear() disarms it.
class SIMPLE_UTIL_EXPORT FDelayRecorder {
public:
    typedef std::function<void()> FDelayEndDelegate;
    FDelayRecorder();
    void Tick();
    void Tick(float delta);
    template<class T ,std::enable_if_t<is_specialization_v<T,std::chrono::duration>,int> = 0>
    void SetDelay(T duration, FDelayEndDelegate Delegate) {
        SetDelay(std::chrono::duration_cast<std::chrono::milliseconds>(duration), std::move(Delegate));
    }
    void SetDelay(std::chrono::milliseconds duration, FDelayEndDelegate delegate);

    // Time left until the delegate fires; 0 once it has fired.
    [[nodiscard]] std::chrono::milliseconds GetDelay() const;

    // The configured delay.
    [[nodiscard]] std::chrono::milliseconds GetDelayConfig() const;

    void Clear();
private:
    FDelayEndDelegate DelayEndDelegate;
    std::chrono::milliseconds Delay{ 0 };
    std::chrono::nanoseconds Elapsed{ 0 };
    std::chrono::steady_clock::time_point LastTickTime;
};

// FRateLimiter - paces a loop to a target rate and reports the real elapsed time.
//
// FTimeRecorder only measures; this one also waits, so a loop runs at the
// target rate instead of spinning as fast as the CPU allows:
class SIMPLE_UTIL_EXPORT FRateLimiter {
public:
    explicit FRateLimiter(std::chrono::steady_clock::duration Period);

    // Real seconds since the previous Tick().
    [[nodiscard]] float Tick() noexcept;

    // Absolute deadline of the next tick; advances the schedule by one period.
    [[nodiscard]] std::chrono::steady_clock::time_point NextTick() noexcept;

    // Sleeps until the next tick. Blocks the calling thread.
    void Wait() noexcept;

    [[nodiscard]] std::chrono::steady_clock::duration GetPeriod() const noexcept { return TickPeriod; }

    // Changes the period and restarts the schedule.
    void SetPeriod(std::chrono::steady_clock::duration Period) noexcept;

private:
    FTimeRecorder Recorder;
    std::chrono::steady_clock::duration TickPeriod;
    std::chrono::steady_clock::time_point NextTime;
};
