#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace utilpp::detail
{
    // Thread introspection helpers, called from INSIDE the target thread (the name is
    // per-caller): first-call naming with prefix/pool/index, and priority class set.
    void NameCurrentThreadOnce(const std::wstring& Prefix,
                               std::string_view PoolName,
                               std::uint32_t Index) noexcept;

    [[nodiscard]] bool IsCurrentThreadNamed() noexcept;

    void SetCurrentThreadPriority(int PriorityClass) noexcept;

}
