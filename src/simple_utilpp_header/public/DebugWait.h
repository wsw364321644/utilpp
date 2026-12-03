#pragma once

/**
 *  @file DebugWait.h
 *  @date December 3, 2026
 *
 *  @brief Utilities that pause a process until a debugger attaches.
 *
 *  Two entry points with distinct responsibilities:
 *
 *  - utilpp::WaitForDebugger() - a deterministic, unconditional wait. Use it
 *    when a debugger is required and the process must not run without one.
 *  - utilpp::WaitForDebuggerPrompt() - an interactive wait. The user decides
 *    whether to keep waiting or continue without a debugger. Use it for
 *    launch-by-hand debugging sessions where attaching is optional.
 *
 *  Neither function opens a debugger: attaching is done externally (Visual
 *  Studio, WinDbg, lldb, gdb). Attach, then execution resumes automatically.
 *
 *  Do not call __debugbreak() / DebugBreak() for this purpose: the runtime's
 *  silent-crash guard (utilpp::Runtime::EnableSilentCrashes) installs a
 *  vectored exception handler that swallows breakpoints and terminates the
 *  process before a debugger can take over.
 */

#include <simple_os_defs.h> // keeps windows.h min/max macros out; see DEVELOPMENT_GUIDELINES 6.1
#include <chrono>
#include <cstdio>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#include <unistd.h>
#else // Linux / BSD
#include <fstream>
#include <string>
#endif

namespace utilpp {

    /**
     *  @brief Returns true when a debugger is attached to the current process.
     *
     *  Windows reads the PEB flag via IsDebuggerPresent; macOS checks the
     *  P_TRACED flag of the current process through sysctl; Linux parses the
     *  TracerPid field of /proc/self/status.
     */
    inline bool DebuggerAttached()
    {
#if defined(_WIN32)
        return IsDebuggerPresent() != FALSE;
#elif defined(__APPLE__)
        int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid() };
        struct kinfo_proc info {};
        size_t size = sizeof(info);
        sysctl(mib, 4, &info, &size, nullptr, 0);
        return (info.kp_proc.p_flag & P_TRACED) != 0;
#else // Linux / BSD
        std::ifstream status("/proc/self/status");
        std::string line;
        while (std::getline(status, line)) {
            if (line.rfind("TracerPid:", 0) == 0) {
                auto pos = line.find_last_of(':');
                if (pos != std::string::npos && std::stoi(line.substr(pos + 1)) != 0) {
                    return true;
                }
            }
        }
        return false;
#endif
    }

    /**
     *  @brief Blocks the calling thread until a debugger attaches.
     *
     *  Polls at 100 ms intervals and returns as soon as a debugger is present.
     *  There is no way to skip the wait - a caller that wants an escape hatch
     *  must use WaitForDebuggerPrompt() instead.
     *
     *  When this wait runs in a GUI process, the process window appears
     *  unresponsive until the debugger attaches - that is expected and is the
     *  point.
     */
    inline void WaitForDebugger()
    {
        while (!DebuggerAttached()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    /**
     *  @brief Result of the interactive wait.
     */
    enum class DebugWaitResult
    {
        Attached,  ///< A debugger attached; break into it where needed.
        Continue,  ///< The user chose to run without a debugger.
    };

#if defined(_WIN32)

    /**
     *  @brief Interactive wait: prompt the user until a debugger attaches or
     *         the user chooses to continue.
     *
     *  Windows implementation. Uses MessageBoxW, which runs its own message
     *  loop and is safe to call before WinMain, before any GUI framework
     *  initialization, and in a process without a message pump - this is the
     *  documented behaviour of the MessageBox family, so the prompt works at
     *  the very start of main(), before spdlog or any other subsystem exists.
     *
     *  The dialog is modal: while it is up, a debugger can still attach, and
     *  the next DebuggerAttached() check releases the process without further
     *  user interaction. Retry simply re-shows the dialog; there is no
     *  blocking inner wait.
     */
    inline DebugWaitResult WaitForDebuggerPrompt()
    {
        for (;; ) {
            if (DebuggerAttached()) {
                return DebugWaitResult::Attached;
            }

            const int choice = MessageBoxW(nullptr,
                L"No debugger is attached.\n\n"
                L"Retry - keep waiting (the process resumes automatically once a debugger attaches).\n"
                L"Cancel - continue execution without a debugger.",
                L"Waiting for Debugger",
                MB_RETRYCANCEL | MB_ICONINFORMATION | MB_SETFOREGROUND);

            if (choice == IDCANCEL) {
                return DebugWaitResult::Continue;
            }
            // IDRETRY: loop back and re-check. The dialog comes back up after
            // the 100 ms-level polling window unless the debugger attached
            // while it was open.
        }
    }

#else // macOS / Linux / any console-capable platform

    /**
     *  @brief Interactive wait, console fallback for non-Windows platforms and
     *         console programs.
     *
     *  Prints instructions on stderr and waits on stdin: Enter (or any line
     *  other than 'c') re-checks for a debugger; a line starting with 'c'
     *  continues without one. Attaching while the prompt is open is detected
     *  on the next check, exactly like the Windows dialog loop.
     */
    inline DebugWaitResult WaitForDebuggerPrompt()
    {
        for (;; ) {
            if (DebuggerAttached()) {
                return DebugWaitResult::Attached;
            }

            std::fputs("No debugger attached. [Enter] re-check, type 'c' [Enter] to continue: ", stderr);
            std::fflush(stderr);

            const int first = std::getchar();
            // Drain the rest of the line so the next getchar() starts fresh.
            while (first != EOF && first != '\n') {
                if (std::getchar() == '\n') {
                    break;
                }
            }

            if (first == 'c' || first == 'C') {
                return DebugWaitResult::Continue;
            }
            // Anything else (including plain Enter and EOF-with-no-choice)
            // loops back and re-checks for a debugger.
        }
    }

#endif

} // namespace utilpp
