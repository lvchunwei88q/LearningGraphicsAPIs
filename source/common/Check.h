// 错误检查：图形 API 普遍采用「返回码」风格，如果忘了检查，程序会在后面某个莫名其妙的地方崩掉。
// 这里统一用异常处理，这样 main 里一个 try/catch 就能把错误清楚地打印出来。
#pragma once

#include <windows.h>

#include <cstdio>
#include <stdexcept>

namespace common {

// HRESULT 表示失败时抛出异常，同时打印十六进制错误码和出错的调用
inline void ThrowIfFailed(HRESULT hr, const char* expression) {
    if (FAILED(hr)) {
        char buffer[512];
        std::snprintf(buffer, sizeof(buffer),
                      "HRESULT failed (0x%08X): %s", static_cast<unsigned>(hr), expression);
        throw std::runtime_error(buffer);
    }
}

} // namespace common

// 用法：HR(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)));
#define HR(call) ::common::ThrowIfFailed((call), #call)