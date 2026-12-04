
#pragma once

#include <stdexec/execution.hpp>
#include <stdexec/stop_token.hpp>

#include <atomic>
#include <concepts>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>

namespace utilpp
{
    using CancelFunction = std::function<void()>;

    namespace detail
    {
        // set_value signature: void carries no argument.
        template<class T>
        struct CallbackValueSignature
        {
            using type = stdexec::set_value_t(T);
        };

        template<>
        struct CallbackValueSignature<void>
        {
            using type = stdexec::set_value_t();
        };

        // Sender completion signatures.
        template<class T, class E>
        struct CallbackSignatures
        {
            using Value = typename CallbackValueSignature<T>::type;

            using type = stdexec::completion_signatures<
                Value,
                stdexec::set_error_t(E),
                stdexec::set_error_t(std::exception_ptr),
                stdexec::set_stopped_t()
            >;
        };

        // When E is already exception_ptr, avoid declaring the error signature twice.
        template<class T>
        struct CallbackSignatures<T, std::exception_ptr>
        {
            using Value = typename CallbackValueSignature<T>::type;

            using type = stdexec::completion_signatures<
                Value,
                stdexec::set_error_t(std::exception_ptr),
                stdexec::set_stopped_t()
            >;
        };
    }

    // =========================================================================
    // CallbackSender<T, E, Initiate>
    //
    // T        : success value type, may be void
    // E        : business error type of the legacy API
    // Initiate : callable that starts the legacy async API
    //
    // Initiate form: CancelFunction(Completion) or void(Completion).
    // Completion is copyable and safe to store; a late call after the receiver is
    // gone is a no-op (weak_ptr). Exactly one completion path wins (CAS).
    // =========================================================================

    template<class T, class E, class Initiate>
    class CallbackSender
    {
    public:
        using sender_concept = stdexec::sender_tag;

        using completion_signatures =
            typename detail::CallbackSignatures<T, E>::type;

        explicit CallbackSender(Initiate Init)
            : Initiate_(std::move(Init))
        {
            static_assert(std::is_void_v<T> ||
                          std::is_nothrow_move_constructible_v<T>,
                "CallbackSender result T must be nothrow move constructible");

            static_assert(std::is_nothrow_move_constructible_v<E>,
                "CallbackSender error E must be nothrow move constructible");
        }

        template<class Rcvr>
        class Operation
        {
            struct State;

        public:
            // Handed to the legacy API; invoke it on completion. Holds weak_ptr so a
            // late callback does not extend (or dangle on) the receiver.
            class Completion
            {
                friend class Operation;

                std::weak_ptr<State> State_;

                explicit Completion(const std::shared_ptr<State>& S) noexcept
                    : State_(S)
                {}

            public:
                Completion() = default;

                // Success with value (T not void).
                void set_value(T Value) const noexcept
                    requires (!std::is_void_v<T>)
                {
                    if (auto S = State_.lock())
                    {
                        S->CompleteValue(std::move(Value));
                    }
                }

                // Success without value (T is void).
                void set_value() const noexcept
                    requires std::is_void_v<T>
                {
                    if (auto S = State_.lock())
                    {
                        S->CompleteValue();
                    }
                }

                // Business error.
                void set_error(E Error) const noexcept
                {
                    if (auto S = State_.lock())
                    {
                        S->CompleteError(std::move(Error));
                    }
                }

                // Translate a legacy internal exception into exception_ptr.
                void set_exception(std::exception_ptr Error) const noexcept
                {
                    if (auto S = State_.lock())
                    {
                        S->CompleteException(std::move(Error));
                    }
                }

                // Finish as stopped.
                void set_stopped() const noexcept
                {
                    if (auto S = State_.lock())
                    {
                        S->CompleteStopped();
                    }
                }
            };

        private:
            struct State
            {
                explicit State(Rcvr R)
                    : Receiver_(std::move(R))
                {}

                // All completion paths race here; only one completes the receiver.
                bool TryComplete() noexcept
                {
                    bool Expected = false;

                    return Completed_.compare_exchange_strong(
                        Expected,
                        true,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire);
                }

                void CompleteValue(T Value) noexcept
                    requires (!std::is_void_v<T>)
                {
                    if (TryComplete())
                    {
                        stdexec::set_value(
                            std::move(Receiver_),
                            std::move(Value));
                    }
                }

                void CompleteValue() noexcept
                    requires std::is_void_v<T>
                {
                    if (TryComplete())
                    {
                        stdexec::set_value(std::move(Receiver_));
                    }
                }

                void CompleteError(E Error) noexcept
                {
                    if (TryComplete())
                    {
                        stdexec::set_error(
                            std::move(Receiver_),
                            std::move(Error));
                    }
                }

