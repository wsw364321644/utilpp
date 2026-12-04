#pragma once

// =============================================================================
// ThreadNaming - Windows OS-thread naming.
//
// exec::static_thread_pool uses raw std::thread with no handle and no start hook,
// so threads cannot be named at creation. Approach: lazy naming via a sentinel
// task; thread_local ensures each thread is named once. Useful in ETW / Task
// Manager / WinDbg / crash dumps (e.g. utilppIO-0, utilppCPU-3).
// =============================================================================

#include <cstdint>
#include <string>
#include <string_view>

namespace utilpp::detail
{
    // Name the current thread. Only the first call per thread takes effect.
    //
    // SetThreadDescription needs Win10 1607+; loaded dynamically and skipped
    // silently if unavailable. Name is like "utilppIO-2"; PoolName feeds the Diag
    // thread-context binding.
    void NameCurrentThreadOnce(const std::wstring& Prefix,
                               std::string_view PoolName,
                               std::uint32_t Index) noexcept;

    // Whether the current thread was already named.
    [[nodiscard]] bool IsCurrentThreadNamed() noexcept;

    // Set current thread priority (Windows: SetThreadPriority; e.g. THREAD_PRIORITY_*).
    void SetCurrentThreadPriority(int PriorityClass) noexcept;

}  // namespace utilpp::detail
