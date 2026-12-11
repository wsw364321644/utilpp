# utilpp — Project Guide

> **What this is:** a collection of general-purpose C++ utility libraries (paths, files, logging,
> crypto, IPC, networking, process/thread management, task scheduling, …), packaged as a single CMake
> project that exports one namespace of targets: `UTILPP::*`.
>
> utilpp depends on exactly one project: **OCmakeUtil**, the CMake helper library it uses to fetch and
> build its own third-party dependencies. It depends on nothing else in this family. This document is an
> orientation guide for a new agent (or engineer) working on utilpp itself.
>
> **Revision described:** the utilpp source tree — upstream base
> `a00243d14cf8eb9c91adf8cad92832db94ddaf08` (the snapshot `FetchContent` materialises at
> `<build-dir>/_deps/utilpp-src`) plus the `Exec` module in §7.2.

---

## 1. Identity & provenance

| Fact | Value |
|---|---|
| Repository | `https://github.com/wsw364321644/utilpp.git` |
| Consumed as | `FetchContent` into `<build-dir>/_deps/utilpp-src` |
| CMake project | `project(UTILPP VERSION 0.0.1)` |
| Minimum CMake | 4.4 |
| Languages | C, CXX, ASM (`enable_language(C CXX ASM)`); MSVC uses `ml64.exe` for MASM |
| Debug postfix | `d` (`CMAKE_DEBUG_POSTFIX d`) → `simple_utilppd.dll`, `simple_loggerd.dll` |
| Target namespace | `UTILPP::` for every exported target |
| Hard dependency | **OCmakeUtil** (fetched by utilpp itself, `GIT_TAG main`) |

### Directory layout

```
utilpp/
├── CMakeLists.txt          # Root: options, dependency imports, subdirectory list
├── src/                    # 18 subprojects, each its own CMake target(s)
└── external/               # prebuilt dependency cache (shared across consuming projects)
```

---

## 2. Build options

All defined in the root `CMakeLists.txt`:

| Option | Default | Effect |
|---|---|---|
| `UTILPP_STATIC_CRT` | `OFF` | Build against the static CRT (`/MT`). Sets `STATIC_CRT` for downstream `ImportProject` calls. |
| `UTILPP_GIT_SSH` | `OFF` | Clone dependencies over SSH instead of HTTPS. Sets `SSH`. |
| `UTILPP_ENABLE_IPC` | `OFF` | Build `src/ipc_util` (needs libuv) |
| `UTILPP_WITH_STATIC_LIBUV` | `OFF` | Use `libuv::uv_a` (static) in `ipc_util` |
| `UTILPP_ENABLE_NET` | `OFF` | Build `src/net_util` (needs CapnProto + CURL) |
| `UTILPP_WITH_STATIC_LIBCURL` | `OFF` | Use static libcurl |
| `UTILPP_ENABLE_STEAM` | `OFF` | Build `src/steam_util` (needs protobuf, absl, re2, …) |
| `UTILPP_ENABLE_WEBSOCKET` | `OFF` | Build `src/websocket_util` (needs libwebsockets) |
| `UTILPP_ENABLE_ZLIB` | `OFF` | Build `src/simple_hash` (needs zlib) |
| `UTILPP_ENABLE_CPUID` | `OFF` | Build CPUID support in `system_info_util` (needs cpuid) |
| `UTILPP_ENABLE_ARCHIVE` | `OFF` | Build `src/simple_archive` (needs libarchive) |
| `UTILPP_WITH_STATIC_LIBARCHIVE` | `ON` | Use static libarchive |
| `UTILPP_DISABLE_INSTALL` | `OFF` | Skip install/export rules |
| `UTILPP_GEN_CODE` | `OFF` | Run the CapnProto code generator for `net_util` — needed for the first configure only. See §9.7 |
| `UTILPP_BUILD_TESTS` | `OFF` | Build the `Exec` test carriers (`src/task_manager_tests`, imports sentry-native) |
| `UTILPP_EXEC_POOL` | `asio` | Pool backend of the `Exec` runtime: `asio` (`exec::asio::asio_thread_pool`, the default) or `static` (`exec::static_thread_pool`, kept for NUMA placement and `bwos_params`). Both are exercised by the carriers. See §7.2.3 |
| `UTILPP_TEST_EXPOSE_POOL` | `OFF` | Positive control only: adds `RT().IoRaw()` / `CpuRaw()` (the concrete pool scheduler) so `exec_smoke --race 7` can reproduce the checked-iterator fault. Keep off. See §7.2.3 |

`steam_msg` requires `UTILPP_ENABLE_STEAM AND UTILPP_ENABLE_WEBSOCKET AND UTILPP_ENABLE_NET` together.

---

## 3. Dependency graph

utilpp depends on **OCmakeUtil** and uses its `ImportProject` / `ImportTarget` / `ImportProgram` /
`ResourceDownload` helpers.

**Always imported:**

| Package | Tag | Used by |
|---|---|---|
| RapidJSON | `master` | `memory_pool`, `rpc_parser` |
| simdjson | `v4.2.4` | `memory_pool` |
| spdlog | `v1.17.0` | `simple_logger` |
| concurrentqueue | `master` | `simple_utilpp`, `task_manager` |
| magic_enum | `master` | — |
| Taskflow | `v4.0.0` | `task_manager` |
| ctre | `v3.10.0` | `simple_utilpp` |
| wildmatch | `main` | — |

**Conditionally imported:** `cpuid` (v0.8.0), `LibArchive` (v3.8.8), `libuv` (v1.52.1), `CapnProto`
(v1.3.0), `CURL` (curl-8_18_0), `libwebsockets` (v4.5.8), `ValveFileVDF`, `absl` (20260107.1), `Protobuf`
(v35.1), `re2` (2025-11-05), `steamdatapp` (main), `jwt-cpp` (v0.7.0), `SQLite3` (URL amalgamation),
`SOCI` (v4.1.4).

`task_manager` additionally depends on **stdexec** (P2300 reference implementation) and its companion
`exec` library, for the `Exec` runtime in §7.2.

At the end the root calls `ExportFromInstall(${PROJECT_NAME})`, so an installed utilpp can be consumed
with plain `find_package(UTILPP)`.

---

## 4. Target naming convention

Every subproject follows one pattern:

| Suffix | Library kind | Notes |
|---|---|---|
| *(none)* | `SHARED` | The default target. Exports symbols. |
| `_a` | `STATIC` | Static build of the same sources. |
| `_obj` | `OBJECT` | Object library; its objects are embedded into another target. |

Every target also gets the alias **`UTILPP::<target_name>`**.

### Export-macro convention

```cmake
# SHARED target
target_compile_definitions(${TARGET_NAME} PRIVATE -DSIMPLE_UTIL_API_EXPORTS)
# STATIC target
target_compile_definitions(${TARGET_NAME} PUBLIC  -DSIMPLE_UTIL_API_NODLL)
```

The corresponding header switches on those two macros to pick `__declspec(dllexport)` (building the DLL),
nothing (static build), or `__declspec(dllimport)` (consuming the DLL).
(`simple_export_ppdefs.h` in `simple_utilpp/public` is the pimpl-style variant of this pattern.)

---

## 5. The `simple_util` family — the four you must understand

These four subprojects form a layered stack. Getting the layering right is the single most important
thing to know about utilpp.

```
simple_util_header          (INTERFACE)  — 1 header: simple_os_defs.h
       ▲
simple_utilpp_header        (INTERFACE)  — 21 headers, depends on simple_util_header
       ▲
simple_util_include         (INTERFACE)  — the public headers of simple_util
       ▲
simple_util                 (SHARED / STATIC / OBJECT)  — the C implementation
       ▲
simple_utilpp               (SHARED / STATIC)  — the C++ implementation;
                                             the SHARED variant embeds $<TARGET_OBJECTS:simple_util_obj>
```

| Target | Kind | Contents |
|---|---|---|
| `UTILPP::simple_util_header` | INTERFACE | `simple_os_defs.h` only |
| `UTILPP::simple_utilpp_header` | INTERFACE | 21 headers (see §5.2) |
| `UTILPP::simple_util_include` | INTERFACE | `simple_util/public` headers |
| `UTILPP::simple_util` | SHARED | C implementation |
| `UTILPP::simple_util_a` | STATIC | same, static |
| `UTILPP::simple_util_obj` | OBJECT | same, for embedding |
| `UTILPP::simple_utilpp` | SHARED | C++ implementation + embedded `simple_util_obj` |
| `UTILPP::simple_utilpp_a` | STATIC | C++ implementation, static |

### 5.1 `simple_util` — the C layer

A **C** library (`LINKER_LANGUAGE C`, `C_STANDARD 23`). Public headers:

```
endian_helper.h  hex.h  os_info_helper.h  os_sock_helper.h
simple_export_defs.h  simple_math.h  simple_time.h  simple_uuid.h  simple_value_storage.h
```

`simple_util` is compiled with `target_compile_definitions(${TARGET_NAME} PUBLIC -DNOMINMAX)`, so
**anything linking it inherits `NOMINMAX`** — see §9.3 for what that means for consumers.

### 5.2 `simple_utilpp` — the C++ layer

21 public headers:

```
CharBuffer.h  FileBackedBuffer.h  FilesystemMonitor.h  PathBuf.h  RawFile.h
SimpleValueStorage.h  TimeRecorder.h  char_buffer_extension.h  dir_definition.h
dir_util.h  dir_util_ex.h  dump_helper.h  dynamic_load_library.h  event_util.h
ipc_error.h  module_util.h  mutex_util.h  simple_export_ppdefs.h
simple_os_info.h  simple_os_process.h  sm_util.h
```

