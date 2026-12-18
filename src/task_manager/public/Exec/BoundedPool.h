#pragma once

// =============================================================================
// BoundedPool<T> - a cancellation-aware async resource pool.
//
// The pool holds items (seeded by Push, or default-constructed by Reserve). A consumer co_awaits
// one; the RAII Guard returns it when the last Guard sharing it dies (ownership is via a shared
// control object, so a Guard copied into a worker coroutine is held for that worker's lifetime).
// The number of items currently in the pool IS the process-wide concurrency cap: at most that
// many holders run at a time, without a scheduler/actor and without caller-side locks.
//
// Capacity semantics: there is NO hard upper bound. `BoundedPool(N)`/Reserve(n) ADD n items;
// Push(item) ADDS one more. The "cap" equals the items you have seeded so far, not a fixed limit.
//
// Acquire(token) is cancel-aware: a coroutine parked waiting for a free item is woken by EITHER
// a Release (gets the item, guard is valid) OR the stop token firing (guard is empty; `if
// (!guard)` = cancelled, the job should co_return). Exactly one path wins.
//
// Priority when an item is free AND the token is already stop-requested: ACQUIRE WINS (a resource
// that is available is taken rather than wasted). Cancellation only takes effect when no item is
// free. So `stop_requested()==true` does NOT guarantee an empty guard here.
//
// Concurrency protocol:
//   - All state transitions (item hand-off, cancel claim, queue link/unlink) happen under
//     one mutex. A waiter's `St_` (Waiting/Got/Cancelled) is the single claim bit; the
//     mutex already serializes transitions, so no CAS is needed.
//   - The stop callback is NEVER armed or destroyed while the mutex is held. It is armed
//     after unlocking, and a `parked_` handshake keeps the loser from resuming a coroutine
//     that has not yet suspended (a claim during the arm window is honoured by await_suspend
//     returning false and continuing inline). The stale callback that stays armed after a
//     release-wins is a harmless no-op (it re-checks St_).
//   - A resumed waiter deletes its own stop callback (never under a lock) before continuing.
//
// Wake resumes the coroutine on the releasing / request_stop()-calling thread; the job
// re-establishes its context (co_await RT().EnsureMain()) before touching main-owned state.
//
// Single-module use (std::mutex/deque; owned by one module, like ResumeGate).
// Use BoundedPool<std::monostate> for a plain counting semaphore.
// =============================================================================

#include <stdexec/stop_token.hpp>

