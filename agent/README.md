# utilpp — Project Guide

C/C++ utility library for the sonkwo client. Windows-first (POSIX partially supported).
Every module builds a SHARED target and a `_a` STATIC twin; consumers link the `UTILPP::<name>` alias.

This guide is derived from the actual sources under `src/`. When code and prose disagree, code wins.

---

## 1. Identity & provenance

- CMake project `UTILPP` (`project(UTILPP VERSION ${VERSION})`).
- Repo: `https://github.com/wsw364321644/utilpp.git` (consumed by sonkwo via FetchContent).
- Consumed here from `build64/_deps/utilpp-src` — edit there, then commit in that repo.

### Directory layout

```
src/
  simple_util_header/   interface (platform defs)
  simple_util/          C layer  (simple_util / simple_util_a)
  simple_utilpp_header/ interface (C++ helpers)
  simple_utilpp/        C++ layer (simple_utilpp / simple_utilpp_a)
  simple_logger/        spdlog wrapper
  task_manager/         TWO runtimes: Task/ (Taskflow) and Exec/ (stdexec)
  rpc_parser/           JSON-RPC wire model + parser
  crypto_lib_helper/    crypto via OpenSSL/MbedTLS
  system_info_util/     machine/HW enumeration
  memory_pool/          arena allocator + JSON caches
  windows_util/         Windows-only helpers (WIN32)
  simple_hash/          zlib-gated hash helpers
  simple_archive/       libarchive-gated zip writer
  ipc_util/             child process + message/RPC channel (IPC)
  net_util/             HTTP + downloader (NET)
  websocket_util/       libwebsockets client (WEBSOCKET)
  steam_util/           Steam app/library/webapi (STEAM)
  steam_msg/            Steam login/IM client (STEAM+WEBSOCKET+NET)
  task_manager_tests/   Exec test carriers (BUILD_TESTS)
```

---

## 2. Build options (from root `CMakeLists.txt`)

| Option | Default | Effect |
|---|---|---|
| `UTILPP_STATIC_CRT` | OFF | `/MT` (`/MTd` Debug), `MultiThreaded[$<Debug>]` runtime, maps RelWithDebInfo/MinSizeRel→Release |
| `UTILPP_GIT_SSH` | OFF | FetchContent deps via SSH |
| `UTILPP_ENABLE_IPC` | OFF | build `ipc_util` (imports libuv; child `UTILPP_WITH_STATIC_LIBUV`) |
| `UTILPP_ENABLE_NET` | OFF | build `net_util` (imports CURL + CapnProto; child `UTILPP_WITH_STATIC_LIBCURL`) |
| `UTILPP_ENABLE_STEAM` | OFF | build `steam_util` (imports ValveFileVDF/absl/protobuf/re2/SteamLanguageParser/steamdatapp) |
| `UTILPP_ENABLE_WEBSOCKET` | OFF | build `websocket_util` (imports libwebsockets) |
| `UTILPP_ENABLE_ZLIB` | OFF | import zlib + build `simple_hash` |
| `UTILPP_ENABLE_CPUID` | OFF | import cpuid (system_info `HAS_CPUID`) |
| `UTILPP_ENABLE_ARCHIVE` | OFF | import LibArchive + build `simple_archive` (child `UTILPP_WITH_STATIC_LIBARCHIVE`, default ON) |
| `UTILPP_DISABLE_INSTALL` | OFF | skip `AddTargetInstall` |
| `UTILPP_GEN_CODE` | OFF | first-configure codegen flag — only `net_util` (capnp) reads it |
| `UTILPP_BUILD_TESTS` | OFF | build `task_manager_tests` (Exec carriers; imports sentry-native) |
| `UTILPP_EXEC_POOL` | `asio` | Exec pool backend: `asio` \| `static` (FATAL_ERROR otherwise) |
| `UTILPP_TEST_EXPOSE_POOL` | OFF | expose raw pool scheduler (positive-control repro only) |

Always-built (no gate): `simple_util_header`, `simple_util`, `simple_utilpp_header`, `simple_utilpp`, `simple_logger`, `task_manager`, `rpc_parser`, `system_info_util`, `memory_pool`, and `crypto_lib_helper` (added unconditionally but see §6 — it emits no targets unless OpenSSL/MbedTLS is found). `windows_util` is built whenever `WIN32`. `steam_msg` needs STEAM **and** WEBSOCKET **and** NET.

`CMAKE_DEBUG_POSTFIX` is `d`: Debug artefacts are `task_managerd.dll`, `simple_utilpp_ad.lib`, …

---

## 3. Dependency graph (link direction A→B = A depends on B)

```
  (external) spdlog, ctre, concurrentqueue, Taskflow, stdexec/asioexec,
             simdjson, RapidJSON, magic_enum, libcurl, capnp, libuv,
             libwebsockets, OpenSSL|MbedTLS, LibArchive, zlib, cpuid,
             ValveFileVDF, steamdatapp, jwt-cpp, SOCI, SQLite3

  simple_util_header            (interface)
        ^
  simple_util  (C, SHARED/STATIC)
        ^
  simple_utilpp_header          (interface; -> simple_util_header)
        ^
  simple_utilpp  (C++, -> simple_util)
        ^
  simple_logger  (-> simple_utilpp)
        ^
  task_manager   (-> simple_utilpp, simple_logger ; + stdexec/asioexec, Taskflow, concurrentqueue)
  rpc_parser     (-> simple_utilpp, simple_logger ; + RapidJSON)
  crypto_lib_helper (-> simple_utilpp ; + OpenSSL|MbedTLS)
  memory_pool    (-> simple_utilpp_header ; + simdjson, RapidJSON)
  system_info_util (-> simple_utilpp, simple_logger, memory_pool ; + magic_enum, RapidJSON, simdjson)
  windows_util   (WIN32; -> simple_utilpp)
  simple_hash    (ZLIB; -> zlib)
  simple_archive (ARCHIVE; -> simple_utilpp, LibArchive)
  ipc_util       (IPC; -> simple_utilpp, simple_logger, rpc_parser, libuv, RapidJSON)
  net_util       (NET; -> simple_utilpp, simple_logger, libcurl, capnp, concurrentqueue)
  websocket_util (WEBSOCKET; -> simple_utilpp, simple_logger, libwebsockets)
  steam_util     (STEAM; -> simple_utilpp, net_util?, windows_util?; + steamdatapp, ValveFileVDF, simdjson, RapidJSON)
  steam_msg      (STEAM+WS+NET; -> net_util, websocket_util, steam_util, simple_utilpp, simple_logger, crypto_lib_helper; + jwt-cpp, SOCI, SQLite3, zlib)
  task_manager_tests (BUILD_TESTS; -> task_manager)
```

