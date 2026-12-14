// 极简日志：学习项目不引 spdlog，够用就行
#pragma once

namespace common {

// 内部实现，外面用下面的宏
void LogImpl(const char* level, const char* fmt, ...);

} // namespace common

#define LOG_INFO(...)  ::common::LogImpl("信息", __VA_ARGS__)
#define LOG_WARN(...)  ::common::LogImpl("警告", __VA_ARGS__)
#define LOG_ERROR(...) ::common::LogImpl("错误", __VA_ARGS__)
