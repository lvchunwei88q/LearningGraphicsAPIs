// 极简日志：这个学习项目不引入 spdlog，这些就够用了。
#pragma once

namespace common {

// 内部实现；外部请用下面的宏。
void LogImpl(const char* level, const char* fmt, ...);

} // namespace common

#define LOG_INFO(...)  ::common::LogImpl("INFO", __VA_ARGS__)
#define LOG_WARN(...)  ::common::LogImpl("WARN", __VA_ARGS__)
#define LOG_ERROR(...) ::common::LogImpl("ERROR", __VA_ARGS__)