                void CompleteException(std::exception_ptr Error) noexcept
                {
                    if (TryComplete())
                    {
                        stdexec::set_error(
                            std::move(Receiver_),
                            std::move(Error));
                    }
                }

                void CompleteStopped() noexcept
                {
                    if (TryComplete())
                    {
                        stdexec::set_stopped(std::move(Receiver_));
                    }
                }

                // Stop requested: cancel the legacy API first, then complete stopped.
                // If cancellation synchronously completes, TryComplete decides the winner.
                void RequestStop() noexcept
                {
                    CancelFunction Cancel;

                    {
                        std::lock_guard Lock(CancelMutex_);

                        StopRequested_ = true;

                        if (Completed_.load(std::memory_order_acquire))
                        {
                            return;
                        }

                        Cancel = std::move(Cancel_);
                    }

                    if (Cancel)
                    {
                        try
                        {
                            Cancel();
                        }
                        catch (...)
                        {
                            CompleteException(std::current_exception());
                            return;
                        }
                    }

                    CompleteStopped();
                }

                // Store the cancel function returned by Initiate. If a stop was already
                // requested before Initiate returned, run the new cancel immediately.
                void SetCancel(CancelFunction Cancel) noexcept
                {
                    bool CancelNow = false;

                    {
                        std::lock_guard Lock(CancelMutex_);

                        if (StopRequested_)
                        {
                            CancelNow = true;
                        }
                        else if (!Completed_.load(std::memory_order_acquire))
                        {
                            Cancel_ = std::move(Cancel);
                        }
                    }

                    if (CancelNow && Cancel)
                    {
                        try
                        {
                            Cancel();
                        }
                        catch (...)
                        {
                            CompleteException(std::current_exception());
                        }
                    }
                }

                Rcvr Receiver_;

                std::atomic_bool Completed_{ false };

                std::mutex CancelMutex_;
                CancelFunction Cancel_;
                bool StopRequested_{ false };
            };

            struct StopFunction
            {
                std::weak_ptr<State> State_;

                void operator()() const noexcept
                {
                    if (auto S = State_.lock())
                    {
                        S->RequestStop();
                    }
                }
            };

            using StopToken = decltype(
                stdexec::get_stop_token(
                    stdexec::get_env(std::declval<const Rcvr&>())));

            using StopCallback =
                stdexec::stop_callback_for_t<StopToken, StopFunction>;

        public:
            Operation(Rcvr R, Initiate Init)
                : State_(std::make_shared<State>(std::move(R)))
                , Initiate_(std::move(Init))
            {}

            Operation(const Operation&) = delete;
            Operation& operator=(const Operation&) = delete;
            Operation(Operation&&) = delete;
            Operation& operator=(Operation&&) = delete;

            void start() noexcept
            {
                auto KeepAlive = State_;

                // Register on the receiver's stop token; may fire immediately if stopped.
                auto Token = stdexec::get_stop_token(
                    stdexec::get_env(KeepAlive->Receiver_));

                StopCallback_.emplace(
                    Token,
                    StopFunction{ KeepAlive });

                if (KeepAlive->Completed_.load(std::memory_order_acquire))
                {
                    return;
                }

                try
                {
                    Completion Callback{ KeepAlive };

                    using Result = std::invoke_result_t<
                        Initiate&, Completion>;

                    if constexpr (std::is_void_v<Result>)
                    {
                        std::invoke(Initiate_, std::move(Callback));
                    }
                    else
                    {
                        static_assert(
                            std::convertible_to<Result, CancelFunction>,
                            "Initiate must return void or CancelFunction");

                        auto Cancel = std::invoke(
                            Initiate_,
                            std::move(Callback));

                        KeepAlive->SetCancel(std::move(Cancel));
                    }
                }
                catch (...)
                {
                    KeepAlive->CompleteException(std::current_exception());
                }
            }

        private:
            std::shared_ptr<State> State_;
            Initiate Initiate_;

            std::optional<StopCallback> StopCallback_;
        };

        template<class Rcvr>
        [[nodiscard]]
        auto connect(Rcvr R) &&
            -> Operation<std::decay_t<Rcvr>>
        {
            return Operation<std::decay_t<Rcvr>>{
                std::move(R),
                std::move(Initiate_)
            };
        }

    private:
        Initiate Initiate_;
    };

    // =========================================================================
    // Factory
    // =========================================================================

    template<class T, class E, class Initiate>
    [[nodiscard]]
    auto MakeCallbackSender(Initiate&& Init)
    {
        using Fn = std::decay_t<Initiate>;

        return CallbackSender<T, E, Fn>{
            std::forward<Initiate>(Init)
        };
    }

} // namespace utilpp
