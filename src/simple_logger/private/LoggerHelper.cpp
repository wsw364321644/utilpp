#include "LoggerHelper.h"
#include <PathBuf.h>
#include <FunctionExitHelper.h>

#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/msvc_sink.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/async.h>
#include <module_util.h>
#include <mutex>
#include <variant>
#include <filesystem>
#include <format>
static std::mutex CreateLoggerMtx;



template <typename T, 
    typename std::enable_if<std::is_same<typename std::decay<T>::type, std::filesystem::path>::value>::type* = nullptr>
spdlog::sink_ptr GetSamePathSink(T&& path) {
    spdlog::sink_ptr psink;
    spdlog::details::registry::instance().apply_all(
        [&path, &psink](const std::shared_ptr<spdlog::logger> itr) {
            auto sinks = itr->sinks();
            for (auto& sinkitr : sinks) {
                auto pRotateSink = std::dynamic_pointer_cast<spdlog::sinks::rotating_file_sink_mt>(sinkitr);
                if (pRotateSink) {
                    if (std::filesystem::path(pRotateSink->filename()) == path) {
                        psink = sinkitr;
                        return;
                    }
                }
            }
        }
    );
    return psink;
}

std::shared_ptr<FLoggerWrapper> InternalCreateAsyncLogger(const LoggerSetting_t& setting)
{
    std::unique_lock lock(CreateLoggerMtx);
    auto logger = spdlog::get(setting.Name);
    if (logger)
    {
        return std::make_shared<FLoggerWrapper>(logger);
    }
    if (!spdlog::thread_pool()) {
        spdlog::init_thread_pool(8192, 1);
    }
    std::vector<spdlog::sink_ptr> sinks;
    for (auto& pinfo : setting.Infos) {
        auto& ptr=sinks.emplace_back();
        FunctionExitHelper_t guard(
            [&pinfo, &ptr]() {
                ptr->set_level(pinfo->SinkLevel);
            }
        );
        auto pStdoutLoggerInfo= std::dynamic_pointer_cast<StdoutLoggerInfo_t>(pinfo);
        if (pStdoutLoggerInfo) {
            ptr=std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
            continue;
        }
        #if defined(_WIN32)
        auto pMSVCLoggerInfo = std::dynamic_pointer_cast<MSVCLoggerInfo_t>(pinfo);
        if (pMSVCLoggerInfo) {
            ptr=std::make_shared<spdlog::sinks::msvc_sink_mt>();
            continue;
        }
        #endif
        auto pRotatingLoggerInfo = std::dynamic_pointer_cast<RotatingLoggerInfo_t>(pinfo);
        if (pRotatingLoggerInfo) {
            std::filesystem::path p(pRotatingLoggerInfo->FilePath);
            if (!p.has_filename()) {
                continue;
            }
            auto pSamePathSink=GetSamePathSink(std::filesystem::path(pRotatingLoggerInfo->FilePath));
            if (pSamePathSink) {
                ptr=pSamePathSink;
            }
            else {
                ptr=std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                    pRotatingLoggerInfo->FilePath, pRotatingLoggerInfo->FileSize, pRotatingLoggerInfo->FileNum, pRotatingLoggerInfo->RotateOnOpen);
            }
            continue;
        }
        assert(0);
    }

    logger = std::make_shared<spdlog::async_logger>(setting.Name, sinks.begin(), sinks.end(),
        spdlog::thread_pool(), spdlog::async_overflow_policy::block);

    if (!setting.Name.empty()) {
        logger->set_pattern("[%D %T %z] [%n] [%^---%L---%$] [%s:%!] %v");
    }
    spdlog::register_logger(logger);

    return std::make_shared<FLoggerWrapper>(logger);
}

std::shared_ptr<FLoggerWrapper> CreateDefaultFileLogger(std::string name) {
    size_t size{ PATH_MAX };
    auto& pathBuf = *FPathBuf::GetThreadSingleton();
    auto bres=util_exe_wpath(pathBuf.GetBufInternalW(), &size);
    if (!bres) {
        return nullptr;
    }
    pathBuf.UpdatePathLenW(size);
    std::filesystem::path path(pathBuf.GetViewW());
    path = path.replace_extension(u8".log");


    LoggerSetting_t LoggerSetting;
    {
        auto pinfo = std::make_shared < StdoutLoggerInfo_t>();
        LoggerSetting.Infos.emplace_back(pinfo);
    }
    {
        auto pinfo = std::make_shared < MSVCLoggerInfo_t>();
        LoggerSetting.Infos.emplace_back(pinfo);
    }
    {
        auto pinfo = std::make_shared < RotatingLoggerInfo_t>();
        pinfo->SinkLevel = spdlog::level::level_enum::warn;
        pinfo->FilePath = ConvertU8ViewToString(path.u8string());
        LoggerSetting.Infos.emplace_back(pinfo);
    }
    auto logger = CreateAsyncLogger(LoggerSetting);

    auto pWrapper = InternalCreateAsyncLogger(LoggerSetting);
    if (name.empty()) {
        spdlog::set_default_logger(pWrapper->Logger);
    }
#ifdef NDEBUG
    pWrapper->set_level(spdlog::level::warn);
#else
    pWrapper->set_level(spdlog::level::trace);
#endif // DEBUG

    return pWrapper;
}
std::shared_ptr<FLoggerWrapper> CreateAsyncLogger(const LoggerSetting_t& setting)
{
    spdlog::drop(setting.Name);
    //auto logger = spdlog::get(setting.Name);
    //if (logger){
    //    return std::make_shared<FLoggerWrapper>(logger);
    //}
    return InternalCreateAsyncLogger(setting);
}

std::shared_ptr<FLoggerWrapper> GetLogger(std::string_view name)
{
    auto nameStr = std::string(name);
    auto logger = spdlog::get(nameStr);
    if (logger)
    {
        return std::make_shared<FLoggerWrapper>(logger);
    }
    return CreateDefaultFileLogger(nameStr);
}

std::shared_ptr<FLoggerWrapper> GetLogger(std::nullptr_t  ptr)
{
    return GetLogger("");
}

void ShutdownLogger()
{
    return spdlog::shutdown();
}