Header-only INTERFACE targets `simple_util_header` / `simple_utilpp_header` are used by consumers that only need the platform gates / templates (and by `memory_pool`).

---

## 4. Target naming + export convention

- Each module defines `TARGET_NAME` twice: SHARED `${name}` and STATIC `${name}_a`, then `add_library(UTILPP::${TARGET_NAME} ALIAS ...)`.
- Export macros follow one tri-state pattern per module:

```c
// <name>_export_defs.h
#ifdef <NAME>_API_EXPORTS   // SHARED build, compiled in the DLL
  #define <NAME>_EXPORT __declspec(dllexport)
#elif <NAME>_API_NODLL     // STATIC build
  #define <NAME>_EXPORT
#else                       // consumer of the DLL
  #define <NAME>_EXPORT __declspec(dllimport)
#endif
```

| Module | SHARED define | STATIC define | export macro(s) |
|---|---|---|---|
| simple_util | `SIMPLE_UTIL_API_EXPORTS` | `SIMPLE_UTIL_API_NODLL` | `SIMPLE_UTIL_API`, `SIMPLE_UTIL_VALUE` (extern "C") |
| simple_utilpp | `SIMPLE_UTIL_API_EXPORTS` | `SIMPLE_UTIL_API_NODLL` | `SIMPLE_UTIL_EXPORT` (C++), `SIMPLE_UTIL_API` |
| simple_logger | `SIMPLE_LOGGER_API_EXPORTS` | `SIMPLE_LOGGER_API_NODLL` | `SIMPLE_LOGGER_EXPORT` |
| task_manager | `TASK_MANAGER_API_EXPORTS` | `TASK_MANAGER_API_NODLL` | `TASK_MANAGER_EXPORT` |
| rpc_parser | `RPC_PARSER_EXPORTS` | `RPC_PARSER_NODLL` | `RPC_PARSER_EXPORT` |
| crypto_lib_helper | `CRYPTO_LIB_HELPER_API_EXPORTS` | `CRYPTO_LIB_HELPER_API_NODLL` | `CRYPTO_LIB_HELPER_EXPORT`, `CRYPTO_LIB_HELPER_API` |
| memory_pool | `MEMORY_POOL_EXPORTS` | `MEMORY_POOL_NODLL` | `MEMORY_POOL_EXPORT` |
| system_info_util | `SYSTEM_INFO_API_EXPORTS` | `SYSTEM_INFO_API_NODLL` | `SYSTEM_INFO_EXPORT` |
| windows_util | `WINDOWS_UTIL_EXPORTS` | `WINDOWS_UTIL_NODLL` | `WINDOWS_UTIL_EXPORT`, `WINDOWS_UTIL_API` |
| simple_hash | `SIMPLE_HASH_API_EXPORTS` | `SIMPLE_HASH_API_NODLL` | `SIMPLE_HASH_EXPORT` |
| simple_archive | `SIMPLE_ARCHIVE_API_EXPORTS` | `SIMPLE_ARCHIVE_API_NODLL` | `SIMPLE_ARCHIVE_EXPORT` |
| ipc_util | `IPC_UTIL_EXPORTS` | `IPC_UTIL_NODLL` | `IPC_EXPORT`, `IPC_API` |
| net_util | `SIMPLE_NET_API_EXPORTS` | `SIMPLE_NET_API_NODLL` | `SIMPLE_NET_EXPORT` |
| websocket_util | `SIMPLE_NET_API_EXPORTS` | `SIMPLE_NET_API_NODLL` | `SIMPLE_NET_EXPORT` (same token as net_util) |
| steam_util | `STEAM_UTIL_API_EXPORTS` | `STEAM_UTIL_API_NODLL` | `STEAM_UTIL_EXPORT`, `STEAM_UTIL_API` |
| steam_msg | `STEAM_MSG_API_EXPORTS` | `STEAM_MSG_API_NODLL` | `STEAM_MSG_EXPORT`, `STEAM_MSG_API` (+ `ENABLE_STEAM_MSG`) |

`simple_util` additionally builds an OBJECT target `simple_util_obj` and an INTERFACE `simple_util_include`. `simple_utilpp` reuses `simple_util_obj` (see §9.4).

---

## 5. The `simple_util` family — the layer everything sits on

Four targets you must understand:

| Target | Kind | Role |
|---|---|---|
| `simple_util_header` | INTERFACE | platform gate + `#pragma`s only |
| `simple_util` | SHARED + `simple_util_a` STATIC | C layer, `extern "C"` |
| `simple_utilpp_header` | INTERFACE | header-only C++ templates (no .cpp) |
| `simple_utilpp` | SHARED + `simple_utilpp_a` STATIC | C++ layer (files, buffers, process, sync) |