Links: `PUBLIC UTILPP::simple_utilpp_header`, `PRIVATE ctre::ctre`,
`PUBLIC concurrentqueue::concurrentqueue` (the frame's callback queue is a public header type).

#### 5.2.1 `singleton.h` — the singleton helpers

`src/simple_utilpp_header/public/singleton.h` holds three helpers:

| Helper | Scope | Semantics |
|---|---|---|
| `TClassSingletonHelper<T>` | process-wide, per type | one instance, created on first use through an atomic CAS. Two racers may both construct it; the loser's copy is discarded. |
| `TProvideSingletonClass<T>` | — | thin wrapper over the above |
| `TProvideThreadSingletonClass<T>` | per thread | one instance per thread |

All three create the instance **on first use**, so they suit objects that are genuinely "one per
process" or "one per thread". They are the wrong tool for "one per execution context" when the owner
already builds those objects up front: there, a plain member created during `Init()` is simpler and
needs no lock, because the creation is serial and on the owning thread — see how `Runtime` holds its
pool frames (§7.2.3).

### 5.3 `simple_os_defs.h` — the platform gate (READ THIS)

`src/simple_util_header/public/simple_os_defs.h` is the only header in `simple_util_header`, and it is
the project's most consequential one. Its Windows branch does three things:

```c
#ifdef WIN32
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #define WIN32_LEAN_AND_MEAN
    #include <Windows.h>
    #undef WIN32_LEAN_AND_MEAN
    // + F_HANDLE → HANDLE, pid_t → DWORD, __cdecl fnmalloc/fnfree
#else
    // POSIX: <fcntl.h> <errno.h> <iconv.h> <locale.h> <langinfo.h> <limits.h> <signal.h>
    // + F_HANDLE → int, MAX_COMMAND_LINE_LEHGTH → ARG_MAX
#endif
```

The POSIX branch pulls in `<iconv.h>`, which does not exist on Windows — see §9.1.

It also defines the shared error codes and file-creation macros:

| Macro | Value |
|---|---|
| `ERR_SUCCESS` | `0` |
| `ERR_FAILED` | `-1` |
| `ERR_ARGUMENT` | `-2` |
| `ERR_FILE` | `-3` |
| `ERR_METAPARSE` | `-4` |
| `ERR_PENDING` | `-5` |
| `UTIL_CREATE_ALWAYS` / `UTIL_CREATE_NEW` / `UTIL_OPEN_ALWAYS` / `UTIL_OPEN_EXISTING` / `UTIL_TRUNCATE_EXISTING` | platform-appropriate file-open flags |

**Two consequences that bite:**

1. **`WIN32` is a CMake-provided macro, not a compiler builtin.** MSVC itself predefines only `_WIN32`.
   CMake's Windows platform file adds `/D WIN32` to the compile flags, so the macro exists **only inside
   a CMake-driven build**. Compiling a utilpp header with raw `cl.exe` takes the POSIX branch and dies
   with `fatal error C1083: 无法打开包括文件: "iconv.h"`. Verified experimentally.
2. **This header is the project's `NOMINMAX` gate.** It defines `NOMINMAX` *before* including
   `<Windows.h>`, which stops `minwindef.h` from defining the `min`/`max` function-like macros. **The
   first include of `simple_os_defs.h` in a translation unit protects that whole TU** — but only if it
   happens before any other path pulls in `windows.h`.

   The rule for consumers is therefore simply: **include `simple_os_defs.h` before any header that pulls
   in `<windows.h>`**. The most common such chain is `<d3d12.h>` → `rpc.h` → `<windows.h>` →
   `minwindef.h`, so a header that includes `<d3d12.h>` must include `<simple_os_defs.h>` first.
   Getting that order wrong yields `C4003` (macro called with too few arguments) or `C2589`
   (`std::` followed by an expanded macro) in the consuming code.

### 5.4 `string_convert.h` — exact spellings

`src/simple_utilpp_header/public/string_convert.h`. This header has been the source of a real typo bug
(`ConvertStringTotU8View` — an extra `t`), so the exact names are listed here:

**Length helpers**
```cpp
size_t GetStringLength(const char* u8Str);
size_t GetU8StringLength(const char8_t* u8Str);
size_t GetStringLengthW(const wchar_t* Str);
size_t GetU16StringLength(const char16_t* Str);
```

**Buffer conversions** (return bytes written; caller supplies the buffer)
```cpp
size_t U8ToU16Buf(const char8_t* u8Str, size_t inStrLen, wchar_t* outBuf, size_t bufLen);
size_t U8ToU16Buf(const char*    u8Str, size_t inStrLen, wchar_t* outBuf, size_t bufLen);
size_t U16ToU8Buf(const char16_t* u16Str, size_t inStrLen, char* outBuf, size_t bufLen);
size_t U16ToU8Buf(const wchar_t*  u16Str, size_t inStrLen, char* outBuf, size_t bufLen);
```

**Allocating conversions** (template parameter = result string type)
```cpp
template<class T = std::string>   T U16ToU8(const char16_t* u16Str, size_t inStrLen);
template<class T = std::string>   T U16ToU8(const wchar_t*  u16Str, size_t inStrLen);
template<class T = std::string>   T U16ToU8(std::u16string_view strview);
template<class T = std::u16string> T U8ToU16(const char*    u8Str,  size_t inStrLen);
template<class T = std::u16string> T U8ToU16(const char8_t* u8Str, size_t inStrLen);
template<class T = std::u16string> T U8ToU16(std::u8string_view strview);
std::u32string U8ToU32(const char* u8Str);
std::string    U32ToU8(const char32_t* u32Str);
std::string    U32ToU8(const char32_t* u32Str, size_t num);
```

**View conversions** (all `constexpr`)
```cpp
std::string_view    ConvertU8StringToView(const std::u8string& str);
std::u8string_view  ConvertStringToU8View(const std::string& str);   /* ← not "…TotU8View" */
std::string         ConvertU8ViewToString(std::u8string_view view);
std::u8string_view  ConvertViewToU8View(std::string_view view);
std::string_view    ConvertU8ViewToView(std::u8string_view view);
std::u16string_view ConvertWViewToU16View(std::wstring_view view);
std::wstring_view   ConvertU16ViewToWView(std::u16string_view view);
```

**Misc**
```cpp
char* StrCopy(char* dst, std::string_view view);
template <typename T> std::string_view ConvertSpanToView(std::span<T> span);
std::string_view GetLastLine(std::string_view content);
```

### 5.5 `TimeRecorder.h` — measuring and pacing

`src/simple_utilpp/public/TimeRecorder.h` holds three types:

| Type | Purpose |
|---|---|
| `FTimeRecorder` | Measures the time between ticks |
| `FDelayRecorder` | One-shot countdown, driven by `Tick()` |
| `FRateLimiter` | Measures **and** paces a loop to a target rate |

```cpp
class FTimeRecorder {
public:
    FTimeRecorder();

    // Advances the window; returns the time since the previous Tick().
    std::chrono::steady_clock::duration Tick();

    // Resets every window (the total time restarts as well).
    void Reset();

    [[nodiscard]] float GetDeltaSec() const;

    template<class T, ...> [[nodiscard]] constexpr T GetDelta() const;      // since the previous Tick
    template<class T, ...> [[nodiscard]] T GetDeltaToNow() const;           // previous Tick until now
    template<class T, ...> [[nodiscard]] T GetTotalTime() const;           // since construction / Reset
};
```

`Tick()` advances the window and returns the elapsed time, so the order is `Tick()` → `GetDelta()`.

`FDelayRecorder` fires its delegate once, when the accumulated time reaches the configured delay.
`SetDelay()` re-arms the countdown; `GetDelay()` returns the remaining time and never goes negative.

`FRateLimiter` is what a frame loop needs — `FTimeRecorder` measures but never waits:

```cpp
FRateLimiter Frame{ std::chrono::milliseconds{ 33 } };   // 30 fps
while (Running) {
    const float Dt = Frame.Tick();   // real seconds since the previous call
    DoWork(Dt);
    Frame.Wait();                    // sleep until the next tick
}
```

A loop that must not block its thread (a coroutine on a worker) takes the deadline instead of waiting on
it:

```cpp
const auto Deadline = Limiter.NextTick();
co_await utilpp::DelayUntil(Deadline);
```

The schedule is absolute: the next deadline advances by exactly one period, so the rate does not drift
with the work time. When the work overruns the period, the schedule restarts from "now" instead of
queueing catch-up ticks. The first `Tick()` returns ≈ 0 — there is no previous frame to measure against.

---

## 6. All subprojects

| Subproject | Targets | Public headers / content | Notes |
|---|---|---|---|
| `simple_util_header` | `simple_util_header` | `simple_os_defs.h` | Platform gate; see §5.3 |
| `simple_util` | `simple_util`, `simple_util_a`, `simple_util_obj` | `endian_helper.h`, `hex.h`, `os_info_helper.h`, `os_sock_helper.h`, `simple_math.h`, `simple_time.h`, `simple_uuid.h`, `simple_value_storage.h` | C library (`LINKER_LANGUAGE C`, C23). Exports `NOMINMAX` to consumers |
| `simple_utilpp` | `simple_utilpp`, `simple_utilpp_a` | `PathBuf.h`, `RawFile.h`, `CharBuffer.h`, `FileBackedBuffer.h`, `FilesystemMonitor.h`, `dir_util.h`, `mutex_util.h`, `event_util.h`, `dynamic_load_library.h`, `module_util.h`, `sm_util.h`, `TimeRecorder.h`, … | The C++ workhorse. SHARED variant embeds `simple_util_obj` |
| `simple_utilpp_header` | `simple_utilpp_header` | 21 headers incl. `string_convert.h`, `simple_error.h`, `singleton.h`, `uri.h`, `handle.h`, `std_ext.h`, `bit_vector.h`, `constant_hash.h`, `2fa_def.h` | Header-only; depends on `simple_util_header` |
| `simple_logger` | `simple_logger`, `simple_logger_a` | `LoggerHelper.h` | spdlog-based. See §6.1 |
| `task_manager` | `task_manager`, `task_manager_a` | `Task/TaskChain.h`, `Task/TaskChainManager.h`, `Task/TaskCounter.h`, `Task/TaskManager.h`, `Exec/Runtime.h`, `Exec/Task.h`, `Exec/Frame.h`, `Exec/MainScheduler.h`, `Exec/Diag.h`, `Exec/CallbackSender.h` | Two runtimes: the Taskflow one (§7.1) and the stdexec one (§7.2) |
| `rpc_parser` | `rpc_parser`, `rpc_parser_a` | `jrpc_parser.h`, `rpc_definition.h`, `JsonRPCError.h`, `rpc_parser_common.h` | JSON-RPC parsing; `PRIVATE` link to RapidJSON. IDE folder is `"specification"` (not `"utilpp"`) |
| `crypto_lib_helper` | `crypto_lib_helper`, `crypto_lib_helper_a` | `crypto_lib_aes.h`, `crypto_lib_base64.h`, `crypto_lib_hex.h`, `crypto_lib_md5.h`, `crypto_lib_rsa.h`, `crypto_lib_sha.h`, `crypto_lib_types.h` | **Only built if MbedTLS or OpenSSL is found.** Prefers OpenSSL (defines `HAS_OpenSSL`, links `OpenSSL::Crypto` + `Crypt32` + `Ws2_32` on Windows); falls back to MbedTLS (`HAS_MbedTLS`, `MbedTLS::mbedcrypto`) |
| `system_info_util` | `system_info_util`, `system_info_util_a` | `system_info.h` | CPU/OS info; optional cpuid support |
| `memory_pool` | `memory_pool`, `memory_pool_a` | `ArenaMemoryPool.h`, `rapidjson_cache.h`, `simdjson_cache.h` | `PUBLIC` link to `RapidJSON::RapidJSON` |
| `windows_util` | `windows_util`, `windows_util_a` | `windows_helper.h`, `pe_helper.h`, `service_helper.h`, `WindowsResourceManager.h` | **Windows-only** — added via `if(WIN32)` |
| `simple_hash` | `simple_hash`, `simple_hash_a` | `simple_adler32.h` | Requires `UTILPP_ENABLE_ZLIB` |
| `simple_archive` | `simple_archive`, `simple_archive_a` | `simple_archive_write.h` | Requires `UTILPP_ENABLE_ARCHIVE` (libarchive) |
| `ipc_util` | `ipc_util`, `ipc_util_a` | `ChildProcessManager.h`, `RPC/` | Requires `UTILPP_ENABLE_IPC` (libuv). Defines `NOMINMAX` (private) |
| `net_util` | `net_util`, `net_util_a` | `HTTP/`, `Downloader/` | Requires `UTILPP_ENABLE_NET` (CapnProto + CURL). Defines `NOMINMAX` (private). `HTTP/HttpAwait.h` bridges the curl API into senders — see §7.2.6 |
| `websocket_util` | `websocket_util`, `websocket_util_a` | `Websocket/` | Requires `UTILPP_ENABLE_WEBSOCKET` (libwebsockets). Defines `NOMINMAX` (private) |
| `steam_util` | `steam_util`, `steam_util_a` | `SteamClientDefinition.h`, `SteamID.h`, `SteamTypes.h`, `steam_application_info.h`, `steam_web_api_util.h`, … | Requires `UTILPP_ENABLE_STEAM` |
| `steam_msg` | `steam_msg`, `steam_msg_a` | `SteamMsg/` | Requires STEAM + WEBSOCKET + NET all enabled |

### 6.1 `simple_logger` API

`src/simple_logger/public/LoggerHelper.h`:

```cpp
SIMPLE_LOGGER_EXPORT std::shared_ptr<FLoggerWrapper> CreateAsyncLogger(const LoggerSetting_t& setting);
SIMPLE_LOGGER_EXPORT std::shared_ptr<FLoggerWrapper> GetLogger(std::string_view name = "");
SIMPLE_LOGGER_EXPORT std::shared_ptr<FLoggerWrapper> GetLogger(std::nullptr_t ptr);
SIMPLE_LOGGER_EXPORT void ShutdownLogger();
```

Plus macro wrappers:

```cpp
SIMPLELOG_LOGGER_TRACE(name, ...)
SIMPLELOG_LOGGER_DEBUG(name, ...)
SIMPLELOG_LOGGER_INFO(name, ...)
SIMPLELOG_LOGGER_WARN(name, ...)
SIMPLELOG_LOGGER_ERROR(name, ...)
SIMPLELOG_LOGGER_CIRICAL(name, ...)     /* note: spelling is "CIRICAL", not "CRITICAL" */
```

Usage:

```cpp
#include <LoggerHelper.h>
SIMPLELOG_LOGGER_TRACE("Editor", "FPS: {:.7}", g_FPS);
```

The logger is spdlog-backed (`PUBLIC spdlog::spdlog`; the SHARED variant links
`PRIVATE UTILPP::simple_utilpp`).

---

## 7. The `task_manager` module

`src/task_manager/` carries two independent task runtimes. They share the target and the directory, but
nothing else: the Taskflow runtime drives a task graph, the Exec runtime drives senders and coroutines
against an execution-context runtime.

### 7.1 The Taskflow runtime

Built on **Taskflow**:

```cmake
target_link_libraries(${TARGET_NAME} PRIVATE Taskflow::Taskflow)
target_link_libraries(${TARGET_NAME} PRIVATE concurrentqueue::concurrentqueue)
target_link_libraries(${TARGET_NAME} PUBLIC  UTILPP::simple_utilpp_header)
```

and additionally `PRIVATE UTILPP::simple_utilpp` / `UTILPP::simple_logger` (shared variant) or the
`_a` counterparts (static variant).

Public headers under `src/task_manager/public/Task/`:

| Header | Role |
|---|---|
| `TaskChain.h` | A chain of dependent tasks |
| `TaskChainManager.h` | Manages the lifetime and execution of task chains |
| `TaskCounter.h` | Reference/instance counting for tasks |
| `TaskManager.h` | The entry point for scheduling and running tasks |

Requires C++23.

### 7.2 The `Exec` runtime — an execution-context runtime, not a task system

`src/task_manager/{public,private}/Exec/`, namespace `utilpp`. Built on **stdexec** (the P2300
reference implementation) and its companion **exec** library.

#### 7.2.1 What it owns, and what it borrows

The module is not a task system — stdexec already provides the async primitives. It exists for the three
things stdexec does not do:

1. **How the main thread gets pumped** — per frame, non-blocking.
2. **How the frame signal is raised** — multi-shot, every frame.
3. **Thread naming and ordered shutdown.**

Everything else — thread pools, timers, coroutine tasks, cancellation, error propagation, detached-task
ownership — is reused from stdexec/exec:

| Need | Reused from stdexec / exec |
|---|---|
| IO / CPU thread pools | `exec::static_thread_pool` (lock-free work-stealing queues) |
| Timers (delay, timeout) | `exec::timed_thread_context` + `schedule_after` / `schedule_at` |
| Ordered serial streams | `exec::single_thread_context` (run loop + resident thread; FIFO and blocking semantics built in) |
| Coroutine tasks | `utilpp::Task<T>` — awaits any sender, no scheduler affinity (thread changes are explicit), has a built-in `inplace_stop_token` |
| Detached-task lifetime | `exec::async_scope` — `exec::start_detached` holds no operation state and is UB if the runtime dies first |
| Error / stop propagation | `upon_error`, `upon_stopped`, `set_stopped` |

Three components are self-built:

| Component | Role | Key types |
|---|---|---|
| `MainScheduler` | Main-thread frame scheduler (a scheduler/sender implementation) | `WorkItem` (intrusive node), `Scheduler`, `Sender`, `Attrs`, `OpState` |
| `Frame` | Frame advance + a multi-shot frame signal + a per-frame callback table | `Waiter`, `NextSender`, `CallbackEntry` |
| `Diag` | Statistics, assertions, back-pressure | `DiagStats`, `AssertSender` |

`Runtime` is the singleton facade over all of it.

| Runtime member | Backing type |
|---|---|
| `MainLoop` | `MainScheduler` (self-built) |
| `IoPool`, `CpuPool` | `exec::static_thread_pool` |
| `TimerCtx` | `exec::timed_thread_context` |
| `TaskScope` | `exec::async_scope` |
| `Serials` | `map<string, SerialNode*>` (node = `shared_ptr<single_thread_context>` + refcount), created on demand; `SerialHandle` shares the node's refcount |
| `FrameState`, `DiagState` | `Frame`, `Diag` |

Only concrete types are exposed (`static_thread_pool::scheduler`, `timed_thread_scheduler`, …). There is
no type erasure: `exec::any_scheduler<>` has a long template argument list and reintroduces virtual
dispatch, which would defeat the compile-time inlining the design is built on.

#### 7.2.2 Lifecycle

```cpp
utilpp::RT().Init(Cfg);          // main thread, once
// ... per frame:
utilpp::RT().Tick(DeltaSeconds);
utilpp::Runtime::Shutdown();      // at exit
```

The instance is created on first access through utilpp's own singleton helper, so `RT()` always returns a
valid reference; `Init()` is what starts it. `IsInitialized()` reports the state.

| Step | What happens |
|---|---|
| `Init(Config)` | Binds the calling thread as the main thread, creates the thread pools and the timer thread, builds `Diag` and `Frame`, names the pool threads. Returns `*this`. |
| `Tick(dt)` | `Frame::Advance(dt)` → `MainLoop.Pump()` / `PumpFor(budget)` → `Diag.RecordFrame(dt, depth)` |
| `Shutdown()` | Stops the frame signal, broadcasts stop, then pumps the main thread while polling the scope-drained flag until the timeout; reports abandoned tasks instead of hanging. |

**The shutdown order is load-bearing.** The tasks are asked to stop first and the scope is drained
**before** anything is torn down, because a task that is still draining has its continuation
*scheduled onto* a pool by the very act of resuming. The **timer context is destroyed before the
pools**: its destructor joins the timer thread (armed timers complete with `set_stopped`), which
removes the one producer that could transfer onto a pool while it is being destructed. The pools
**are destroyed** — in `Shutdown()` and, for the case where `Shutdown()` was never called, in
`~Runtime()` — but only after every producer is gone (details in §7.2.3).

**The ordering contract in `Tick` is load-bearing.** `Advance` only *enqueues* the previous frame's
waiters; `Pump` then runs *at most* the count that was queued when it started. Because `Advance` enqueues
those waiters before `Pump` reads its snapshot in the same `Tick`, the frame's own hand-off is always
covered. The snapshot is a COUNT bound, not a strict frame partition: the depth counter and the MPMC queue
are independent, so a *concurrent* external enqueue can take a slot while an older item slips to the next
frame — no per-frame identity is promised for work posted off the frame path, and none is needed. A
coroutine that resumes this frame and awaits `RT().Frame().Next()` again lands in the frame waiter queue,
and is moved into the main scheduler by the *next* frame's `Advance` — so a frame waiter is never woken in
the frame that registered it, and re-entry cannot happen. A task that posts more work to the main scheduler
while it runs is likewise picked up on the next frame, never in the current one.

`Init` and `Tick` must run on the same thread; `Pump`/`PumpFor` assert `IsMainThread()`.

#### 7.2.3 Execution resources

| Accessor | Backing | Queue | Pumped by |
|---|---|---|---|
| `RT().Main()` | `MainScheduler` | `moodycamel::ConcurrentQueue<WorkItem*>` | **the main thread, in `RT().Tick(dt)`** |
| `RT().Post(FrameKind::Io, F)` / `RT().Switch(FrameKind::Io)` | `exec::static_thread_pool` | per-worker BWOS work-stealing deque | an idle IO worker, run-to-completion |
| `RT().Post(FrameKind::Cpu, F)` / `RT().Switch(FrameKind::Cpu)` | `exec::static_thread_pool` | per-worker BWOS work-stealing deque | an idle CPU worker, run-to-completion |
| `RT().Timer()` | `exec::timed_thread_context` | the timer's own queue | the timer thread |
| `RT().Serial(name)` | `exec::single_thread_context` | that context's run-loop queue | that stream's resident thread — returns a shared-ownership `SerialHandle` |
| `RT().Scope()` | `exec::async_scope` | — | holds every detached task until shutdown |

`MainScheduler` is the only resource that needs an external pump; the rest are self-driven.

**`RT().Io()` / `RT().Cpu()` return a `PoolHandle`, not the pool's scheduler.** The runtime's own
scheduler type must never be handed out: under `/MT` every module carries its own C runtime, and
`exec::static_thread_pool` is header-only, so a consumer that received it would compile the pool's
`schedule()` — and with `_ITERATOR_DEBUG_LEVEL=2` that registers iterators into the chain of the pool's
own vectors under the *consumer's* debug-iterator lock while the runtime does the same under *its* lock.
One chain, two locks. `PoolHandle` is a pool index wrapped as a `stdexec::scheduler`
(`static_assert`ed in `exec_smoke`): `schedule()` returns a `PoolSender` whose enqueue runs in
`Runtime::PoolBegin`, compiled in this library, so the pool type — and its containers — never appear in
the consumer. The full stdexec surface therefore works again: `SpawnOn(RT().Io(), t)`,
`just() | continues_on(RT().Io())`, `when_all(starts_on(RT().Io(), …), …)`. `PoolHandle` compares and
copies as a value; the hop it produces is not cancellable (no stop token is consulted, same as the pool's
own operation state), and it is deliberately *not* registered with `RT().Scope()` — the task that awaits
the hop is already tracked.

Two spellings exist on purpose. `Post()` / `Switch()` pass the work item itself across the boundary
(`ErasedWork{Self, Invoke, Destroy}`, allocated and freed in the caller's module) and cost one call; a
`PoolHandle` composes with senders and costs one small heap hop per `schedule()`. Use the handle where
composition is worth it, `Switch()` inside a hot coroutine.

`Main` / `Timer` hand out their real schedulers: those hold no `std::vector`
(`exec::async_scope` and `timed_thread_context` use object-scoped mutexes and intrusive queues).

**`RT().Serial(name)` returns a `SerialHandle`, not the raw scheduler.** The handle shares ownership of
the stream's `single_thread_context`: the context lives until both the registry entry (dropped by
`ReleaseSerial`) and every outstanding handle are gone, so `ReleaseSerial` can no longer destroy a
context a caller still schedules onto (the old footgun). The handle satisfies `stdexec::scheduler`
(`SpawnOn` / `starts_on` / `continues_on` work on `handle.scheduler()`), and its refcounting runs entirely
inside the runtime module (`SerialAddRef`/`Release`/`GetScheduler` are exported static functions; a handle
carries only an opaque node pointer) so no `std::shared_ptr` is constructed/destroyed across a `/MT`
boundary. One caveat for the serial scheduler specifically: `starts_on` over it composes a schedule step
whose `set_error` type is not `std::exception_ptr`, so it is not directly compatible with `Spawn`'s
`upon_error` policy — use `continues_on`, `sync_wait`, or `Post` for serial work.

**Measured: the erasure, not the backend, is what makes handing out safe.** `exec_smoke --race 6`
(`[waiters] [loops]`) runs the carrier's own `schedule()` calls — `SpawnOn` + `continues_on` — against a
pool the runtime is also driving; `--race 7` does the same through `RT().IoRaw()`, the concrete
scheduler, built only with `UTILPP_TEST_EXPOSE_POOL=ON`, and it is the positive control. Shared `/MT`
carriers, `waiters=64 loops=50` (≈1.6k enqueues per run, executed on pool workers):

| backend | handle type | `--race 6` | `--race 7` (control) |
|---|---|---|---|
| `asio` (default) | erased | 15/15 clean, `_CrtCheckMemory` OK | — (not built) |
| `static` | erased | 15/15 clean | — (not built) |
| `static` + `UTILPP_TEST_EXPOSE_POOL=ON` | erased | 6/6 clean | **0/10** — 5 × `0xC0000409` fast-fail, 5 hung on the checked-iterator dialog |

So the same carrier is clean when the pool stays behind `PoolHandle` and fails when it does not, in one
and the same build. `asio` additionally held up even when handed its real scheduler (30 runs, including
`_CRTDBG_CHECK_ALWAYS` and 61k-post runs): its queue is an intrusive `op_queue<operation>` behind a
`conditionally_enabled_mutex` stored inside the pool object, and `exec::thread_pool_base` touches
`std::vector` only on the bulk/per-agent path.

**Both backends are supported; they differ in what they offer.** `static` keeps `bwos_params`, NUMA
selection and `get_scheduler_on_thread(i)`; `asio` is the default because it is the one whose queue design
does not depend on a container chain, and it needs no tuning knobs. `exec::thread_pool_base` exposes only
`get_scheduler()` and `available_parallelism()`, so the asio backend has no per-thread handle and no
NUMA policy — which is why nothing on the public path may depend on them (thread naming, for instance,
names workers from inside them rather than by pinned task; see §7.2.7). `Runtime.h` includes
`<exec/asio/asio_thread_pool.hpp>` in the default build, which pulls in standalone Asio (header-only
here: `ASIO_DECL` is `inline`, no import library installed).

`stdexec::on(sched, sndr)` is not awaitable inside `utilpp::Task`, and this is **not** a `PoolHandle`
limitation: `on` is the "run there, then come back" adaptor (`__on.hpp:340-347`), and its completion
signatures are computed from the scheduler to come back *to* (`__on.hpp:285-293`). `utilpp::Task` uses the
no-affinity context deliberately (`Task.h:34-44`), so there is no start scheduler and the awaiter cannot
be built — the same error appears with `RT().Main()`, which proves the point. The adaptor itself is fine:
case (19) runs `sync_wait(on(RT().Io(), just(5) | then(…)))` and checks the value. Inside a task, write
`starts_on` / `continues_on` (or `co_await RT().Switch(…)`) — there is no "back" to promise.

##### The thread pools are destroyed, but only when every producer is gone

A `ThreadPool` frees its internal bookkeeping in its destructor, and that destructor only joins the
pool's *own* workers: a thread outside the pool may still be scheduling onto it at that moment, and the
schedule path reads that bookkeeping. The pool does not synchronize with outside callers, so the overlap
is a use-after-free. On the `static` backend this is the fault documented above — it shows up as MSVC's
`ITERATOR LIST CORRUPTED!` and as an access violation inside `_static_thread_pool::num_threads`
(`exec::static_thread_pool` keeps a NUMA → thread-index vector). The ordering below is what makes
destruction safe on either backend.

Destruction is safe only once every external producer is accounted for. There are **two teardown paths with
different guarantees by design**:

- `Shutdown()` is the **supported** path — the application calls it while `main` and every pool worker are
  still healthy. It therefore **waits unbounded until the runtime is genuinely drained**, then frees
  everything. No timeout, no leak. If it ever blocked forever, the cause would be a caller-supplied task
  that never completes (an infinite loop, or a task awaiting something outside the runtime) — a caller bug,
  not something the runtime should hide by leaking its pools. (An infinite self-perpetuating *library* task
  is the frame driver chain, and it is provably finite under `Shutdown`, see step 4.)
- `~Runtime()` is the **unsupported** fallback for "the app never called `Shutdown()`". By static-destruction
  time the pool workers may already have stopped servicing (see the note at the end), so this path uses a
  **bounded** wait (`ShutdownTimeout`) and, on timeout, **leaks** the timer context and pools rather than
  destroy them under a possibly-live producer or body. It never hangs and never causes a use-after-free.

`Shutdown()` sets `ShuttingDown` and runs this sequence; `~Runtime()` repeats it with bounded waits:

1. **Producers quiesced** — a *caller* can be mid-entry: `Post`/`PoolBegin` check `ShuttingDown` and then use
   `TaskScope` / `IoPool->get_scheduler()`. Without a barrier a caller that passed the check before
   `ShuttingDown` was set can spawn into a scope or touch a pool that teardown then frees — a use-after-free
   (found by `exec_smoke --race 12`). So teardown first sets `ShuttingDown` (`seq_cst`) and waits
   `ActiveProducers == 0`. Every producer does `ActiveProducers.fetch_add(1, seq_cst)` **before** reading
   `ShuttingDown`, which with the `seq_cst` store forms a Dekker pair: a caller is either counted here or sees
   `ShuttingDown` and backs off. The critical section is only a non-blocking `spawn` (no user code), so
   `Shutdown` waits it unbounded (`WaitProducersIdle(0)`, effectively instant); `~Runtime` uses the bounded
   variant and leaks the scope if it somehow cannot reach zero.
2. **Frames stopped** — pool-frame drivers do not re-arm; waiters wake with `set_stopped`.
3. **Tasks drained** — `request_stop()`, then the scope is pumped empty while the pools are alive, so each
   task's exit cleanup schedules onto a living pool. `Shutdown` pumps until `when_empty` fires (unbounded);
   `~Runtime` bounds it.
4. **Driver bodies finished** — a driver chain holds `DriverInFlight` for its *whole* tick body, including
   the re-arm, because arming a timer goes through the timer context; releasing the count on entry left the
   re-arm unaccounted and let a worker arm a timer into a destroyed context. Drivers refuse to re-arm once
   `ShuttingDown` is set. **Why the unbounded wait here is safe:** after step 2 the frames are stopped, so
   every remaining hop's body returns at the `IsStopped() || ShuttingDown` guard *before* running any user
   callback — it cannot block — and a live worker finishes it the instant it is dequeued. So `Shutdown` waits
   `WaitForDriversToIdle(0)` (forever) and it is provably reached; `~Runtime` bounds the same wait. Note what
   the count is *not* waiting for: business tasks are step 3's scope, and a raw thread pool offers no way to
   ask whether it still holds work (no pending query; per-thread queues plus stealing make "how many are
   left" ill-defined).
5. **Timer thread joined** — `TimerCtx` is destroyed; its destructor joins the timer thread and cancels the
   armed timers. This removes the transfer path an ASan stack once pinned as the external enqueuer.
6. **Pools destroyed** — `IoPool.reset()` / `CpuPool.reset()`: the destructor joins the workers and frees the
   bookkeeping, with no producer left to race it. `request_stop()` + `join()` are public on the pool but
   cannot serve as step 4: `request_stop` makes a worker return the next time its queue is empty, so tasks
   still queued are **never executed** and the operation states awaiting them never complete — a stranded
   coroutine, the exact failure this ordering avoids. Nor can the pools go earlier: step 3's exit cleanups
   still schedule onto them.

`Shutdown()` reaches steps 5–6 unconditionally (it waited until truly drained); `~Runtime()` reaches them only
when both its bounded producer wait and handshake wait succeeded, otherwise it leaks those resources.
`Timer()` after `Shutdown()` is an assertion failure, not a fallback.

**Why `~Runtime()` alone cannot guarantee the drain — the exact, debugger-confirmed reason `Shutdown()` is
mandatory.** With the unbounded `Shutdown()` path there is nothing left to time out, but `~Runtime()` (static
destruction) can still find `DriverInFlight` stuck at 1–3. The handshake `-1` is unconditional RAII on
pool-body entry, so a stuck `+1` means a body enqueued via `continues_on(Pool)` was never run. Capturing a
process dump at the freeze (via in-process `MiniDumpWriteDump` — a live `cdb -p` attach fails there because
`~Runtime` runs on the terminating thread which holds the **loader lock**, so `CreateRemoteThread`'s
break-in can't complete) shows the reason precisely: **`cdb`'s thread list (`~`) and a `CreateToolhelp32Snapshot`
recheck both report `liveThreads = 1`** — the pool workers and the timer thread have already been **terminated
by `ExitProcess`**, they are not blocked. With no worker thread alive, the last hop's body can never run and
its decrement never happens. This is why an *unbounded* wait on the `~Runtime` path would hang forever: the
threads needed to finish the drain no longer exist, so the bounded wait + safe-leak is the only correct
behaviour, and it is why `~Runtime` (unlike `Shutdown`) must not wait forever. The same workload that calls
`Shutdown()` while `main` and the workers are healthy drains **10/10** (`exec_smoke --rawexit-sd`). The
contract is therefore: **call `Shutdown()` before returning from `main`** — never rely on `~Runtime()` driving
pool work, because at that point the pool's threads are gone.

##### Frames, by host

Every context can own a frame, and they all come from one interface:

```cpp
utilpp::RT().Frame();                                     // the main frame
utilpp::RT().Frame(utilpp::Runtime::FrameKind::Io);       // the IO pool's frame
utilpp::RT().Frame(utilpp::Runtime::FrameKind::Cpu);      // the CPU pool's frame
```

`RT().Frame()` (the zero-argument form) is the *main* frame: it exists once `Init()` has returned,
the host drives it with `RT().Tick(dt)`, and its callbacks run on the main thread. The **pool frames**
are driven by the runtime instead: they advance on the period from `RuntimeConfig` (`IoFramePeriod` /
`CpuFramePeriod`, 5 ms by default) without the host doing anything, and their callbacks run on a worker
of that pool. A frame with nothing to do is skipped, so an unused pool frame costs one timer tick.

**The pool frames are created on first use.** `RT().Frame(FrameKind::Io)` creates the IO frame, arms
its driver and returns it; the first call wins, so two threads asking for it get the same frame. The
reason is the driver itself: it is a perpetual *timer → pool* transfer, so an unused frame would still
hand work to the pool on every tick — one wakeup per tick, and one more external producer that the
teardown has to account for before the pool may be destroyed (the ordering above). A runtime that never
asks for a pool frame never starts that transfer.

```cpp
// Before: a hand-rolled "tick this context every 5 ms" loop.
utilpp::Task<void> NetPump(IHttpManager* Http)
{
    FRateLimiter Net{ std::chrono::milliseconds{ 5 } };
    auto Stop = utilpp::RT().GlobalStopToken();
    while (!Stop.stop_requested()) {
        const float Dt = Net.Tick();
        co_await utilpp::RT().Switch(utilpp::Runtime::FrameKind::Io);
        Http->TickNetwork(Dt);                 // lands on an idle IO worker
    }
}

// After: the runtime owns the cadence.
static void TickNetworkThunk(float Dt, void* UserData)
{
    static_cast<IHttpManager*>(UserData)->TickNetwork(Dt);
}

const std::uint64_t Id = utilpp::RT()
                             .Frame(utilpp::Runtime::FrameKind::Io)
                             .AddCallback(&TickNetworkThunk, Http);
```

| | main frame (`FrameKind::Main`) | pool frame (`FrameKind::Io` / `Cpu`) |
|---|---|---|
| Advanced by | the host, in `RT().Tick(dt)` | the runtime: the timer arms the next advance |
| Period | the host's | `RuntimeConfig::IoFramePeriod` / `CpuFramePeriod` |
| Callbacks run on | the main thread | a worker of that pool (whichever ran the advance) |
| `Dt` means | the host's frame interval | the real interval between two advances |
| `co_await ...Next()` resumes on | the main thread | the awaiting task's own scheduler (the frame is only the tick signal) |
| Created by | `Runtime::Init` | `Runtime::Init` |

The advance is **one at a time** — the next one is armed only after the previous one ran, so a busy pool
cannot pile up advances. The *cadence*, however, is fixed: the deadlines form a chain (each advance is
due one period after the previous one was due) and the delay is what is left of the period after the
time already consumed. An advance that overruns its period therefore does not push the whole schedule
back — the next one runs immediately. The driver keeps the frame alive through a `shared_ptr`, because
a timer callback may still fire after the runtime released its own reference.

The pool frames are plain members of the runtime, created **serially in `Init()`** on the main
thread: one per pool, no lazy creation and therefore no lock — `Frame(FrameKind)` is a plain read of
an already-built object, and the waiters it wakes are dispatched through the frame's own hook.

#### 7.2.4 `MainScheduler`

The one self-built scheduler. Its public surface is a standard stdexec scheduler:

```cpp
MainScheduler::Scheduler S = RT().Main();      // schedule onto the main thread
auto Snd = S.schedule();                        // sender
```

Design points:

- **Lock-free MPSC queue of item pointers.** `moodycamel::ConcurrentQueue<WorkItem*>` — any thread
  enqueues, only the main thread dequeues, and there is no mutex on the enqueue path. The queue keeps the
  pointers in blocks it allocates itself (32 x 32 entries per producer by default), so there is no
  per-item allocation, at the price of some resident memory per producer.
- **Ordering.** FIFO per producer; across producers the consumer rotates between them, so the global
  dequeue order is not the enqueue order. Nothing in the runtime depends on that order — the frame
  boundary comes from the count below.
- **Frame-start count snapshot.** `Pump` reads the queue depth once and runs *at most* that many items —
  a COUNT bound, not a promise about which frame an item belongs to: with a concurrent enqueue, a new item
  can take a slot while an older one slips ahead, because `Depth` and the MPMC queue are independent and
  there is no global FIFO. The frame's own waiters are unaffected (`Advance` enqueues them before this
  snapshot in the same `Tick`). No code depends on a strict partition.
  Work posted while the pump runs therefore stays queued for the next frame, which is what keeps a
  self-reposting task from spinning inside one frame. The count is incremented after the push and
  decremented after the pop, so it is a slight over-estimate of what is visible and `GetDepth()` /
  `IsEmpty()` are approximate.
- **`PumpFor(budget)`** checks the budget after each item and stops; **the remainder stays queued** and
  runs on the next frame. No head re-queue is needed, because the queue is a plain FIFO.
- **Use-after-free.** Completing a receiver may destroy the work item that carried it, so the pump never
  touches an item after running it.
- **Zero-allocation opstate.** `schedule().connect(r)` produces an `OpState` that *derives* from
  `WorkItem`; `start()` is `Enqueue(this)`. The opstate address is fixed after `connect`, so opstates
  are non-movable.
- **Virtual dispatch instead of templates.** The main thread runs tens to hundreds of items per frame;
  the indirect call is not measurable, and it keeps the implementation free of template explosion.

**Crash handling is not part of the runtime.** The module installs no exception handler, no
`SetUnhandledExceptionFilter`, and no CRT report redirection: those are process-wide settings, and the
process that owns them is the application. A handler installed from a library's static initialiser also
runs *ahead* of any crash reporter the application installs later (vectored handlers are called in
installation order), which would silently swallow the exception before a minidump could be written.

Crash reporting comes from `sentry-native`: `ImportProject(sentry ${STATIC_CRT} STATIC ${SSH} TAG 0.16.6)`
behind `UTILPP_BUILD_TESTS` resolves the package OCmakeUtil exposes as `sentry::sentry`, with
`SENTRY_BACKEND` pinned there because the upstream default changes between 0.x and 1.0 and the two ship
different helper executables.

**Test carriers** live in `src/task_manager_tests/`, which is utilpp's only consumer of sentry and is
configured only when `UTILPP_BUILD_TESTS=ON` (`sonkwo_client_runtime` sets it). `exec_smoke` (`main.cpp`)
runs the 18 cases over frames, timers, work dispatch and teardown and prints `SMOKE_OK`; `exec_sched`
(`sched_stress.cpp`) stresses `MainScheduler` through public headers alone — it links no utilpp library —
and prints `SCHED_OK`. `SentryCrash.h` initialises sentry in `main()`, and case (18) faults a child
process and asserts a minidump appeared under `<db>/reports/` - the same mechanism that captured a rare
fault on the shutdown path with no dialog on the desktop.

**The carriers link the shared libraries** (`UTILPP_TEST_STATIC_LIBS`, default OFF), i.e. the same
two-CRT-in-one-process arrangement a real consumer has: `exec_smoke.exe` plus `task_managerd.dll`. This is
the configuration that used to fail, and it now passes: 25 guarded runs with case (16) unsuppressed and
`--race 1..4` 15 runs each are all clean, with no new parent minidump. What changed is not the test — it is
that the pools are no longer reachable from a consumer (§7.2.3), so nothing outside the DLL instantiates
`exec::static_thread_pool::schedule()`. Setting `UTILPP_TEST_STATIC_LIBS=ON` links the `*_a` variants
instead (one CRT, one heap, one debug-iterator lock), which is the switch that separates a cross-module
problem from a genuine lifetime bug — before the fix it was the difference between failing in half the runs
and passing 25/25. `exec_smoke --race <mode> [waiters]` still isolates the shape (mode 3 = waiters only,
mode 1/2 = pool-frame driver live, mode 4 = the driver runs but the test never schedules onto the pool).
Mode 5 is unrelated to that defect: it races frame registration against `Shutdown()` (§7.2.5) and reports
its own drain time.

```cmake
cmake --build <build> --target exec_smoke exec_sched --config Debug
<build>/bin/Debug/exec_smoke.exe
powershell -NoProfile -File src/task_manager_tests/RunGuarded.ps1 -Runs 25
```

`RunGuarded.ps1` repeats a carrier and samples the window table between runs: exit code 0 alone does not
prove the process never raised a dialog. It drives the child through `System.Diagnostics.Process`, because
the object `Start-Process -PassThru` returns publishes an empty `ExitCode` for a child that exited on its
own, which would leave every run without a status.

#### 7.2.5 `Frame` — two paths on purpose

The frame signal is owned by the runtime and reached through it; there is no separate global instance
pointer:

```cpp
auto& Frame = utilpp::RT().Frame();
co_await Frame.Next();                    // for coroutines
Frame.AddCallback([State](float Dt){ });  // a callable that owns its state
```

`Next()` returns a sender; the waiter is itself a main-scheduler work item, so `Advance` detaches it and
re-enqueues it and `Pump` resumes the coroutine — the resume point stays on the main thread.

The waiter queue is lock-free as well. A coroutine may await `Next()` from any thread, so the waiters
are posted into a lock-free queue (`moodycamel::ConcurrentQueue`) that the advancing thread takes in one
go: no list, no lock. The queue hands every element to exactly one consumer, so a waiter is resumed
(or stopped) exactly once — there are three possible consumers of an element (the advance, `Stop()`, and
the re-check in `AddWaiter`), and that single-owner property is what makes all three safe to run at once.

`AddCallback` is a **template that erases in the caller**. It stores an `ErasedCallback` — `void* Self`
plus `Invoke` and `Destroy` function pointers instantiated where the callback is registered — and not a
`std::move_only_function`. The callable may still own what it captures (move a `unique_ptr` in, capture a
`shared_ptr`), but its `new` and its `delete` are emitted in the same module, which is what keeps the
`/MT` per-module heaps honest. `Frame::~Frame` first applies any change still queued in
`PendingCallbacks` (so a registration that never reached an advance is not silently dropped and leaked),
then frees every installed entry by calling `Destroy` — as does `RemoveCallback` — never by destroying the
pointee themselves.

A frame callback must be **`noexcept`**. `AddCallback` `static_assert`s
`std::is_nothrow_invocable_r_v<void, Fn&, float>`, and the `Invoke` thunk is `noexcept`, so a throwing
callable is a compile error rather than a `std::terminate` that no handler could intercept. Fallible work
belongs in a spawned task (the `upon_error` policy there logs it); if a callback must run code that can
throw, wrap it so its call operator catches.

The callback table has a **single writer**: the thread that advances the frame. The table itself is
never shared and carries no lock. A change from any other thread is posted into a lock-free queue
(`moodycamel::ConcurrentQueue`) that the advancing thread drains, so:

- registering or removing from any thread is safe, and the change lands with the next advance — the
  same frame boundary as before;
- the advance neither locks nor copies the table: it drains the queue and walks the entries in place;
- a callback may add or remove callbacks: the change lands after the current advance.

**"Single writer" is a hard rule, and it decides where a reader may look.** `HasWork()` — which asks
whether the frame has anything to do — runs on the *driver's* thread, and for the main frame that is
not the thread that advances it (for a pool frame it may even be a different worker of the same pool).
So `HasWork()` must not touch the table: it reads an atomic count of enabled entries instead.
Reading the table from the driver's thread is a data race on a `std::vector`: reallocation frees the
storage that another thread's iterators still point into, and that lost lifetime is what IDL=2 reports
as `ITERATOR LIST CORRUPTED!` — a lifetime report, not a complaint about the detector.

**The count has to be published by `AddCallback` itself, not by the pending closure.** A pool frame is
advanced only when `HasWork()` is true, and `HasWork()` reads that count — if the count were published
when the closure runs on the advancing thread, the frame would have to advance before it could learn
that it has work, and a pool frame would never start. `AddCallback` therefore increments it immediately
(any thread, atomic), and the advancing thread publishes the exact number after it applies the table
changes. A count that is momentarily too high costs one empty tick; too low would park a frame forever.

`Stop()` wakes every remaining waiter with `set_stopped`.

**Registration and `Stop()` close each other's window.** `AddWaiter` enqueues and *then* re-reads
`Stopped`; `Stop()` sets the flag and *then* drains. The store is `seq_cst` against a `seq_cst` load, so
the two cannot both miss each other, and whichever side loses the race takes the queue back and completes
those waiters as stopped. Without the re-check a waiter that landed after the drain had no dispatcher —
the frame is stopped, so no advance will read the queue again — and its coroutine stayed suspended until
`Shutdown` gave up on its bounded drain and the scope destructor freed the frame. `exec_smoke --race 5
[tasks] [ticks]` shuts the runtime down underneath a stream of registrations: one hang in fifteen runs
before this was fixed, 40/40 clean after, worst `shutdown_ms=24` against the 2000 ms timeout.

#### 7.2.6 Programming model

Three ways to write asynchronous work:

| Situation | Use | Why |
|---|---|---|
| Multi-step flow (download → verify → write → update UI) | `utilpp::Task<T>` + `co_await` | most readable; errors are ordinary `try`/`catch` |
| Fixed-topology data pipeline | sender combinators (`then`, `continues_on`, `starts_on`, `when_all`, `bulk`) | no coroutine frame allocation; fully inlined at compile time |
| Per-frame hot path (input, UI refresh) | `RT().Frame().AddCallback` | a coroutine would allocate a frame every frame |

Two forms per destination. For the **pools** the runtime keeps the scheduler to itself:

```cpp
// move the coroutine: everything after this await runs on that pool
co_await utilpp::RT().Switch(utilpp::Runtime::FrameKind::Cpu);

// run one operation elsewhere, continue here
utilpp::RT().Post(utilpp::Runtime::FrameKind::Io, [Buf] { ComputeSha256(Buf); });
```

Every handed-out scheduler (`Main`, `Timer`, `Serial`, and the `PoolHandle` from `Io()` / `Cpu()`) works
with the ordinary stdexec forms: `continues_on` / `starts_on` / `reschedule_coroutine_on`, as in the
`Delay` example below.

One misuse survived the API change and must be remembered rather than prevented: **`co_await
RT().Io().schedule()` does not move the coroutine.** Awaiting a schedule sender completes *after* the hop
and the code before it has already run on the original thread. To run something elsewhere, use
`SpawnOn` / `starts_on`, or `co_await RT().Switch(FrameKind::Io)`. (`stdexec::on` cannot be awaited here
at all — see §7.2.3.)

Detached work is attached to `RT().Scope()`, and the spawn layer installs the error policy
(`upon_error` logs, `upon_stopped` counts), so a business bug cannot terminate the process.

`Delay` completes on the timer thread. Returning to the main thread is always explicit:

```cpp
co_await stdexec::continues_on(utilpp::Delay(std::chrono::milliseconds{ 5000 }), RT().Main());
```

The public helpers in `Exec/Task.h`:

```cpp
template <class Sndr> void Spawn(Sndr&& S, const char* Context = "<anonymous>");
template <class Sched, class Sndr> void SpawnOn(Sched Where, Sndr&& S, const char* Context = "<anonymous>");   // Main / Timer / Serial / PoolHandle
template <class Sndr> void SpawnOnMain(Sndr&& S, const char* Context = "<anonymous>");
template <class Sndr> void SpawnOnIo(Sndr&& S, const char* Context = "<anonymous>");
template <class Sndr> void SpawnOnCpu(Sndr&& S, const char* Context = "<anonymous>");
template <class Sndr> [[nodiscard]] auto SpawnFuture(Sndr&& S);
template <class T>    [[nodiscard]] auto SpawnFuture(Task<T> Work);
template <class Rep, class Period> [[nodiscard]] auto Delay(std::chrono::duration<Rep, Period> D);
template <class Clock, class Duration> [[nodiscard]] auto DelayUntil(std::chrono::time_point<Clock, Duration> Tp);
template <class Sndr> [[nodiscard]] auto WhenIdle(Sndr&& S);

// Exec/Runtime.h — pool access. Both forms are safe; see §7.2.3 for which to use when.
PoolHandle                      RT().Io(); / RT().Cpu();                      // stdexec::scheduler
template <class Fn> void        RT().Post(Runtime::FrameKind Where, Fn F);   // run on a pool worker
auto                            RT().Switch(Runtime::FrameKind Where);       // co_await: resume there
std::uint32_t                   RT().PoolThreads(Runtime::FrameKind Where);
```

`Context` must have static storage (a string literal): the error handler may run after the caller's
frame is gone. `WhenIdle` blocks until the scope drains and must not be called on the main thread.

#### 7.2.7 `Diag` — observability

The instance is owned by `Runtime`; reach it through `utilpp::RT().Diag()`.

```cpp
void BindCurrentThread(std::string Name);
[[nodiscard]] std::string_view CurrentThreadName() noexcept;
[[nodiscard]] bool IsMainThread() noexcept;

void AssertMainThread(const char* Where = nullptr) noexcept;
void AssertNotMainThread(const char* Where = nullptr) noexcept;
void AssertThread(std::string_view ExpectedName, const char* Where = nullptr) noexcept;

[[nodiscard]] DiagStats Snapshot() noexcept;
void SetFrameBudgetMs(float Ms) noexcept;
[[nodiscard]] float FrameBudgetMs() noexcept;
void RecordSpawned() noexcept;
void RecordFailed() noexcept;
void RecordStopped() noexcept;
void RecordPumpBudgetExceeded(std::size_t Executed) noexcept;
void RecordFrame(float DeltaSeconds, std::size_t MainDepth) noexcept;
```

`Init()` binds the calling thread as `Main`; pool workers bind themselves (`IO-0`, `CPU-2`, …) and also
get an OS thread name (`utilppIO-0`). The naming path uses only `get_scheduler()` — `NamePoolThreads`
posts rounds of naming tasks until every worker has reported in, and the index comes from a counter taken
at first naming, not from a thread handle — so it works on either pool backend. `exec_smoke` case (19)
asserts that a task landing on each pool sees its own context name.

`DiagStats` carries the frame count, main-queue depth, frame times (last / max / average), the
spawned/failed/stopped counters and the number of times the pump budget was exceeded. A frame longer
than `FrameBudgetMs` (33 ms by default) is reported as a hitch.

The assertions can be awaited as senders, which places the check at the first point where the mistake
manifests:

```cpp
co_await utilpp::RT().Diag().AwaitAssertMainThread("render");
```

The awaited sender carries no owning state. Its operation state lives inside the awaiting coroutine
frame, which the runtime may release before the operation state is destroyed; an owning member would
then touch released memory and corrupt the CRT heap. It therefore holds only views into the caller's
strings, and the check runs on the thread that resumes the await.

Thread names come from a `thread::id → name` table, so a failing assertion prints which context the
code was actually in.

#### 7.2.8 `CallbackSender` — bridging a callback API into a sender

`Exec/CallbackSender.h` turns "a callback that may arrive late, plus a cancel" into a proper sender:

```cpp
template <class T, class E = std::exception_ptr>
[[nodiscard]] auto MakeCallbackSender(std::function<CancelFunction(Completion<T, E>)> Start);
```

The `Completion` holds a `weak_ptr` to the shared state, so a callback that arrives after the receiver
is gone is a no-op instead of a use-after-free. Completion and cancellation race through a
compare-and-swap, so exactly one of them wins.

`net_util`'s `HTTP/HttpAwait.h` uses it to expose the curl manager as a sender:

```cpp
utilpp::HttpResult R = co_await utilpp::HttpGet("https://www.example.com");
```

`HttpResult` carries the transport flag, the HTTP status code and the body as `std::u8string`; the
cancel function calls `IHttpRequest::CancelRequest()`.

Adopting the header needs one CMake change that `src/net_util/CMakeLists.txt` does not yet have: link
`UTILPP::task_manager` on `net_util` and `UTILPP::task_manager_a` on `net_util_a` — that target provides
`<Exec/...>` and stdexec, and no committed revision of the file links it. Until then `HttpAwait.h`
stays untracked and uncompiled.

#### 7.2.9 Frame loop integration

The Exec runtime never sleeps and never paces itself: `RT().Tick(dt)` returns as soon as the queue is
drained. The frame rate is set by whatever blocks in the loop.

```cpp
FRateLimiter Frame{ std::chrono::milliseconds{ 33 } };   // 30 fps
while (Running) {
    const float Dt = Frame.Tick();      // real frame interval
    utilpp::RT().Tick(Dt);              // pump the main-thread queue
    Http->Tick(Dt);                     // deliver completed HTTP requests on the main thread
    Frame.Wait();                       // sleep until the next frame
}
```

The network side does not need a hand-rolled loop: `RT().Frame(FrameKind::Io)` gives the IO pool its
own frame, driven by the runtime on `RuntimeConfig::IoFramePeriod`, so the network stack is pumped on
an idle IO worker without the host knowing about it (§7.2.3, *Frames, by host*).

A host with vsync blocks in its present call instead and does not need `Frame.Wait()`; a host without
vsync (headless, server, fixed-step simulation) paces itself as above. `Dt` must be the real elapsed
time: `Frame::Advance` uses it to advance the frame timeline and `Http->Tick` uses it for timeouts.

`MainPumpBudget` is not a frame-rate control. It is the per-frame work budget for the main-thread pump
(4 ms by default); exceeding it records a back-pressure signal and does not sleep.

#### 7.2.10 Thread migration and who pumps

| Step | Issued from | Target scheduler | Queue it lands in | Pumped by | Latency |
|---|---|---|---|---|---|
| start | main thread (`Spawn`) | `RT().Post(FrameKind::Io, …)` / `co_await RT().Switch(FrameKind::Io)` | IO pool BWOS deque | an idle IO worker | as soon as a worker is free |
| IO → CPU | IO worker | `co_await RT().Switch(FrameKind::Cpu)` | CPU pool BWOS deque | an idle CPU worker | as soon as a worker is free |
| CPU → main | CPU worker | `continues_on(..., RT().Main())` | **the `MainScheduler` queue** | **the main thread, in `RT().Tick(dt)` → `Pump`** | **up to one frame** |
| any → timer | any | `Delay` / `schedule_after(RT().Timer())` | the timer's own queue | the timer thread | at the deadline |
| any → serial | any | `starts_on`/`continues_on(RT().Serial(n))` | that context's run-loop queue | that stream's resident thread | queue order |

Only the third step lands in a self-built queue, and it is the only step that costs frame latency: if the
main thread does not tick, the continuation stays on that list.

The rules that follow from this table:

1. `continues_on(sndr, sched)` — the target scheduler alone decides where the continuation lands.
2. `starts_on(sched, sndr)` — the *starting point* of the work.
3. `exec::on(sched, sndr)` — moves one operation; the continuation returns to the original context.
4. `utilpp::Task` has **no** scheduler affinity: after an await the coroutine continues on the thread
   that completed the await. Thread changes are always explicit — `continues_on` / `starts_on`.
   (stdexec's own `exec::task` is sticky by default; `utilpp::Task` uses the no-affinity context
   instead, because the sticky rescheduling puts another *timer → pool* transfer in flight for every
   task that awaits across threads, and that is the same class of problem the pool frames have.)
5. Crossing to `Main` means "queued for the next tick", not "running now".
6. `RT().Main().schedule()` is a scheduling point, not a thread switch.

### 7.3 stdexec / exec facts

Verified against the stdexec sources; do not rely on memory.

**Namespaces and macros**

- The `STDEXEC` macro expands to `stdexec`; `exec` is an alias for `experimental::execution`.
- User code writes `stdexec::` and `exec::`.

**`async_scope` — detached-task ownership**

- There is **no `join()`**. Available: `when_empty(sndr)`, `on_empty()`, `nest(sndr)`, `spawn(sndr,
  env={})` (nests, connects and starts; the opstate deletes itself), `spawn_future(sndr, env={})`,
  `get_stop_source()`, `get_stop_token()`, `request_stop()`.
- The free function `stdexec::spawn_future` is a **sender adaptor**, not a starter. The future comes
  from the `async_scope::spawn_future` member.

**`task<T>` — coroutines**

- `exec::task<T>` is `basic_task<T, default_task_context<T>>`, and `default_task_context` is the
  **sticky** one: it resumes on the context it was started on. That is a library behaviour, not a
  P2300 contract.
- **`utilpp::Task<T>` is the no-affinity variant**: `basic_task<T, inline_task_context<T>>`. It
  continues on the thread that completed the await, so thread changes are always explicit. The sticky
  variant is avoided here because its rescheduling adds a *timer → pool* transfer for every task that
  awaits across threads: one extra wakeup per await, and one more producer reaching into the pool that
  the teardown then has to account for before the pool may be destroyed (§7.2.3).
- It carries its own `inplace_stop_token` (`this_token()`).
- Each call allocates one coroutine frame on the heap. Use it off the hot path, or install a custom
  `exec::get_frame_allocator`.

**Thread switching**

- `co_await sched.schedule()` — a one-shot hop; sticky affinity pulls the continuation back.
- `exec::reschedule_coroutine_on(sched)` — a permanent switch.
- `exec::on(sched, sndr)` / `stdexec::continues_on(started_sender, sched)` — one operation elsewhere.

**Pools and contexts**

- `exec::static_thread_pool(thread_count, bwos_params={}, numa_policy=get_numa_policy())` exposes
  `get_scheduler()`, `get_scheduler_on_thread(std::size_t)`, `get_constrained_scheduler()`,
  `request_stop()`, `available_parallelism()` and `params()`. `bwos_params` carries only `numBlocks`
  (32) and `blockSize` (8).
- `exec::single_thread_context` is **non-movable** (it owns a `run_loop` and a `std::thread`); it
  exposes `get_scheduler()` and `get_thread_id()`; its destructor calls `finish()` and joins.
- `exec::timed_thread_context::get_scheduler()` yields a `timed_thread_scheduler`, used with
  `exec::schedule_after(sched, dur)`, `exec::schedule_at(sched, tp)` and `exec::now`.

**Why `run_loop` cannot pump the main thread**

`stdexec::run_loop` offers only `run()` (a blocking `while(!finishing) wait_for_item + execute_all`),
`finish()` and `get_scheduler()`. There is no non-blocking drain, so a per-frame main-thread pump has
to be built.

**Why `any_scheduler` is not used**

`exec::any_scheduler<>` has no default for its first template parameter, the spelling is long, and it
reintroduces virtual dispatch.

**Frame signal**

A sender completes once; "wake me every frame" is multi-shot. There is no `tick`/`frame` primitive in
`async_scope`. `Frame` implements it directly; `exec::sequence_senders` is an alternative that is still
experimental.

**Toolchain**

- MSVC requires `_MSC_VER >= 1944`. MSVC disables `[[no_unique_address]]` globally (a documented
  codegen bug), which slightly inflates sender objects.
- stdexec requires C++20; the Exec module compiles as `cxx_std_23` (coroutines plus `consteval` and
  concepts).
- Every sender in the module declares `template <class Env> static consteval auto
  get_completion_signatures()`. That exact shape is what stdexec's `STDEXEC_GET_COMPLSIGS` macro
  expands to (`get_completion_signatures<Env>()`): a second, non-deducible template parameter makes
  the query fail, and the failure only shows up where the sender is `co_await`ed. A stdexec version
  that expects the legacy member alias would need `completion_signatures` instead.

**Logging inside `task_manager`**

`task_manager` links `simple_logger` as **PRIVATE**, so `SIMPLELOG_LOGGER_*` calls may only appear in
`.cpp` files, never in a public header.

### 7.4 Naming inside `task_manager` and `Exec`

`task_manager` uses **PascalCase** throughout, with two exceptions and one clarification.

| Rule | Detail |
|---|---|
| PascalCase | types, functions, variables, parameters, members, type aliases, enum values, constants |
| Lower case | namespaces, directories, and the names stdexec's protocol requires (`connect`, `start`, `schedule`, `execute`, `query`, `get_env`, `get_completion_signatures`, `get_scheduler`) |
| `g_` prefix | file-scope statics and globals in an anonymous namespace — the only prefix in the module |
| No `m_`, no `_`, no trailing underscore | member names are bare nouns (`Head`, `Tail`, `Mtx`, `Executed`) |
| `Out` prefix | pointer parameters that are also outputs (`std::size_t* OutCount`) |
| `Rcvr_` | the receiver member of an operation state, and the **only** trailing underscore in the module |

Type-name suffixes:

| Meaning | Suffix | Example |
|---|---|---|
| Function pointer type | `Fn` | `using ExecuteFn = void(*)(WorkItem*) noexcept;` |
| Scheduler handle | `Scheduler` / `Handle` | `MainSchedulerHandle`, `TimedScheduler`, `PoolHandle` (the concrete `PoolScheduler` stays runtime-internal; `IoRaw()` exists only under `UTILPP_TEST_EXPOSE_POOL`) |
| Context | `Context` | `SerialContext` |
| Sender | `Sender` | `NextSender`, `AssertSender` |
| Operation state | `OpState` | `MainScheduler::...::OpState` |
| Receiver template parameter | `Rcvr` | `template <class Rcvr>` |
| Environment / attributes | `Attrs` | `MainScheduler::Attrs` |

**Namespace alias versus nested type — the one rule that bites.**

| Kind | Where it goes | Why |
|---|---|---|
| A `using` alias that appears in a function signature or return type | namespace scope (collected in `Runtime.h`) | An out-of-class member definition's return type is written *before* the function name and is **not** looked up in class scope, so `Runtime::SerialScheduler` fails to compile (`C2039`) while the unqualified `SerialScheduler` resolves |
| A `class`/`struct`/`enum` definition, or a type that needs the enclosing class's private access, or a type that belongs to a class | nested inside that class | Nested types are members and can reach the enclosing private state — `Runtime::Dtor`, `MainScheduler::WorkItem`, `Frame::NextSender`, `Diag::AssertSender` |

The bridge for a nested type that callers name often is a class-local definition plus a namespace-level
forwarding alias: `MainScheduler::Scheduler` ↔ `using MainSchedulerHandle = MainScheduler::Scheduler;`.

---

## 8. Coding conventions

* **Public/private split:** every subproject has `public/` and `private/` directories; only `public/` is
  installed and exported.
* **C++ standard:** `cxx_std_20` for most libraries; `cxx_std_23` for `task_manager`, `ipc_util`,
  `net_util`, `websocket_util`, `steam_util`; `simple_util` uses C23.
* **Export macros:** `<LIB>_API_EXPORTS` (shared) / `<LIB>_API_NODLL` (static) — see §4.
* **CMake:** every target is driven by `NewTargetSource()` / `AddSourceFolder(...)` /
  `AddTargetInclude(...)` / `AddTargetInstall(...)` from OCmakeUtil. The only hand-written
  `target_sources` in the whole tree is in `steam_msg`, which adds its `SteamDDL.sql`.
* **Naming:** `task_manager` and the `Exec` module use PascalCase with the exceptions listed in §7.4.
  The `simple_util*` family uses the `F` prefix for framework types (`FTimeRecorder`,
  `FDelayRecorder`, `FRateLimiter`); the `Exec` module deliberately does not use a type prefix.
* **Comments:** English, and they carry information the code does not — see §5.5 of
  `DEVELOPMENT_GUIDELINES.md`.

---

## 9. Landmines

### 9.1 `WIN32` is CMake-provided — see §5.3

The single most common confusion. `#ifdef WIN32` is true **only** inside a CMake build. Raw `cl.exe`
takes the POSIX branch and fails on `iconv.h`.

### 9.2 `simple_os_defs.h` includes `<Windows.h>` — include it FIRST

Because it is the `NOMINMAX` gate, the *order* of includes is semantically significant:

```cpp
#include <simple_os_defs.h>   // ← must come first
#include <d3d12.h>
```

Reversed, `minwindef.h` gets a chance to define `max`/`min` and consumer code breaks with
`C4003` (macro invoked with too few arguments) or `C2589` (`std::` followed by an expanded macro).

### 9.3 `simple_util` exports `NOMINMAX` publicly

`target_compile_definitions(... PUBLIC -DNOMINMAX)` is applied to all three `simple_util` variants
(`simple_util`, `simple_util_a`, `simple_util_obj`), so a consumer linking one of them inherits
`NOMINMAX` for every translation unit.

The propagation differs by target, which is easy to miss:

| Consumer links | Inherits `NOMINMAX`? | Why |
|---|---|---|
| `UTILPP::simple_util` (SHARED) | yes | the definition is `PUBLIC` on the target |
| `UTILPP::simple_utilpp` (SHARED) | **no** | it links `UTILPP::simple_util_include` (headers only) and `UTILPP::simple_utilpp_header` — neither defines it |
| `UTILPP::simple_utilpp_a` (STATIC) | **yes** | it links `UTILPP::simple_util_a`, which carries the `PUBLIC` definition |

Prefer including `simple_os_defs.h` explicitly. A `PUBLIC -DNOMINMAX` imposes a project-wide policy on
every consumer of the target, which hides include-order mistakes and denies the `min`/`max` macros to
code that legitimately wants them; `simple_os_defs.h` suppresses them only in the translation units that
actually pull it in.

Both Windows-SDK defining sites are guarded twice — `#ifndef NOMINMAX` *and* `#ifndef max` — so a
translation unit that genuinely wants the macros can still have them: include `<windows.h>` **without**
`simple_os_defs.h` first, or define `max`/`min` itself beforehand.

### 9.4 `simple_utilpp` (SHARED) embeds `simple_util` objects

```cmake
add_library(simple_utilpp SHARED ${SourceFiles} $<TARGET_OBJECTS:simple_util_obj>)
```

The DLL contains both the C++ and the C code. The static variant (`simple_utilpp_a`) instead links
`UTILPP::simple_util_a`. If you see duplicate-symbol or ODR problems when mixing the shared and static
variants in one binary, this embedding is the cause.

### 9.5 `crypto_lib_helper` may silently not exist

Its `CMakeLists.txt` wraps everything in `if(MbedTLS_FOUND OR OpenSSL_FOUND)`. If neither is available,
**the targets are not created at all** and any `target_link_libraries(... UTILPP::crypto_lib_helper)`
fails at configure time with an unknown-target error.

### 9.6 `rpc_parser` uses a different IDE folder

`set_target_properties(... FOLDER "specification")` — it shows up under "specification", not "utilpp",
in Visual Studio. Not a bug.

### 9.7 `UTILPP_GEN_CODE` is a first-time step (only with `UTILPP_ENABLE_NET=ON`)

`net_util` carries a CapnProto schema, `src/net_util/download-file.capnp`. Its generated sources are
**not** in the repository: at configure time `capnp compile` produces `download-file.capnp.h` and
`.c++` into `src/net_util/private/Downloader/`, and the hand-written `DownloaderImpl.cpp` includes the
generated header.

The option defaults to `OFF`, so a fresh checkout with `UTILPP_ENABLE_NET=ON` fails to compile with
`cannot open include file 'Downloader/download-file.capnp.h'` until you enable it for one configure:

```cmake
set(UTILPP_GEN_CODE ON CACHE BOOL "" FORCE)
```

The generated files are written into the **source tree**, so they are untracked artefacts: they survive
re-configures but disappear when the checkout is recreated (a fresh `FetchContent` clone, `git clean`,
…). Turn the option back on for that first configure.

`net_util` is the only subproject that generates code; nothing else is affected.

### 9.8 Debug postfix changes artefact names

`CMAKE_DEBUG_POSTFIX d` → `simple_utilppd.dll`, `simple_loggerd.dll`, `simple_utilppd.lib`. Scripts that
copy or load these by name must account for the suffix. The full target-to-artefact mapping is in §10.

### 9.9 The `Exec` runtime

| Landmine | Symptom | Cause |
|---|---|---|
| Cooperative cancellation | a cancelled task keeps running its synchronous code | `request_stop()` does not interrupt running code; long loops must poll the stop token |
| Scheduling-point misuse | `co_await sched.schedule()` appears to switch threads and does not | it is a scheduling point; the continuation continues where the await completed |
| Detached-task lifetime | a task outlives the runtime and crashes | `exec::start_detached` holds no operation state; always spawn through `Scope()` |
| Unhandled exception | the process terminates | an exception escaping a detached task calls `std::terminate`; the spawn layer installs `upon_error` |
| Shutdown deadlock | a coroutine waiting for a main-thread continuation never completes | the main scheduler is not pumped during shutdown; `Shutdown()` pumps while polling the scope-drained flag |
| Cross-DLL type leakage | ODR or link errors on template senders across module boundaries | public interfaces return concrete, copyable types; template functions stay inline in the header |

### 9.10 Not implemented in the Exec runtime

| Capability | State |
|---|---|
| Per-task cancellation handle | not implemented — cancellation currently shares the scope's global stop source |
| Per-item diagnostics | not implemented — no per-task timing attribution, only aggregate counters |
| Custom coroutine-frame allocator | not implemented — every `exec::task` allocates one frame on the heap |
| `exec::sequence_senders` for the frame signal | not used — `Frame` implements the multi-shot signal directly |
| Linux OS thread names | not implemented — `ThreadNaming` isolates the Windows path with `#ifdef _WIN32`, but the POSIX branch does not name threads |

---

## 10. What the build produces

utilpp's artefact names are **not** the target names. `CMAKE_DEBUG_POSTFIX d` is appended, and for the
static variants the postfix lands *after* the `_a` suffix — which trips people who expect
`simple_utilpp_a_d.lib`:

| CMake target | Debug artefacts | Release artefacts |
|---|---|---|
| `simple_util` (SHARED) | `simple_utild.lib`, `simple_utild.dll` | `simple_util.lib`, `simple_util.dll` |
| `simple_util_a` (STATIC) | `simple_util_ad.lib` | `simple_util_a.lib` |
| `simple_utilpp` (SHARED) | `simple_utilppd.lib`, `simple_utilppd.dll` | `simple_utilpp.lib`, `simple_utilpp.dll` |
| `simple_utilpp_a` (STATIC) | `simple_utilpp_ad.lib` | `simple_utilpp_a.lib` |
| `simple_logger` (SHARED) | `simple_loggerd.lib`, `simple_loggerd.dll` | `simple_logger.lib`, `simple_logger.dll` |
| `simple_logger_a` (STATIC) | `simple_logger_ad.lib` | `simple_logger_a.lib` |

The same pattern applies to `task_manager`, `memory_pool`, `rpc_parser`, `system_info_util` and
`windows_util`. Three details worth knowing:

* The SHARED variants also emit an **export file** (`simple_utilppd.exp`). The `.lib` next to it is the
  *import library* — that is the one a consumer links against; the `.dll` is what gets loaded at
  runtime.
* STATIC variants put their `.pdb` next to the `.lib` (`simple_utilpp_ad.pdb`); SHARED variants put
  theirs next to the `.dll` in `bin/`.
* `simple_util_obj` is an OBJECT library — it produces no file of its own; its objects are embedded
  into `simple_utilppd.dll` (§9.4).

`simple_util_header`, `simple_utilpp_header` and `simple_util_include` are INTERFACE libraries and
produce nothing at all.

### Checking what a consumer actually linked

CMake resolves `UTILPP::…` aliases at generate time, so the alias strings do **not** appear in the
generated project — the resolved `.lib` paths do:

```bat
grep -c "simple_utilppd.lib"  build64/<path-to-target>.vcxproj
grep -c "simple_loggerd.lib"  build64/<path-to-target>.vcxproj
```

For a Debug build both print `1`; a Release build links `simple_utilpp.lib` / `simple_logger.lib`.

### The CRT constraint

`simple_util` is a **C** library and `simple_utilpp` is C++, and both are compiled with whatever
`UTILPP_STATIC_CRT` selects. A consumer must use the same runtime. This is not a configure error — it
appears at link time as a runtime-library mismatch (`LNK2038`, `LNK4098`), or as a
`__declspec(dllimport)` error on a symbol that is really defined in the static library.


