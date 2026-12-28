#pragma once

#include <stdexec/execution.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <concepts>
#include <optional>
#include <type_traits>
#include <utility>

namespace utilpp
{
    // Merges N stdexec::inplace_stop_tokens into a single stop source.
    //
    // A stop request from any upstream token is synchronously forwarded to the merged
    // source through a stop callback; the merged source can also be stopped directly.
    // (Forwarding is synchronous but not instantaneous-atomic: an observer may briefly see
    //  an upstream stop_requested() while the merged token has not yet flipped.)
    //
    // If an upstream token is already stopped when its callback is registered, the callback
    // executes synchronously during construction.
    //
    // N is deduced from the constructor via the deduction guide:
    //   JoinStopSource{ aTok, bTok, cTok }  ->  JoinStopSource<3>
    //
    // IMPORTANT constraints:
    // - All upstream stop sources MUST outlive this JoinStopSource (it holds only their
    //   tokens; ~Cb deregisters from the upstream source, so a dead upstream = UB).
    // - Non-copyable / non-movable: callbacks refer to &Src_ and &Claimed_.
    // - Src_ is declared before Cbs_ so callbacks are destroyed first.
    // - Destruction of this object from inside Src_.request_stop() on the SAME thread is
    //   supported by stdexec::inplace_stop_source (see __sync_with_request_stop_). For the
    //   CONCURRENT cross-thread case the atomic gate in Wake guarantees only ONE thread ever
    //   enters Src_.request_stop(), so the destructor never blocks on another thread that is
    //   itself blocked on the source's internal lock.
    template <std::size_t N>
    class JoinStopSource
    {
        // Only the first upstream to fire forwards the stop; the rest return without
        // touching the source (prevents the concurrent-stop deadlock and keeps one driver).
        struct Wake
        {
            std::atomic_flag* Claimed;
            stdexec::inplace_stop_source* Src;
            void operator()() const noexcept
            {
                if (Claimed->test_and_set(std::memory_order_acq_rel))
                {
                    return;
                }
                Src->request_stop();
            }
        };
        using Cb = stdexec::inplace_stop_callback<Wake>;

        // Declaration order = reverse destruction order: Claimed_ and Src_ are still alive
        // while each Cb's own callback is being torn down.
        std::atomic_flag                 Claimed_{};
        stdexec::inplace_stop_source     Src_;
        std::array<std::optional<Cb>, N> Cbs_;

    public:
        static_assert(N >= 1, "JoinStopSource needs at least one token");

        template <class... Ts>
            requires (sizeof...(Ts) == N &&
                      (std::same_as<std::remove_cvref_t<Ts>, stdexec::inplace_stop_token> && ...))
        explicit JoinStopSource(Ts&&... toks)
        {
            std::size_t i = 0;
            ((Cbs_[i++].emplace(std::forward<Ts>(toks), Wake{ &Claimed_, &Src_ })), ...);
        }

        JoinStopSource(const JoinStopSource&) = delete;
        JoinStopSource& operator=(const JoinStopSource&) = delete;
        JoinStopSource(JoinStopSource&&) = delete;
        JoinStopSource& operator=(JoinStopSource&&) = delete;

        [[nodiscard]] stdexec::inplace_stop_token get_token() const noexcept
        {
            return Src_.get_token();
        }

        [[nodiscard]] bool stop_requested() const noexcept
        {
            return Src_.stop_requested();
        }

        [[nodiscard]] bool request_stop() noexcept
        {
            return Src_.request_stop();
        }
    };

    template <class... Ts>
    JoinStopSource(Ts&&...) -> JoinStopSource<sizeof...(Ts)>;
}