### 5.1 `simple_util` — the C layer
`simple_export_defs.h` → `SIMPLE_UTIL_API` / `SIMPLE_UTIL_VALUE`.
- `endian_helper.h`: `htobe64/htobe32/htobe16` (Win32; otherwise pulls `<endian.h>`).
- `hex.h`: `bin_to_hex_length`, `hex_to_bin_length`, `to_upper_hex`, `to_lower_hex`, `hex_to_bin`.
- `os_info_helper.h`: `EOSCoreType`, `OSInfo_t`, `IsOS64Bit`, `IsProcess64Bit`, `GetOsInfo`, `GetMachineUUID`.
- `os_sock_helper.h`: Winsock include + `HOST_NAME_MAX` / POSIX `<unistd.h>`.
- `simple_math.h`: `CEIL_INTEGER(a,b)`.
- `simple_time.h`: `os_gettime_ns`, `timestamp_to_tm`.
- `simple_uuid.h`: `generate_uuid_128` (`UUID_128_BYTES 16`).
- `simple_value_storage.h`: **entirely commented out** — no active API.

### 5.2 `simple_utilpp` — the C++ layer
`simple_export_ppdefs.h` → `SIMPLE_UTIL_EXPORT`.
- Files/paths: `PathBuf.h` (`FPathBuf`), `RawFile.h` (`FRawFile`), `dir_definition.h` (Win32 `\\?\` prefix), `dir_util.h` (`DirUtil::` statics: Normalize/AbsolutePath/IsExist/CreateDir/Copy/IterateDirRecursively/CreateShortcut/...), `dir_util_ex.h` (`utilpp::DirUtilEx`: ACL + `GetVersionInfo`).
- Buffers: `CharBuffer.h` (`FCharBuffer`, rapidjson-style `Peek/Take/Put/Flush`, a thread singleton), `char_buffer_extension.h` (`LoadFileToCharBuffer`, `GenHexUUID`), `FileBackedBuffer.h` (`IFileBackedBuffer`, `NewFileBackedBuffer`).
- Time: `TimeRecorder.h` — see §5.5.
- OS/process: `simple_os_info.h` (env vars), `simple_os_process.h` (`get_pid`, `iterate_process`, `get_command_line`, `open_process`, `duplicate_handle`).
- Cross-process sync (named kernel objects, all return/accept `CommonHandle*`): `event_util.h` (`CreateProcEvent`/`WaitForProcEvent`/...), `mutex_util.h` (`CreateProcMutex`/`TryLockProcMutex`/...), `sm_util.h` (`CreateSharedMemory`/`MapSharedMemory`/...).
- Modules/loading: `dynamic_load_library.h` (`simple_dlopen/dlsym/dlclose`), `module_util.h` (`util_dll_path`, `util_exe_path`, `get_binary_type`), `dump_helper.h` (`SetCrashHandle`/`ClearCrashHandle`).
- Misc: `FilesystemMonitor.h` (`IFilesystemMonitor`, `GetFilesystemMonitor`), `ipc_error.h` (`EIPCError`), `SimpleValueStorage.h` (active value store).

`simple_utilpp_header` (INTERFACE) supplies the templates: `singleton.h`, `handle.h`, `std_ext.h`, `string_convert.h`, `delegate_macros.h`, `bit_vector.h`, `constant_hash.h`, `named_class_register.h`, `simple_error.h`, `uri.h`, `SimpleIPAddress.h`, and the `*_def.h` enums (`EDataOp`, `EDeploymentStage`, `EArchitecture`, `E2FAType`, `ECommonUsedError`, `ESimpleExitCode`), plus `DebugWait.h` / `FunctionExitHelper.h`.

### 5.3 `simple_os_defs.h` — the platform gate (READ FIRST)

`WIN32` is defined by CMake on Windows. This header is the single switch:
- `WIN32`: `NOMINMAX` + `WIN32_LEAN_AND_MEAN` + `<Windows.h>`, `F_HANDLE = HANDLE`, `pid_t = DWORD`, `MAX_COMMAND_LINE_LEHGTH = 0x7fff`, POSIX file flags mapped to `CREATE_*`.
- else: `<fcntl.h> <errno.h> <iconv.h> <signal.h> ...`, `F_HANDLE = int`, flags map to `O_*`.
- Common: `fnmalloc`/`fnfree`; error codes `ERR_SUCCESS(0)`, `ERR_FAILED(-1)`, `ERR_ARGUMENT(-2)`, `ERR_FILE(-3)`, `ERR_METAPARSE(-4)`, `ERR_PENDING(-5)`; open-flag macros `UTIL_CREATE_ALWAYS / UTIL_CREATE_NEW / UTIL_OPEN_ALWAYS / UTIL_OPEN_EXISTING / UTIL_TRUNCATE_EXISTING`.

Because it includes `<Windows.h>`, include it (or a header that does) FIRST in any TU that also uses stdexec — see §9.1/§9.2/§9.3.

### 5.4 `string_convert.h` — exact spellings

UTF helpers (free functions, global namespace): `GetStringLength`/`GetU8StringLength`/`GetStringLengthW`/`GetU16StringLength`; `U8ToU16Buf`/`U16ToU8Buf`; `U8ToU16`/`U16ToU8` (template, with `std::u8string_view`/`std::u16string_view` overloads); `U8ToU32`/`U32ToU8`; `Convert*View` family (`ConvertStringToU8View`, `ConvertU8ViewToString`, `ConvertWViewToU16View`, ...); `StrCopy`; `ConvertSpanToView`; `GetLastLine`.

### 5.5 `TimeRecorder.h` — measuring vs pacing

Three classes:
- `FTimeRecorder` — measures only: `std::chrono::steady_clock::duration Tick()` (advances + returns since-last), `GetDeltaSec()` (float), `GetDelta<T>()`, `GetDeltaToNow<T>()`, `GetTotalTime<T>()`, `Reset()`.
- `FRateLimiter` — paces a loop to a target rate AND reports real elapsed: `explicit FRateLimiter(steady_clock::duration Period)`, `float Tick()` (real seconds since last), `NextTick()` (next deadline; advances schedule), `Wait()` (sleep until next; overrun does NOT queue catch-up), `GetPeriod()`, `SetPeriod()`.
- `FDelayRecorder` — one-shot delayed callback: `SetDelay(duration, delegate)`, `Tick()`, `Tick(float)`, `GetDelay()`, `Clear()`.

`FRateLimiter` is the correct tool for a **blocking frame loop on one thread** (e.g. `Runtime::Run`). The Exec pool frames and `LastTime` do NOT use it — they use the async timer and atomic timestamps (see §7.2).

---

## 6. All subprojects (module index)

### simple_logger (always) — `SIMPLE_LOGGER_EXPORT`
Wraps spdlog. `LoggerHelper.h`: level/sink structs `BaseLoggerInfo_t`/`StdoutLoggerInfo_t`/`MSVCLoggerInfo_t`/`FileLoggerInfo_t`/`RotatingLoggerInfo_t`, `LoggerSetting_t`; `FLoggerWrapper` (trace/debug/info/warn/error/critical, set_level, log(source_loc,...), flush); `SIMPLE_LOGGER_EXPORT` create/configure helpers. Consumer macro: `SIMPLELOG_LOGGER_*` (info/warn/error/...).

### rpc_parser (always) — `RPC_PARSER_EXPORT`
Global namespace. JSON-RPC wire model: `RPCRequest`/`RPCResponse` (`IRPCSerializable::ToBytes`), `IRPCPaser` (`ParseResult = variant<ERPCParseError, shared_ptr<RPCRequest>, shared_ptr<RPCResponse>>`), `EJsonRPCError` + `ToString`, concrete `JsonRPCRequest`/`JsonRPCResponse`/`JRPCPaser` (`static bool Init()`, `Parse`, `StaticParse`, `ToByte`). Note legacy spellings kept: `IRPCPaser`, `IsValiad()`. Links RapidJSON.

### crypto_lib_helper — `CRYPTO_LIB_HELPER_EXPORT`/`_API`
`add_subdirectory` runs unconditionally, but the whole `CMakeLists` is wrapped in `if(MbedTLS_FOUND OR OpenSSL_FOUND)`; otherwise **zero targets** are emitted. All C++ free functions, `std::span`/`FCharBuffer`, handles are `CommonHandlePtr_t`.
- aes: `CryptoLibAESEncryptBegin/DecryptBegin(key,iv)`, `...Update(handle,src,buf)`, `...Final(handle,buf)`, `CryptoLibAESRelease`.
- base64: `crypto_lib_base64_encode/decode` (extern "C"), `CryptoLibBase64Encode/Decode(span, FCharBuffer&)`.
- md5: `CryptoLibMD5Begin/Reset/Update/Digest/Release`.
- sha: `CryptoLibSHA256Begin/Reset/Update/Digest/Release` (`MAX_SHA512_BYTE_SIZE 64`).
- rsa: `CryptoLibRSAGetKey(FCryptoLibBinParams)`, `CryptoLibRSAEncrypt`.
- types: `FCryptoLibBinParams`, `ECryptoParamType{BINARY,HEX,BASE64}`, `ECryptoType{RSA}`.
- `crypto_lib_hex.h` is **empty** (no public hex API here; use `simple_util` `hex.h`).

### memory_pool (always) — `MEMORY_POOL_EXPORT`
- `ArenaMemoryPool(void* scratch,size_t scratchSize,size_t heapChunkSize=65536)`: `Malloc/Realloc/Free/Clear`; `GetThreadArenaMemoryPool()`.
- `utilpp::GetStringRef(string_view|u8string_view)`; `RapidJsonAllocatorAdapter` (arena-backed); `DocumentType` = `GenericDocument<UTF8<>,RapidJsonAllocatorAdapter>`.
- `SimdjsonGetResult` / `SimdjsonGetResultWithDefault`.

### system_info_util (always) — `SYSTEM_INFO_EXPORT`, namespace `utilpp`
`GetSysInfo/SystemInfo_t` (CPU/OS/BIOS/mem/disk/display/video), `GetMemStatus`, `GetDiskInfos`, `GetOsInfo`, `GetCpuInfo`, `GetDisplayInfos`, `GetBIOSInfo`, `GetVideoControllerInfos`, `SysInfoToString`/`StringToSysInfo`. `E_DRIVE_*`, `ESIMDFeature`. cpuid behind `HAS_CPUID`.

### windows_util (WIN32 only) — `WINDOWS_UTIL_EXPORT`/`_API`
- `WindowsResourceManager.h`: `FWindowsResourceBitmap`, `FWindowsResourceManager::LoadBitmapFromResourceA`.
- `pe_helper.h`: `GetDosHeader/GetNtHeader/GetFileHeader/GetOptHeader/GetSecByName/FindSecByVirtualAddress/AddSec/FixStub/get_peb/EnumExportedFunctions*`.
- `service_helper.h`: `DoInstallSvc/DoStartSvc/DoStopSvc/DoQuerySvc/DoUpdateSvcDacl/DoDisableSvc/DoEnableSvc/DoDeleteSvc/IsServiceExist/IsServiceRunning`.
- `windows_helper.h`: window/process introspection (`is_uwp_window`, `find_main_window`, `get_process_module*`, `get_window_exe/title/class`, ...). Keep legacy spellings.

### simple_hash (ZLIB) — `SIMPLE_HASH_EXPORT`
`FRollingAdler32` (`Init(data,window)`, `Roll(out,in)`, `Get()`, `GetComponent()`, `Reset()`).

### simple_archive (ARCHIVE) — `SIMPLE_ARCHIVE_EXPORT`
`FArchiveWriteHelper::ArchiveFolder(dir[,archivePath], ec)`, `AddExcludeFile`, `ClearExcludeFiles`.

### ipc_util (IPC) — `IPC_EXPORT`/`IPC_API`
libuv-backed. Global namespace.
- `ChildProcessManager.h`: `SpawnData_t`; `IChildProcessManager::GetSingleton()` — `SpawnProcess`, `SpawnDetachProcess`, `RegisterOnRead/OnExit`, `CheckIsFinished`, `Tick`, `Run`.
- `RPC/MessageFactory.h`: `NewMessageServer/Client(MessageSetting_t{EMessageFoundation::LIBUV})`.
- `RPC/message_common.h`: `IMessageSession`/`IMessageClient`(`Connect(type,url,cb)`,`Tick`)/`IMessageServer`(`OpenServer`,`Tick`,`Run`,`Stop`); `EMessageConnectionType{TCP,IPC,UDP}`, states.
- `RPC/message_processer.h`: `IMessageProcesser`/`FMessageProcesser` — `ChangePolicy(channel,EMessagePolicy)`, `SendContent(...)`, `OnPacketRecv`; `MessagePacket_t`.
- `RPC/rpc_interface.h`, `rpc_processer.h`, `jrpc_interface.h`, `jrpc_command.h`: `IRPCProcesser`/`FJRPCProcesser`, `IGroupRPC`/`IGroupJRPC`, `RPCHandle_t`, and the **macro codegen** family `REGISTER_RPC_API*`, `DECLARE_REQUEST_RPC*/DECLARE_RESPONSE_RPC*` (1..6 params), `DEFINE_JRPC_OVERRIDE_FUNCTION`. `JRPCCommandAPI` (HeartBeat, SetChannel).

### net_util (NET) — `SIMPLE_NET_EXPORT` (needs `UTILPP_GEN_CODE` once for capnp)
Global namespace except `HttpAwait.h`.
- `HTTP/IHttpRequest.h`: `IHttpBase` → `IHttpRequest` (builder: `SetVerb/URL/Host/Path/Query/Header/MimePart/Range`, `ProcessRequest`, delegates `OnProcessRequestComplete/OnRequestProgress/OnHttpThreadRespContentReceive`, `CancelRequest`, `GetStatus`, `Tick`), `IHttpResponse`. `EHttpRequestStatus`.
- `HTTP/HttpManager.h`: `IHttpManager` (`TNamedClassRegister`): `NewRequest`, `ProcessRequest`, `Tick`, `TickNetwork`, `GetDefaultUserAgent`; `CURL_HTTP_MANAGER_NAME`.
- `HTTP/HttpAwait.h` (`utilpp`): coroutine senders `HttpRequest(verb,url)` / `HttpGet(url)` → `HttpResult{bConnected,ResponseCode,Body}`; completion runs on the main thread inside `IHttpManager::Tick`. Requires linking `task_manager` + stdexec.
- `Downloader/Downloader.h` + `DownloaderDef.h`: `IDownloader::Instance()` — `AddTask(url, buf|path)`, `RemoveTask`, `GetTaskStatus/Info`, `Register{DownloadProgress,DownloadFinished,GetFileInfo}Delegate`, `Tick/TickIO`; `EDownloadCode`, `DownloadTaskHandle`.
- Requires calling `IHttpManager::Tick(dt)` + `TickNetwork(dt)` from the host.

### websocket_util (WEBSOCKET) — `SIMPLE_NET_EXPORT` (same macro token as net_util)
`IWebsocketEndpoint` → `IWebsocketClient` (`IsConnected`, `SetHost/SetPath`, `SendData`, events `OnConnected/OnDisconnected/OnReceived`). `IWebsocketConnectionManager` (`CreateClient/Connect/Disconnect/Tick`, `GetWebsocketConnectionManagerSingleton`, `LWS_MANAGER_NAME`).

### steam_util (STEAM) — `STEAM_UTIL_EXPORT`/`STEAM_UTIL_API`
`SteamID.h` (`FSteamID` over `TBitVector<64>`), `SteamTypes.h` (`FSteamGlobalID`), `SteamClientDefinition.h` (`ESteamClientError/AuthSessionStatus/LogStatus/AuthSessionGuardType`), `steam_application_info.h` (`IsSteamClientInstalled/Started`, `GetSteamClientPath`, `SteamBrowserProtocol*`, `GetSteamKeysFromText`), `steam_web_api_util.h` (`utilpp`, guarded `#ifdef STEAM_UTIL_HAS_NET`: `SteamRegisterKey`, `GetCMListForConnect`, `SetSteamProxy`), `SteamLocalCacheHelper.h` (`ISteamLocalCacheHelper`, library-cache monitor).

### steam_msg (STEAM+WEBSOCKET+NET) — `STEAM_MSG_EXPORT`/`STEAM_MSG_API`
`SteamMsg/SteamClient.h`: `IFakeSteamClient` (`Init(wsManager, httpManager, ec)`, `Login`, `SendSteamGuardCode`, `RegisterKey`, `Disconnect`, `Tick`, login/auth status getters, events `OnConnected/OnDisconnected/OnLogin/OnLogout/OnWaitConfirmation`), `GetFakeSteamClientSingleton()`. Build embeds `SteamDDL.sql` via `configure_file` → `generated/SteamMsg/SteamDDl.h` (runs every configure, not `UTILPP_GEN_CODE`).

### task_manager_tests (BUILD_TESTS)
`main.cpp` — the `exec_smoke` carrier (mode 1..14) + `sched_stress.cpp` — `exec_sched`; `RunGuarded.ps1` (assert dialog/hang sampling); `SentryCrash.h`. Links `task_manager`.

---

## 7. The `task_manager` module — TWO runtimes

`task_manager` ships two distinct systems. Do not mix them.

### 7.1 The Task/ runtime (Taskflow-based)

`public/Task/`, namespace global, `TASK_MANAGER_EXPORT`.
- `TaskManager.h`: `GetTaskManagerSingleton()` → `ITaskManager`: `NewWorkflow/ReleaseWorkflow/GetMainThread/Run/Tick/Stop`, `AddTask(→ future)`, `AddTaskNoReturn`, `AddTick(TTickTask)`, `AddTimer(TTimerTask, repeat_ns, timeout_ns)`, `AddCancelableTask(FCancelableTaskBase*)`, `RemoveTask`. Handles `WorkflowHandle_t`/`CommonTaskHandle_t` (both `: CommonHandle32_t`). `DEFAULT_REPEAT_TIME = 1s/60`.
- `FCancelableTaskBase` (`Tick(float)`, `OnStop`, `Finalize`, `Reset`, `Init`), `FCancelableTaskBase`; `TaskCounter.h` `FTaskSlotCounter<R>` (parallel future slots).
- `TaskChainManager.h`: `FTaskChainManager` + `FTaskChainBuilder` (fluent `.Then(fn, workflow).Seal()`); `TaskChain.h` node types.
- Concrete impls under `private/Task/` (`TaskManagerBase`, `TaskFlowTaskManager`, `TBBTaskManager`).

This is the older imperative/workflow system. New async code should use §7.2.

### 7.2 The `Exec` runtime (stdexec-based)

`public/Exec/{Runtime.h, Task.h, Frame.h, MainScheduler.h, Diag.h, CallbackSender.h}`, namespace `utilpp`. A process-wide singleton `Runtime` reached by `utilpp::RT()`. It owns execution contexts and a structured-concurrency task scope; it is an execution-runtime, not a task DSL.

#### 7.2.1 What it owns vs borrows

Owns (created in `Init`, released in `Shutdown`): two thread pools (Io, Cpu), a timer context, a main scheduler (run-loop), the async task scope, the frame objects, `Diag`, named serial streams.
Borrows (from stdexec/exec, header-only, instantiated per module): senders, `exec::task`, `exec::async_scope`, `exec::static_thread_pool`/`exec::asio::asio_thread_pool`, `exec::timed_thread_context`, `exec::single_thread_context`.

#### 7.2.2 Lifecycle

```cpp
utilpp::RuntimeConfig Cfg;               // see fields below
utilpp::RT().Init(Cfg);                  // main thread, once; binds this thread as main
// frame loop (either host-driven, or):
utilpp::Runtime::Run();                  // built-in loop, see below
// ... on shutdown:
utilpp::Runtime::RequestShutDown();      // from any thread: makes Run() exit
// Run() then calls Shutdown(); or call Shutdown() directly if you drive Tick yourself
```

- `Runtime::Init(cfg)` — returns `*this`; idempotent-guarded by assert.
- `Runtime::Get()` / `RT()` — singleton; valid before `Init` (unstarted), use `Runtime::IsInitialized()`.
- `Runtime::Tick(dtSeconds)` — advance the MAIN frame + pump main work (host calls it per frame).
- `Runtime::Run()` — built-in frame loop: uses `::FRateLimiter` (simple_utilpp) to pace to `Cfg.FpsTarget`, calls `Tick(dt)` each iteration, exits when `State != Running`, then calls `Shutdown()`.
- `Runtime::RequestShutDown()` — atomically promote `State` Running→Requested (any thread). Stops `Run()`; does not tear down.
- `Runtime::Shutdown()` — the full ordered teardown (§7.2.5). Promotes `State` to `Started` via exchange; only the thread performing that transition runs it (exactly once, safe across threads and against a prior `RequestShutDown`).

Config (`RuntimeConfig`): `IoThreads` (default 4), `CpuThreads` (0 = hardware_concurrency), `NameThreads` (true), `ThreadNamePrefix` (L"utilpp"), `MainPumpBudget` (4ms), `IoFramePeriod`/`CpuFramePeriod` (5ms), `FpsTarget` (60; 0→60), `PoolParams`. There is no shutdown timeout: `Shutdown()` waits until truly drained (§7.2.5).

#### 7.2.3 Execution resources

`RT().Io()` / `RT().Cpu()` return `PoolHandle` — an erased scheduler, NOT the pool's own scheduler type. `PoolHandle::schedule()` enqueues through `Runtime::PoolBegin` compiled in the DLL, so `exec::static_thread_pool`/`asio_thread_pool` never appears in a consumer. This is the fix for the `/MT` checked-iterator fault: two modules must not walk one pool's internal vectors under two CRTs (§9). `PoolHandle` models `stdexec::scheduler` (its `PoolSender::get_env` advertises `get_completion_scheduler<set_value_t> == PoolHandle`, kept for parity with every other stdexec scheduler sender even though this stdexec's `scheduler` concept does not require it).
`RT().Main()` → `MainSchedulerHandle` (§7.2.4). `RT().Timer()` → `TimedScheduler` (`schedule_after`/`schedule_at`). `RT().Serial(name)` → `SerialHandle` (§7.2.4). `RT().PoolThreads(kind)`, `RT().Scope()`, `RT().Diag()`.

`UTILPP_TEST_EXPOSE_POOL=ON` adds `IoRaw()/CpuRaw()` returning the concrete scheduler — **positive control only** (reproduces the cross-module fault).

#### 7.2.4 MainScheduler, Serial, Frame

- `MainScheduler` (`MainScheduler.h`) — a non-blocking run-loop drained by `Tick`/`Run`. `Main()` hands out `MainSchedulerHandle` (a scheduler); continuations scheduled on it run when the host pumps. `PumpFor(budget)` drains within a budget.
- `SerialHandle` — shared ownership of a named single-thread stream (`exec::single_thread_context`). Same name ⇒ strictly ordered execution. Owns nothing across the module boundary (opaque `SerialNode*`, refcounted by exported `SerialAddRef/Release`). `RT().ReleaseSerial(name)` drops the registry ref; the context lives until the last handle goes.
- `Frame` (`Frame.h`) — per-frame signal, one of the two coexisting wake paths:
  - `co_await RT().Frame().Next()` — readable coroutine wake (main frame). On shutdown, waiters wake with `set_stopped`.
  - `AddCallback(noexcept void(float)) -> id` — zero-allocation per-frame hot path (the `float` is delta seconds). `RemoveCallback(id)`, `SetCallbackEnabled(id,bool)`. The callback must be `noexcept` (compile-checked); throw-capable work belongs in a task/Post.

#### 7.2.5 Ordered shutdown — two paths

**`Shutdown()` (supported; app calls it while `main` and the pools are alive):**
1. Producers quiesced: `WaitProducersIdle()` (see below).
2. Frames stopped.
3. `TaskScope->request_stop()`, then pump `when_empty` until the scope drains (unbounded).
4. Driver bodies finished: `WaitForDriversToIdle()` (unbounded; safe because once frames stop, each hop body returns at `IsStopped()||State!=Running` before running any callback).
5. **Caller groups drained**: every registered group `request_stop()` + `sync_wait(on_empty())` before the pools go (§7.2.5 groups below).
6. Timer thread joined, then pools destroyed.

**`~Runtime()` (unsupported "never called Shutdown()"): does NOT wait or join.** By static-destruction time `ExitProcess` has already terminated every other thread (debugger-verified `liveThreads==1`), so no completion can ever run — waiting is pointless and a thread-joining destructor could block. It sets `State`, stops frames (releases thread-independent work), and **deliberately leaks** pools/timer/scope/serials (the singleton itself is leaked, so any still-held reference stays valid; the OS reclaims at exit).

The producer barrier: `Post`/`PoolBegin`/`SpawnInto` do `State != Running` checks with a seq_cst handshake (`ActiveProducers`) so teardown never frees `TaskScope`/pools under a producer that passed its guard (the UAF that a concurrent Post×Shutdown stress found). Hence callers may keep calling `RT().Io()` after shutdown: they simply get `set_stopped`.

#### 7.2.6 Programming model

- Coroutine: `utilpp::Task<T>` = `exec::basic_task<T, inline_task_context<T>>` — does NOT stick to a scheduler; after each await you continue on the completing thread. Move explicitly with `RT().Switch(FrameKind)`, `stdexec::starts_on/continues_on`.
- Start work: `utilpp::Spawn(sndr, ctx)` (fire-and-forget, tracked by `RT().Scope()`, exceptions logged not terminated), `SpawnOn/Main/Io/Cpu`, `SpawnFuture` (awaitable, cancellable, propagates), `Delay(dur)`/`DelayUntil(tp)` (complete on the timer thread), `WhenIdle(sndr)` (drain observer, debug/test only).
- `stdexec::on(sched, sndr)` is **not awaitable** from a `utilpp::Task` (no-affinity context has no start-scheduler); use `starts_on`/`continues_on`.
- Pipelines: senders (`when_all`, `then`, `bulk`) over the erased handles behave as with concrete schedulers.

#### 7.2.7 Caller-managed task groups (`SpawnInto`)

Beyond the global scope, a caller can cancel a *subset* of work with its own scope:

```cpp
utilpp::AsyncScope grp;                       // caller-owned exec::async_scope
utilpp::RT().SpawnInto(grp, task, "ctx");     // spawn into grp
grp.request_stop();                           // cancel just this group (at hop boundaries)
// ... Shutdown() drains grp before the pools go.
```

`SpawnInto` is a header template, so `grp.spawn(...)` and its op-state new/delete stay in the **caller's `/MT` heap**. Registration (`RegisterGroup`) is dedup-by-pointer; a group auto-unregisters once it confirms empty (via a self-re-arming `on_empty` watcher) and re-registers on the next spawn (reuse). `Shutdown` drains still-registered groups (request_stop + `sync_wait(on_empty)`) before freeing pools, while workers are alive. `exec::async_scope`'s internal `std::mutex`/`on_empty` are process-level (verified: MSVC `std::mutex` wraps an SRWLOCK, `condition_variable` a CONDITION_VARIABLE), so cross-module use under `/MT` is safe.

#### 7.2.8 Diagnostics (`Diag`)

`RT().Diag()` — `Snapshot()` (`DiagStats`), `FrameBudgetMs()/SetFrameBudgetMs()`, counters `RecordSpawned/Failed/Stopped/PumpBudgetExceeded/Frame`, `BindCurrentThread(name)`.

#### 7.2.9 `CallbackSender` (`CallbackSender.h`)

Bridges a completion-callback API into a sender: `MakeCallbackSender<Value, Error>()` → `{ sender, set_value, set_exception }`, `+`-composed with cancellation. Used by `net_util::HttpAwait`. The receiver env carries the scope stop token.

### 7.3 stdexec / exec facts relied on

- `exec::static_thread_pool`/`asio_thread_pool` do not expose a "pending count"; per-thread queues + stealing make "how many are left" ill-defined → drain is by handshake, not by asking the pool.
- `request_stop()` on a pool makes a worker return only when its queue is empty → queued work is dropped, not run → never use pool `request_stop` as the drain step.
- `exec::schedule_after/schedule_at` require the timer scheduler's exact duration type (`steady_clock::duration`).
- `exec::async_scope`: `spawn` allocates an op-state (new/delete in the calling module, self-freed via a captured deleter) and injects its stop token into the receiver env; `on_empty()`/`when_empty()` complete on the last-op-done transition (the observer is not itself counted); `request_stop()` broadcasts to everything spawned into it.

### 7.4 Naming inside Exec

`RT()`, `Runtime`, `RuntimeConfig`, `Task`, `Spawn*`, `Frame`, `PoolHandle`, `SerialHandle`, `MainSchedulerHandle`, `Diag`. Exec does NOT use the `F`/`E`/`T` prefixes used by `simple_utilpp`; it follows the stdexec style + the project's PascalCase methods.

---

## 8. Coding conventions

- C++20/23 per module (`cxx_std_20`/`cxx_std_23`). Methods PascalCase; enums `E*`, interfaces `I*`, most value/RAII classes `F*`, templates `T*`.
- UTF-8 is the interchange encoding (`std::u8string_view`); convert via `string_convert.h`.
- Prefer the repo's existing facilities (`FRateLimiter`, `FPathBuf`, `FCharBuffer`, `exec::async_scope` for groups) over re-implementing.
- Every module: SHARED + `_a` STATIC, alias `UTILPP::<name>`, one export macro (tri-state).
- Comments: English; describe function/design/data-flow/lifecycle/cancellation contracts only; no "why this design", no self-evident annotations.

---

## 9. Landmines

### 9.1 `WIN32` is CMake-provided
Guard Windows code with `#ifdef WIN32` (as `simple_os_defs.h` does), not `_WIN32` alone, and let the gate header pull the platform headers.

### 9.2 `simple_os_defs.h` includes `<Windows.h>` — include it FIRST
Any TU using stdexec must get `NOMINMAX` before stdexec pulls Windows headers. Include the utilpp platform header first.

### 9.3 `simple_util` exports `NOMINMAX`
Downstream must not rely on `min`/`max` macros; the gate already defines `NOMINMAX`. `max`-style MSVC macros can still break `std::numeric_limits::max()`/`time_point::max()` — parenthesize or avoid.

### 9.4 `simple_utilpp` embeds `simple_util` objects
`simple_utilpp` reuses `simple_util_obj`. Under `/MT` that is one static CRT's globals; a consumer with its own `/MT` heap crossing the boundary is a corruption source — keep per-module allocation/deallocation in one module (the reason `PoolHandle`, `Frame` `ErasedCallback`, and `SerialHandle` erase their cross-boundary types).

### 9.5 `crypto_lib_helper` may emit no targets
It is added unconditionally but defines targets only if OpenSSL or MbedTLS is found. Guard `find_package(UTILPP ... COMPONENTS crypto_lib_helper)` consumers / `if(TARGET UTILPP::crypto_lib_helper)`.

### 9.6 `rpc_parser` lives in IDE folder `specification`
Not its module name.

### 9.7 `UTILPP_GEN_CODE` is first-configure only (net)
`net_util` compiles `download-file.capnp` → `private/Downloader/download-file.capnp.{h,c++}` (committed). Re-run only when the schema changes. `steam_msg` embeds `SteamDDL.h` every configure (not `UTILPP_GEN_CODE`).

### 9.8 Debug postfix changes names
`CMAKE_DEBUG_POSTFIX=d` → link/import names differ between Debug and Release.

### 9.9 Exec teardown contract
Call `Runtime::Shutdown()` (or run `Run()` which calls it) **before `main` returns**. `~Runtime()` cannot drain: `ExitProcess` has already killed the worker threads (verified `liveThreads==1` during static destruction), so it only stops frames and leaks the threaded resources; an infinite wait there would never complete.

### 9.10 Not implemented / not supported in Exec
- No resume-after-cancel: `request_stop`/`stop_when` are terminal cooperative stops; nothing interrupts running code — steps must poll the token at hop boundaries.
- No per-spawn cancel handle for the global `Spawn` (scope is aggregate); use `SpawnInto(group)` for subset cancellation, `SpawnFuture` for a single awaitable/cancellable handle.
- `stdexec::on(...)` is not awaitable from a `utilpp::Task`.
- Exec groups are drained only by `Shutdown()`; `~Runtime` does not drain groups.

---

## 10. What the build produces

Per module: `<name>` (DLL, `<name>d.dll` in Debug) + `<name>_a` (static, `<name>_ad.lib`), headers under `src/<name>/public`, alias `UTILPP::<name>` / `UTILPP::<name>_a`. With `UTILPP_DISABLE_INSTALL` the export/install step is skipped (the sonkwo client builds utilpp in-tree via FetchContent).

### Checking what a consumer actually linked
Inspect the consumer's CMake cache / imported targets; the runtime vs static choice is `UTILPP_STATIC_CRT` plus which alias (`<name>` vs `<name>_a`) is referenced.

### The CRT constraint
This is the recurring source of "impossible" crashes: under `/MT` each module has its **own** CRT heap and its **own** copy of every CRT-global (including debug-heap and iterator-chain locks). A container or handle type that is constructed in one module and freed/iterated in another is corrupt unless the type is erased so the new/delete pair lives in one module. That single rule explains: `PoolHandle`, `Frame::ErasedCallback`, `SerialHandle`, `FRateLimiter` op-states via header templates, and the `simple_util`/`simple_utilpp` export boundaries.
