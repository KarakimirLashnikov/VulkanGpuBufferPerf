#include "log.hpp"

#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/async.h>
#include <spdlog/async_logger.h>

#ifdef __ANDROID__
#include <spdlog/sinks/android_sink.h>
#endif

namespace
{
    constexpr size_t MAX_LOG_QUEUE_ITEM{8192};
    constexpr size_t LOG_THREADER_COUNT{1};
    constexpr const char *DEFAULT_LOGGER_NAME{"vulkan_perf"};
    #ifdef NDEBUG
    constexpr const char* DEFAULT_LOG_FORMAT{"[%Y-%m-%d %H:%M:%S.%e] [%t] [%^%l%$] %v"};
    #else
    constexpr const char* DEFAULT_LOG_FORMAT{"[%Y-%m-%d %H:%M:%S.%e] [%t] [%^%l%$] [%s:%# %!] %v"};
    #endif
}

void initializeLogging()
{
    spdlog::init_thread_pool(MAX_LOG_QUEUE_ITEM, LOG_THREADER_COUNT);

    std::vector<spdlog::sink_ptr> sinks{};

    auto console{std::make_shared<spdlog::sinks::stdout_color_sink_mt>()};
    console->set_level(spdlog::level::trace);
    sinks.push_back(console);

#ifdef __ANDROID__
    auto android_sink{std::make_shared<spdlog::sindks::android_sink_mt>()};
    android_sink->set_level(spdlog::level::debug);
    sindks.push_back(android_sink);
#endif

    auto logger{std::make_shared<spdlog::async_logger>(DEFAULT_LOGGER_NAME, sinks.begin(), sinks.end(), spdlog::thread_pool(), spdlog::async_overflow_policy::block)};

    logger->set_pattern(DEFAULT_LOG_FORMAT);
    spdlog::register_logger(logger);
    spdlog::set_default_logger(logger);

#ifndef NDEBUG
    spdlog::set_level(spdlog::level::trace);
#else
    spdlog::set_level(spdlog::levle::info);
#endif
}

void shutdownLogging()
{
    auto logger{spdlog::default_logger()};
    logger->flush();
    spdlog::shutdown();
}
