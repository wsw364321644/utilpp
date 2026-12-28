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
    // Job pause/resume gate. Owns NO stop source: cancellation is observed from the
    // inplace_stop_token passed to Wait(token) (typically the task's merged token).
    // Flow: job parks with `if (!co_await Gate.Wait(tok)) co_return;`.
    //   Pause()  - reversible freeze at the next checkpoint (does not touch a parked waiter);
    //   Resume() - wakes a parked job with true;
    //   Wait(tok) registers the wake on tok: any upstream stop wakes the parked job with false.
    // One gate = one waiter (one job coroutine). resume() runs the job on the CALLING
    // thread; the job re-establishes its context afterwards (e.g. co_await EnsureMain).
    // The gate must outlive the parked coroutine and any in-flight resume; the stop source
    // behind tok must outlive the gate (its armed callback deregisters from that source).
    class ResumeGate
    {
    public:
        class Awaiter
        {
            ResumeGate*                 Gate_;
            stdexec::inplace_stop_token Tok_;

        public:
            Awaiter(ResumeGate* G, stdexec::inplace_stop_token Tok) noexcept
                : Gate_(G), Tok_(Tok) {}

            // Fast path (lock-free): not paused and not cancelled -> run through.
            bool await_ready() const noexcept
            {
                return !Gate_->Paused_.load(std::memory_order_acquire) &&
                       !Tok_.stop_requested();
            }

            // Park sequence: claim the slot (Waiting_) under the lock, then arm the
            // token's stop callback OUTSIDE it (stdexec fires it inline if already stopped,
            // which would re-lock). The re-check after arming catches a stop/Resume that
            // fired while the callback was being armed: Parked_ was still false, nobody took
            // the handle, so bail and continue inline.
            bool await_suspend(std::coroutine_handle<> H)
            {
                assert(!Gate_->Cb_ && "ResumeGate reused while a previous wait is still armed");
                {
                    std::lock_guard Lock(Gate_->Mtx_);
                    if (Tok_.stop_requested() || !Gate_->Paused_) {
                        return false;
                    }
                    // Assert text meaning: a second concurrent Wait() on one gate -
                    // it would overwrite the parked handle and strand the first job.
                    assert(!Gate_->Waiting_ && "ResumeGate is one-waiter-per-job");
                    Gate_->Waiting_ = H;
                    Gate_->Parked_ = false;
                }

                Gate_->Cb_.emplace(Tok_, Wake{ Gate_ });

                std::lock_guard Lock(Gate_->Mtx_);
                if (Tok_.stop_requested() || !Gate_->Paused_) {
                    // Stop/Resume raced the arm and skipped an unparked handle: take back.
                    Gate_->Waiting_ = {};
                    return false;
                }
                Gate_->Parked_ = true;   // from here Wake/Resume may take H
                return true;
            }

            // true = resumed normally; false = cancelled (token stopped).
            bool await_resume() const noexcept
            {
                Gate_->Cb_.reset();
                return !Tok_.stop_requested();
            }
        };

        Awaiter Wait(stdexec::inplace_stop_token Tok) noexcept { return Awaiter{ this, Tok }; }

        // Freeze at the next checkpoint.
        void Pause()
        {
            std::lock_guard Lock(Mtx_);
            Paused_.store(true, std::memory_order_release);
        }

        // Release a parked job (await_resume -> true).
        void Resume()
        {
            std::coroutine_handle<> H;
            {
                std::lock_guard Lock(Mtx_);
                Paused_.store(false, std::memory_order_release);
                if (Parked_) { H = std::exchange(Waiting_, {}); Parked_ = false; }
            }
            if (H) { H.resume(); }
        }

    private:
        // Token-stop wake: takes the handle only when Parked_, else await_suspend's post-arm
        // re-check continues the job inline.
        struct Wake {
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

        std::atomic_bool Paused_{ false };
        std::mutex Mtx_;
        std::coroutine_handle<> Waiting_{};
        bool Parked_ = false;
        std::optional<stdexec::inplace_stop_callback<Wake>> Cb_;
    };
}
