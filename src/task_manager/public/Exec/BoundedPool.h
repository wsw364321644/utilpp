#pragma once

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
    // Counting semaphore as senders. Acquire(tok)/TryAcquire return RAII Guards;
    // a Guard's destruction releases one permit and wakes the next FIFO waiter.
    // Acquire is cancel-aware: token stop while queued completes set_stopped and
    // returns an empty guard. No capacity change after construction.
    class BoundedPool
    {
        enum class State : std::uint8_t { Waiting, Got, Cancelled };

        class Awaiter;

    public:
        class Guard
        {

            struct Slot
            {
                BoundedPool* Pool;
                T            Item;
                Slot(BoundedPool* P, T I) : Pool(P), Item(std::move(I)) {}
                ~Slot() { Pool->Return(std::move(Item)); }
            };
            std::shared_ptr<Slot> Slot_;

            Guard() = default;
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

                    if (Pool_->TakeLocked(Item_)) { St_ = State::Got; return false; }
                    if (Tok_.stop_requested())    { St_ = State::Cancelled; return false; }
                    Pool_->Waiters_.push_back(this);
                }

                Cb_.emplace(Tok_, Canceller{ this });

                std::lock_guard Lock(Pool_->Mtx_);
                if (St_ != State::Waiting)
                {

                    if (St_ == State::Cancelled) { Pool_->RemoveWaiterLocked(this); }
                    return false;
                }
                Parked_ = true;
                return true;
            }

            Guard await_resume()
            {
                if (Cb_)
                {
                    Cb_.reset();
                }
                if (St_ != State::Got)
                {
                    return Guard{};
                }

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

        void Reserve(std::size_t Capacity)
        {
            std::lock_guard Lock(Mtx_);
            for (std::size_t i = 0; i < Capacity; ++i)
            {
                Free_.emplace_back();
            }
        }

        void Push(T Item)
        {
            std::lock_guard Lock(Mtx_);
            Free_.push_back(std::move(Item));
        }

        [[nodiscard]] Awaiter Acquire(stdexec::inplace_stop_token Tok) noexcept
        {
            return Awaiter{ this, Tok };
        }

        [[nodiscard]] std::optional<Guard> TryAcquire()
        {
            std::lock_guard Lock(Mtx_);
            T item{};
            if (!TakeLocked(item)) { return std::nullopt; }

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

        void RemoveWaiterLocked(Awaiter* A)
        {
            for (auto it = Waiters_.begin(); it != Waiters_.end(); ++it)
            {
                if (*it == A) { Waiters_.erase(it); return; }
            }
        }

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
                    if (A->St_ != State::Waiting) { continue; }
                    try
                    {
                        A->Item_ = std::move(Item);
                    }
                    catch (...)
                    {
                        A->St_ = State::Cancelled;
                        if (A->Parked_) { Resume = A->H_; }
                        break;
                    }
                    A->St_ = State::Got;
                    Handed = true;
                    if (A->Parked_) { Resume = A->H_; }
                    break;
                }
                if (!Handed)
                {
                    try { Free_.push_back(std::move(Item)); }
                    catch (...) {  }
                }
            }
            if (Resume) { Resume.resume(); }
        }

        void OnStop(Awaiter* A)
        {
            std::coroutine_handle<> Resume{};
            {
                std::lock_guard Lock(Mtx_);
                if (A->St_ == State::Waiting)
                {
                    A->St_ = State::Cancelled;
                    RemoveWaiterLocked(A);
                    if (A->Parked_) { Resume = A->H_; }
                }

            }
            if (Resume) { Resume.resume(); }
        }

        std::mutex Mtx_;
        std::deque<T> Free_;
        std::deque<Awaiter*> Waiters_;
    };
}
