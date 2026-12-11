// Crash reporting for the test host, via sentry-native (crashpad backend).
//
// This replaces the hand-written guard this harness used to carry. The reason for
// the switch is scope: the guard had to decide, inside a test, what happens to a
// fatal exception - and it did so by installing a vectored handler that printed a
// line and called TerminateProcess. That is a crash-reporting implementation, and
// a worse one than the out-of-process handler sentry brings (a corrupted heap can
// make the reporting thread itself unusable, which is exactly what an in-process
// handler cannot survive).
//
// Division of work now:
//   - sentry/crashpad owns the fatal path: the dump is written by a separate
//     process, so it is produced even when this process is unusable.
//   - this file owns only the CRT plumbing that keeps a Debug assertion from
//     turning into a modal box. It deliberately does NOT install a vectored
//     handler or an unhandled-exception filter: those would run ahead of
//     crashpad's handler and take the crash over.
#pragma once

#include <simple_os_defs.h> // windows.h with NOMINMAX; see DEVELOPMENT_GUIDELINES 6.1

#include <crtdbg.h>

#include <sentry.h>

#include <cstdio>
#include <cstdlib>

namespace crash_reporting
{
    // dbPath  : where sentry keeps its queue; a minidump for a captured crash
    //           lands in <dbPath>/reports/*.dmp.
    // handler : absolute path to crashpad_handler.exe (the prebuilt dependency).
    inline bool Install(const char* DbPath, const char* Handler)
    {
        // A CRT assertion must be readable in the captured output. This is the
        // only report path touched here; fatal exceptions belong to crashpad.
        _set_abort_behavior(0, _WRITE_ABORT_MSG);
        // Spelled out rather than looped: this header is included by targets that
        // do not pull in <initializer_list>.
        _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDOUT);
        _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDOUT);
        _CrtSetReportMode(_CRT_WARN, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(_CRT_WARN, _CRTDBG_FILE_STDOUT);

        // No "program has stopped working" box for anything that still reaches
        // the OS. crashpad normally gets there first.
        SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);

        sentry_options_t* Options = sentry_options_new();
        // Offline by default: the point is the local capture, not an upload. A DSN
        // in the environment switches the same build into reporting mode.
        const char* Dsn = std::getenv("SENTRY_DSN");
        sentry_options_set_dsn(Options, Dsn != nullptr ? Dsn : "https://key@localhost/1");
        sentry_options_set_database_path(Options, DbPath);
        sentry_options_set_release(Options, "exec-smoke@0.0.1");
        sentry_options_set_environment(Options, "test");
        sentry_options_set_debug(Options, std::getenv("SENTRY_DEBUG") != nullptr ? 1 : 0);
        if (Handler != nullptr && Handler[0] != '\0')
        {
            sentry_options_set_handler_path(Options, Handler);
        }
        return sentry_init(Options) == 0;
    }

    // Flushes the queue; a crash that was captured is already on disk by then.
    inline void Shutdown()
    {
        sentry_close();
    }
}  // namespace crash_reporting