#include <coroutine>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace utilpp
{
    template <class T>
    class BoundedPool
    {
        enum class State : std::uint8_t { Waiting, Got, Cancelled };

        class Awaiter;

    public:
        class Guard
        {
            // The item is owned by a shared control object (Slot). Its destructor returns the
            // resource EXACTLY ONCE, when the last shared_ptr to it dies. A Guard copied by value
            // (e.g. captured into a worker coroutine) shares that Slot, so the slot stays held for
            // the worker's lifetime and is returned on worker completion - including for
            // BoundedPool<std::monostate> (a counting semaphore), where the item itself is empty.
            //
            // This replaces an earlier `use_count()==1` check, which was unsound: two copies
            // destroyed on different threads can both observe a non-final count and neither
            // returns, leaking the slot. shared_ptr's own atomic refcount guarantees the single,
            // last-owner destruction; no per-Guard guessing is involved.
            struct Slot
            {
                BoundedPool* Pool;
                T            Item;
                Slot(BoundedPool* P, T I) : Pool(P), Item(std::move(I)) {}
                ~Slot() { Pool->Return(std::move(Item)); }
            };
            std::shared_ptr<Slot> Slot_;

            Guard() = default;   // empty (cancelled) -> operator bool is false
            Guard(BoundedPool* P, T Item) : Slot_(std::make_shared<Slot>(P, std::move(Item))) {}
            friend class BoundedPool;

        public:
            explicit operator bool() const noexcept { return static_cast<bool>(Slot_); }
            T& operator*() noexcept { return Slot_->Item; }
            const T& operator*() const noexcept { return Slot_->Item; }
            T* operator->() noexcept { return &Slot_->Item; }
            const T* operator->() const noexcept { return &Slot_->Item; }
        };

        class Awaiter
        {
            BoundedPool* Pool_;
            stdexec::inplace_stop_token Tok_;
            std::coroutine_handle<> H_;
            T            Item_{};
            State        St_ = State::Waiting;
            bool         Parked_ = false;
            struct Canceller
            {
                Awaiter* A;
                void operator()() const noexcept { A->Pool_->OnStop(A); }
            };
            std::optional<stdexec::inplace_stop_callback<Canceller>> Cb_;

            friend class BoundedPool;

        public:
            Awaiter(BoundedPool* P, stdexec::inplace_stop_token Tok) noexcept : Pool_(P), Tok_(Tok) {}

            // Fast path: grab a free item without suspending.
            bool await_ready()
            {
                std::lock_guard Lock(Pool_->Mtx_);
                if (Pool_->TakeLocked(Item_)) { St_ = State::Got; return true; }
                return false;
            }

            bool await_suspend(std::coroutine_handle<> H)
            {
                H_ = H;
                {
                    std::lock_guard Lock(Pool_->Mtx_);
                    // Re-check for an item freed since await_ready, and a stop already requested.
                    if (Pool_->TakeLocked(Item_)) { St_ = State::Got; return false; }
                    if (Tok_.stop_requested())    { St_ = State::Cancelled; return false; }
                    Pool_->Waiters_.push_back(this);
                }

                // Arm the stop callback OUTSIDE the lock. If the token was stopped just after the
                // check above, this runs OnStop synchronously (which locks fine, we hold nothing);
                // OnStop defers the resume until it sees Parked_, so it does not resume-before-suspend.
                Cb_.emplace(Tok_, Canceller{ this });

                std::lock_guard Lock(Pool_->Mtx_);
                if (St_ != State::Waiting)
                {
                    // Claimed during the arm window (Got by Return, or Cancelled by OnStop).
                    // Neither resumed us (Parked_ was false), so we continue inline and never suspend.
                    if (St_ == State::Cancelled) { Pool_->RemoveWaiterLocked(this); }
                    return false;
                }
                Parked_ = true;   // from here a claimer is allowed to resume H_
                return true;
            }

            Guard await_resume()
            {
                if (Cb_)
                {
                    Cb_.reset();   // never under Mtx_; harmless no-op if OnStop already won or is a stale wake
                }
                if (St_ != State::Got)
                {
                    return Guard{};   // cancelled -> caller checks operator bool
                }
                // make_shared<Slot> can throw (bad_alloc): return the item first, then propagate,
                // so a failed Guard construction never loses a pooled resource.
                try
                {
                    return Guard{ Pool_, std::move(Item_) };
                }
                catch (...)
                {
                    Pool_->Return(std::move(Item_));
                    throw;
                }
            }
        };

        BoundedPool() = default;
        explicit BoundedPool(std::size_t Capacity) { Reserve(Capacity); }
        BoundedPool(const BoundedPool&) = delete;
        BoundedPool& operator=(const BoundedPool&) = delete;

        // Add Capacity default-constructed items to the pool (NOT an upper-bound setting). Call at
        // init before any Acquire, or use Push to seed real (prepared) items.
        void Reserve(std::size_t Capacity)
        {
            std::lock_guard Lock(Mtx_);
            for (std::size_t i = 0; i < Capacity; ++i)
            {
                Free_.emplace_back();
            }
        }

        // Seed a real item (e.g. a prepared buffer), unlike Reserve which default-constructs.
        void Push(T Item)
        {
            std::lock_guard Lock(Mtx_);
            Free_.push_back(std::move(Item));
        }

        [[nodiscard]] Awaiter Acquire(stdexec::inplace_stop_token Tok) noexcept
        {
            return Awaiter{ this, Tok };
        }

        // Non-blocking acquire: returns an engaged Guard if an item is free, else nullopt.
        // Gives synchronous back-pressure (only start new work when a slot is actually free),
        // so callers never over-subscribe the pool.
        [[nodiscard]] std::optional<Guard> TryAcquire()
        {
            std::lock_guard Lock(Mtx_);
            T item{};
            if (!TakeLocked(item)) { return std::nullopt; }
            // If Slot construction throws (bad_alloc) or the item move-into-Slot throws, return
            // the resource to the pool before propagating. Owns_ is cleared after a successful
            // move so a throwing T move cannot double-return.
            bool Owns_ = true;
            try
            {
                auto g = Guard{ this, std::move(item) };
                Owns_ = false;
                return g;
            }
            catch (...)
            {
                if (Owns_) { Free_.push_back(std::move(item)); }
                throw;
            }
        }

    private:
        // caller holds Mtx_.
        bool TakeLocked(T& Out)
        {
            if (!Free_.empty())
            {
                Out = std::move(Free_.front());
                Free_.pop_front();
                return true;
            }
            return false;
        }

        // caller holds Mtx_.
        void RemoveWaiterLocked(Awaiter* A)
        {
            for (auto it = Waiters_.begin(); it != Waiters_.end(); ++it)
            {
                if (*it == A) { Waiters_.erase(it); return; }
            }
        }

        // A waiter released its Guard: hand the item to the oldest still-waiting consumer, or
        // return it to the free list. The mutex serialises this against OnStop, so a single
        // Waiting check is enough to claim the waiter.
        //
        // Invoked from ~Slot, so it MUST NOT let an exception escape (~Slot is implicitly
        // noexcept -> escaping = std::terminate). Throwing operations are contained:
        //   - hand-off (Item -> waiter) has a strong guarantee: on a throw (only possible if T's
        //     move-assign throws; for nothrow-move T this never happens) the waiter is claimed
        //     Cancelled and the item falls through to the free-list path.
        //   - free-list reinsert falls back to DISCARDING the item on a throw (e.g. deque block
        //     allocation under OOM). A lost capacity slot is strictly better than terminate.
        // Design contract: use a nothrow-move T to avoid ever discarding on the release path.
        void Return(T Item) noexcept
        {
            std::coroutine_handle<> Resume{};
            bool Handed = false;
            {
                std::lock_guard Lock(Mtx_);
                while (!Waiters_.empty())
                {
                    Awaiter* A = Waiters_.front();
                    Waiters_.pop_front();
                    if (A->St_ != State::Waiting) { continue; }   // already claimed (Cancelled)
                    try
                    {
                        A->Item_ = std::move(Item);
                    }
                    catch (...)
                    {
                        A->St_ = State::Cancelled;                // item stays valid -> free-list path
                        if (A->Parked_) { Resume = A->H_; }
                        break;
                    }
                    A->St_ = State::Got;
                    Handed = true;
                    if (A->Parked_) { Resume = A->H_; }           // else await_suspend returns false -> resumes itself
                    break;
                }
                if (!Handed)
                {
                    try { Free_.push_back(std::move(Item)); }
                    catch (...) { /* capacity lost under OOM; Item destroyed at scope end -> never terminate */ }
                }
            }
            if (Resume) { Resume.resume(); }
        }

        // Stop requested: claim a still-Waiting waiter as Cancelled. The mutex serialises this
        // against Return, so a single Waiting check decides the winner.
        //
        // NOTE: OnStop may resume the awaiting coroutine INSIDE the stop-callback's call stack
        // (request_stop -> Canceller -> OnStop -> Resume.resume -> await_resume -> Cb_.reset()).
        // Destroying a stop_callback from within its own callback invocation relies on the
        // same-thread re-entrant destruction semantics - validate this path explicitly at the
        // runtime test stage (see plan §4).
        void OnStop(Awaiter* A)
        {
            std::coroutine_handle<> Resume{};
            {
                std::lock_guard Lock(Mtx_);
                if (A->St_ == State::Waiting)
                {
                    A->St_ = State::Cancelled;
                    RemoveWaiterLocked(A);
                    if (A->Parked_) { Resume = A->H_; }           // else await_suspend returns false -> resumes itself
                }
                // else: Got (holds an item, returned via its Guard) or already Cancelled -> nothing.
            }
            if (Resume) { Resume.resume(); }
        }

        std::mutex Mtx_;
        std::deque<T> Free_;
        std::deque<Awaiter*> Waiters_;
    };
}
