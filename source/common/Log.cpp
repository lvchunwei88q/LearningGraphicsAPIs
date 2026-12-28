#include "Log.h"

#include <cstdarg>
#include <cstdio>

#ifdef _WIN32
#include <windows.h>
#endif

namespace common {

namespace {

// Source code and output are both UTF-8, but the console defaults to GBK (936);
// without switching, Chinese text turns into mojibake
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
    std::fflush(stdout); // so even the last line is visible if the program crashes
}

} // namespace common