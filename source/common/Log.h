// Minimal logger: this learning project does not pull in spdlog; this is enough.
#pragma once

namespace common {

// Internal implementation; use the macros below from the outside.
void LogImpl(const char* level, const char* fmt, ...);

} // namespace common

#define LOG_INFO(...)  ::common::LogImpl("INFO", __VA_ARGS__)
#define LOG_WARN(...)  ::common::LogImpl("WARN", __VA_ARGS__)
#define LOG_ERROR(...) ::common::LogImpl("ERROR", __VA_ARGS__)