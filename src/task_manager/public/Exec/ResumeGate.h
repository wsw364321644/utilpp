#pragma once

// =============================================================================
// ResumeGate - a job's cooperative pause/resume gate that ALSO owns the job's
// terminal-cancel stop source. One object = two orthogonal concerns:
//   - reversible pause: Pause()/Resume()/co_await Wait() (a stop token cannot be un-stopped,
//     so pause/resume needs its own flag);
//   - terminal cancel: the internal inplace_stop_source. Cancel() is just request_stop() plus
//     a direct wake of a parked coroutine.
// There is therefore NO separate StopSource to carry around: awaited senders and BoundedPool use
// gate.get_stop_token(); cancelling a job is one call - gate.Cancel().
//
// Cancel is terminal and irreversible: once Cancel()/request_stop() has fired, Pause() is ignored
// and await_resume() stays false. (Resume() is only meaningful for a reversible Pause().)
//
// A job parks with `if (!co_await gate.Wait()) { /* cancelled */ }`. One gate carries ONE waiter
// (one job coroutine). Semantics / limits:
//   - Cooperative & linearized: Pause()/Cancel() only affect checkpoints not yet passed; a Wait()
//     that already observed "ready" runs through. Guarantees "stopped now" need an explicit ack.
//   - resume() runs the coroutine on the CALLING thread; the job re-establishes context after a
//     wait (e.g. co_await RT().EnsureMain()).
//   - Lifetime: the gate MUST outlive the parked coroutine and any in-flight resume(); never
//     destroy a frame while its handle is still in Waiting_.
//   - Single waiter: a second concurrent Wait() would overwrite the handle (asserted).
//
// Concurrency: Paused_/CancelRequested_/Waiting_/Parked_ transitions are under one mutex; the
// stop callback is armed OUTSIDE the lock (stdexec fires it inline if already stopped -> that
// would re-lock -> deadlock), and a Parked_ handshake keeps the loser from resuming a coroutine
// that has not yet suspended. Cancel()/Shutdown() can therefore wake a parked job whether or not
// it reached the arm step.
// =============================================================================

#include <atomic>
#include <cassert>
#include <coroutine>
#include <mutex>
#include <optional>
#include <utility>

#include <stdexec/stop_token.hpp>

namespace utilpp
{
    class ResumeGate
    {
        ResumeGate* Gate_;

    public:
        class Awaiter
        {
            ResumeGate* Gate_;

        public:
            explicit Awaiter(ResumeGate* G) noexcept : Gate_(G) {}

            // Fast path (mutex-free): neither paused nor cancelled -> don't suspend.
            bool await_ready() const noexcept
            {
                return !Gate_->Paused_.load(std::memory_order_acquire) &&
                       !Gate_->CancelRequested_.load(std::memory_order_acquire);
            }

            bool await_suspend(std::coroutine_handle<> H)
            {
                {
                    std::lock_guard Lock(Gate_->Mtx_);
                    if (Gate_->CancelRequested_ || !Gate_->Paused_) {
                        return false;                        // cancelled or resumed: continue inline
                    }
                    assert(!Gate_->Waiting_ && "ResumeGate is one-waiter-per-job");
                    Gate_->Waiting_ = H;
                    Gate_->Parked_ = false;
                }

                // Arm the stop callback OUTSIDE the lock. If the token is already stopped this runs
                // CancelWake inline (which defers the resume until Parked_, so it won't touch H yet).
                Gate_->Cb_.emplace(Gate_->Stop_.get_token(), CancelWake{ Gate_ });

                std::lock_guard Lock(Gate_->Mtx_);
                if (Gate_->CancelRequested_ || !Gate_->Paused_) {
                    // Cancel OR Resume fired during the arm window. CancelWake/Resume saw
                    // Parked_==false and did not take the handle, so nothing else will wake us:
                    // bail (return false) and clear the parked slot so we continue inline.
                    Gate_->Waiting_ = {};
                    return false;
                }
                Gate_->Parked_ = true;                        // from here CancelWake/Resume may resume H
                return true;                                  // park until Resume()/Cancel()
            }

            bool await_resume() const noexcept
            {
                // Disarm unless the cancel already self-nulled it. NOTE: when the wake came from
                // CancelWake (raw request_stop()/shutdown) this runs within the callback stack and
                // relies on stdexec same-thread reentrant stop_callback destruction - validate on
                // device. The normal cancel path (Cancel() -> direct resume) is not in that stack.
                if (Gate_->Cb_) {
                    Gate_->Cb_.reset();
                }
                return !Gate_->CancelRequested_.load(std::memory_order_acquire);
            }
        };

        Awaiter Wait() noexcept { return Awaiter{ this }; }

        // The job's terminal-cancel token: hand it to awaited senders (write_env get_stop_token)
        // and BoundedPool::Acquire so in-flight operations are interrupted by Cancel()/Shutdown.
        [[nodiscard]] auto get_stop_token() const noexcept { return Stop_.get_token(); }

        // Freeze the job at its next checkpoint. Does NOT touch a currently-parked waiter (a parked
        // coroutine stays parked on its own); ignored once cancelled.
        void Pause()
        {
            std::lock_guard Lock(Mtx_);
            if (!CancelRequested_) { Paused_.store(true, std::memory_order_release); }
        }

        // Release a parked job and let it continue (await_resume -> true). No-op once cancelled.
        void Resume()
        {
            std::coroutine_handle<> H;
            {
                std::lock_guard Lock(Mtx_);
                if (CancelRequested_) { return; }
                Paused_.store(false, std::memory_order_release);
                if (Parked_) { H = std::exchange(Waiting_, {}); Parked_ = false; }
            }
            if (H) { H.resume(); }   // never resume while holding Mtx_
        }

        // Terminal cancel: wake a parked job and interrupt in-flight awaits. One call replaces the
        // old (ResumeGate.Cancel + separate StopSource.request_stop) pair.
        void Cancel()
        {
            std::coroutine_handle<> H;
            {
                std::lock_guard Lock(Mtx_);
                CancelRequested_.store(true, std::memory_order_release);
                Paused_.store(false, std::memory_order_release);
                if (Parked_) { H = std::exchange(Waiting_, {}); Parked_ = false; }
            }
            if (H) { H.resume(); }          // wake a parked job directly (normal cancel path)
            Stop_.request_stop();           // interrupt in-flight stdexec awaits (outside the lock)
        }

    private:
        struct CancelWake {
            ResumeGate* G;
            void operator()() const noexcept {
                std::coroutine_handle<> H;
                {
                    std::lock_guard Lock(G->Mtx_);
                    if (G->Parked_) { H = std::exchange(G->Waiting_, {}); G->Parked_ = false; }
                    // else not yet parked: await_suspend's re-check will see CancelRequested_ and
                    // continue inline, so we must not resume here.
                }
                if (H) { H.resume(); }
            }
        };

        stdexec::inplace_stop_source Stop_;
        std::atomic_bool Paused_{ false };            // for the mutex-free await_ready fast path
        std::atomic_bool CancelRequested_{ false };   // terminal cancel flag
        std::mutex Mtx_;
        std::coroutine_handle<> Waiting_{};           // guarded by Mtx_ (plain handle)
        bool Parked_ = false;                          // guarded by Mtx_
        std::optional<stdexec::inplace_stop_callback<CancelWake>> Cb_;  // armed only while parked
    };
}
