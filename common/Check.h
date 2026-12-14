// 错误检查：图形 API 全是"返回码"风格的接口，忘了检查就会在后面某个奇怪的地方崩
// 这里统一用异常，主函数一个 try/catch 就能把错误打印清楚
#pragma once

#include <windows.h>

#include <cstdio>
#include <stdexcept>

namespace common {

// HRESULT 失败就抛异常，顺便把十六进制错误码和出错的调用一起打出来
inline void ThrowIfFailed(HRESULT hr, const char* expression) {
    if (FAILED(hr)) {
        char buffer[512];
        std::snprintf(buffer, sizeof(buffer),
                      "HRESULT 失败 (0x%08X)：%s", static_cast<unsigned>(hr), expression);
        throw std::runtime_error(buffer);
    }
}

} // namespace common

// 用法：HR(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)));
#define HR(call) ::common::ThrowIfFailed((call), #call)
