#include "Log.h"

#include <cstdarg>
#include <cstdio>

#ifdef _WIN32
#include <windows.h>
#endif

namespace common {

namespace {

// 源码和输出都是 UTF-8，但控制台默认是 GBK（936）；不切换的话中文会变成乱码
void EnsureUtf8Console() {
#ifdef _WIN32
    static bool done = false;
    if (!done) {
        SetConsoleOutputCP(CP_UTF8);
        done = true;
    }
#endif
}

} // namespace

void LogImpl(const char* level, const char* fmt, ...) {
    EnsureUtf8Console();
    std::printf("[%s] ", level);
    va_list args;
    va_start(args, fmt);
    std::vprintf(fmt, args);
    va_end(args);
    std::printf("\n");
    std::fflush(stdout); // 这样即使程序随后崩溃，最后一行也能看到
}

} // namespace common