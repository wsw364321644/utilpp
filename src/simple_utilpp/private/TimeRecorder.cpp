#include "TimeRecorder.h"

#include <thread>

FTimeRecorder::FTimeRecorder()
{
    CurTickTime = std::chrono::steady_clock::now();
    StartTime = CurTickTime;
}

std::chrono::steady_clock::duration FTimeRecorder::Tick()
{
    LastTickTime = CurTickTime;
    CurTickTime = std::chrono::steady_clock::now();
    return CurTickTime - LastTickTime;
}

void FTimeRecorder::Reset()
{
    StartTime = LastTickTime = CurTickTime = std::chrono::steady_clock::now();
}

float FTimeRecorder::GetDeltaSec() const
{
    return std::chrono::duration<float>(CurTickTime - LastTickTime).count();
}

FDelayRecorder::FDelayRecorder()
{
}

void FDelayRecorder::Tick()
{
    const auto Now = std::chrono::steady_clock::now();
    const auto Delta = Now - LastTickTime;
    LastTickTime = Now;

    Tick(std::chrono::duration<float>(Delta).count());
}

void FDelayRecorder::Tick(float delta)
{
    const auto DelayNs = std::chrono::duration_cast<std::chrono::nanoseconds>(Delay);
    if (Elapsed >= DelayNs)
    {
        return;                     // already fired
    }

    Elapsed += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<float>(delta));

    if (Elapsed >= DelayNs)
    {
        if (DelayEndDelegate)
        {
            DelayEndDelegate();
        }
    }
}

void FDelayRecorder::SetDelay(std::chrono::milliseconds duration, FDelayEndDelegate delegate)
{
    DelayEndDelegate = std::move(delegate);
    Delay = duration;
    Elapsed = std::chrono::nanoseconds{ 0 };
    LastTickTime = std::chrono::steady_clock::now();
}

std::chrono::milliseconds FDelayRecorder::GetDelay() const
{
    const auto Remaining = Delay - std::chrono::duration_cast<std::chrono::milliseconds>(Elapsed);
    return Remaining.count() > 0 ? Remaining : std::chrono::milliseconds{ 0 };
}

std::chrono::milliseconds FDelayRecorder::GetDelayConfig() const
{
    return Delay;
}

void FDelayRecorder::Clear()
{
    DelayEndDelegate = nullptr;
    Delay = std::chrono::milliseconds{ 0 };
    Elapsed = std::chrono::nanoseconds{ 0 };
}

FRateLimiter::FRateLimiter(std::chrono::steady_clock::duration Period)
    : TickPeriod(Period)
    , NextTime(std::chrono::steady_clock::now() + Period)
{
}

float FRateLimiter::Tick() noexcept
{
    return std::chrono::duration<float>(Recorder.Tick()).count();
}

std::chrono::steady_clock::time_point FRateLimiter::NextTick() noexcept
{
    const auto Now = std::chrono::steady_clock::now();
    if (NextTime <= Now)
    {
        NextTime = Now;             // late: restart the schedule from now
    }

    const auto Deadline = NextTime;
    NextTime += TickPeriod;
    return Deadline;
}

void FRateLimiter::Wait() noexcept
{
    const auto Deadline = NextTick();
    const auto Now = std::chrono::steady_clock::now();
    if (Deadline > Now)
    {
        std::this_thread::sleep_until(Deadline);
    }
}

void FRateLimiter::SetPeriod(std::chrono::steady_clock::duration Period) noexcept
{
    TickPeriod = Period;
    NextTime = std::chrono::steady_clock::now() + Period;
}
