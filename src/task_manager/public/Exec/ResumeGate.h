#pragma once

#include <atomic>
#include <cassert>
#include <coroutine>
#include <mutex>
#include <optional>
#include <utility>

#include <stdexec/stop_token.hpp>

namespace utilpp
{
    // Job pause/resume gate that also owns the job's terminal-cancel stop source.
    // Flow: job parks with `if (!co_await Gate.Wait()) co_return;`.
    //   Pause()  - reversible freeze at the next checkpoint (does not touch a parked waiter);
    //   Resume() - wakes a parked job with true; ignored once cancelled;
    //   Cancel() - terminal: wakes a parked job with false AND request_stops the token
    //              handed to awaited senders/pools. Irreversible.
    // One gate = one waiter (one job coroutine). resume() runs the job on the CALLING
    // thread; the job re-establishes its context afterwards (e.g. co_await EnsureMain).
    // The gate must outlive the parked coroutine and any in-flight resume.
    class ResumeGate
    {
        ResumeGate* Gate_;

    public:
        class Awaiter
        {
            ResumeGate* Gate_;

        public:
            explicit Awaiter(ResumeGate* G) noexcept : Gate_(G) {}

            // Fast path (lock-free): neither paused nor cancelled -> run through.
            bool await_ready() const noexcept
            {
                return !Gate_->Paused_.load(std::memory_order_acquire) &&
                       !Gate_->CancelRequested_.load(std::memory_order_acquire);
            }

            // Park sequence: claim the slot (Waiting_) under the lock, then arm the
            // stop callback OUTSIDE it (stdexec fires it inline if already stopped,
            // which would re-lock). The re-check after arming catches a Cancel/Resume
            // that fired while the callback was being armed: Parked_ was still false,
            // nobody took the handle, so bail and continue inline.
            bool await_suspend(std::coroutine_handle<> H)
            {
                {
                    std::lock_guard Lock(Gate_->Mtx_);
                    if (Gate_->CancelRequested_ || !Gate_->Paused_) {
                        return false;
                    }
                    // Assert text meaning: a second concurrent Wait() on one gate -
                    // it would overwrite the parked handle and strand the first job.
                    assert(!Gate_->Waiting_ && "ResumeGate is one-waiter-per-job");
                    Gate_->Waiting_ = H;
                    Gate_->Parked_ = false;
                }

                Gate_->Cb_.emplace(Gate_->Stop_.get_token(), CancelWake{ Gate_ });

                std::lock_guard Lock(Gate_->Mtx_);
                if (Gate_->CancelRequested_ || !Gate_->Paused_) {
                    // Cancel/Resume raced the arm and skipped an unparked handle: take back.
                    Gate_->Waiting_ = {};
                    return false;
                }
                Gate_->Parked_ = true;   // from here CancelWake/Resume may take H
                return true;
            }

            // true = resumed normally; false = cancelled (terminal).
            bool await_resume() const noexcept
            {

                if (Gate_->Cb_) {
                    Gate_->Cb_.reset();
                }
                return !Gate_->CancelRequested_.load(std::memory_order_acquire);
            }
        };

        Awaiter Wait() noexcept { return Awaiter{ this }; }

        // Job's terminal-cancel token: hand to awaited senders / BoundedPool::Acquire.
        [[nodiscard]] auto get_stop_token() const noexcept { return Stop_.get_token(); }

        // Freeze at the next checkpoint; ignored once cancelled.
        void Pause()
        {
            std::lock_guard Lock(Mtx_);
            if (!CancelRequested_) { Paused_.store(true, std::memory_order_release); }
        }

        // Release a parked job (await_resume -> true); no-op once cancelled.
        void Resume()
        {
            std::coroutine_handle<> H;
            {
                std::lock_guard Lock(Mtx_);
                if (CancelRequested_) { return; }
                Paused_.store(false, std::memory_order_release);
                if (Parked_) { H = std::exchange(Waiting_, {}); Parked_ = false; }
            }
            if (H) { H.resume(); }
        }

        // Terminal cancel: wake a parked job (await_resume -> false) then interrupt
        // in-flight awaits. Never resume while holding Mtx_.
        void Cancel()
        {
            std::coroutine_handle<> H;
            {
                std::lock_guard Lock(Mtx_);
                CancelRequested_.store(true, std::memory_order_release);
                Paused_.store(false, std::memory_order_release);
                if (Parked_) { H = std::exchange(Waiting_, {}); Parked_ = false; }
            }
            if (H) { H.resume(); }
            Stop_.request_stop();
        }

    private:
        // Raw request_stop()/shutdown wake: takes the handle only when Parked_, else
        // await_suspend's post-arm re-check continues the job inline.
        struct CancelWake {
            ResumeGate* G;
            void operator()() const noexcept {
                std::coroutine_handle<> H;
                {
                    std::lock_guard Lock(G->Mtx_);
                    if (G->Parked_) { H = std::exchange(G->Waiting_, {}); G->Parked_ = false; }

                }
                if (H) { H.resume(); }
            }
        };

        stdexec::inplace_stop_source Stop_;
        std::atomic_bool Paused_{ false };
        std::atomic_bool CancelRequested_{ false };
        std::mutex Mtx_;
        std::coroutine_handle<> Waiting_{};
        bool Parked_ = false;
        std::optional<stdexec::inplace_stop_callback<CancelWake>> Cb_;
    };
}
