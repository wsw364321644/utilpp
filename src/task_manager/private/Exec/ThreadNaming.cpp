#include "ThreadNaming.h"

#include <Exec/Diag.h>
#include <Exec/Runtime.h>

#include <atomic>

#if defined(_WIN32)
#  include <windows.h>
#endif

namespace utilpp::detail
{
    namespace
    {
        // Each thread is named once.
        thread_local bool t_Named = false;

#if defined(_WIN32)
        using SetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);

        // Load once. nullptr means unsupported (pre Win10 1607).
        SetThreadDescriptionFn ResolveSetThreadDescription() noexcept
        {
            static SetThreadDescriptionFn Fn = []() noexcept -> SetThreadDescriptionFn {
                HMODULE Kernel32 = GetModuleHandleW(L"kernel32.dll");
                if (Kernel32 == nullptr)
                {
                    return nullptr;
                }
                return reinterpret_cast<SetThreadDescriptionFn>(
                    GetProcAddress(Kernel32, "SetThreadDescription"));
            }();
            return Fn;
        }

        std::wstring ToWide(std::string_view S)
        {
            if (S.empty())
            {
                return {};
            }
            const int Len = MultiByteToWideChar(CP_UTF8, 0, S.data(),
                                                static_cast<int>(S.size()), nullptr, 0);
            if (Len <= 0)
            {
                return {};
            }
            std::wstring Result(static_cast<std::size_t>(Len), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, S.data(), static_cast<int>(S.size()),
                                Result.data(), Len);
            return Result;
        }
#endif
    }  // namespace

    void NameCurrentThreadOnce(const std::wstring& Prefix,
                               std::string_view PoolName,
                               std::uint32_t Index) noexcept
    {
        if (t_Named)
        {
            return;
        }
        t_Named = true;

        // Bind the Diag context name first so assertions and logs get a readable name.
        const std::string ContextName =
            std::string(PoolName.begin(), PoolName.end()) + "-" + std::to_string(Index);
        Runtime::Get().Diag().BindCurrentThread(ContextName);

#if defined(_WIN32)
        if (SetThreadDescriptionFn SetDesc = ResolveSetThreadDescription())
        {
            const std::wstring Wide = Prefix + ToWide(ContextName);
            // Failure is harmless; ignore the return value.
            (void)SetDesc(GetCurrentThread(), Wide.c_str());
        }
#endif
    }

    bool IsCurrentThreadNamed() noexcept
    {
        return t_Named;
    }

    void SetCurrentThreadPriority(int PriorityClass) noexcept
    {
#if defined(_WIN32)
        (void)SetThreadPriority(GetCurrentThread(), PriorityClass);
#else
        (void)PriorityClass;
#endif
    }

}  // namespace utilpp::detail
