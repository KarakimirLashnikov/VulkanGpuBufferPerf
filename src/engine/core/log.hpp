#pragma once

#include <spdlog/spdlog.h>
#include <source_location>

void initializeLogging();

void shutdownLogging();

#ifdef NDEBUG // Release
#define LOG_TRACE(...) ((void)0)
#define LOG_DEBUG(...) ((void)0)
#else  // Debug
#define LOG_TRACE(...) spdlog::log(spdlog::source_loc{__FILE__, __LINE__, __func__}, spdlog::level::trace, __VA_ARGS__)
#define LOG_DEBUG(...) spdlog::log(spdlog::source_loc{__FILE__, __LINE__, __func__}, spdlog::level::debug, __VA_ARGS__)
#endif

#define LOG_INFO(...) spdlog::log(spdlog::source_loc{__FILE__, __LINE__, __func__}, spdlog::level::info, __VA_ARGS__)
#define LOG_WARN(...) spdlog::log(spdlog::source_loc{__FILE__, __LINE__, __func__}, spdlog::level::warn, __VA_ARGS__)
#define LOG_ERROR(...) spdlog::log(spdlog::source_loc{__FILE__, __LINE__, __func__}, spdlog::level::err, __VA_ARGS__)
#define LOG_CRITICAL(...) spdlog::log(spdlog::source_loc{__FILE__, __LINE__, __func__}, spdlog::level::critical, __VA_ARGS__)