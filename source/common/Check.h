// Error checking: graphics APIs all use a "return code" style, and if you forget to check it
// the program crashes somewhere strange later on. We use exceptions uniformly here, so a single
// try/catch in main can print the error clearly.
#pragma once

#include <windows.h>

#include <cstdio>
#include <stdexcept>

namespace common {

// Throws when the HRESULT indicates failure, also printing the hex error code and the failing call
inline void ThrowIfFailed(HRESULT hr, const char* expression) {
    if (FAILED(hr)) {
        char buffer[512];
        std::snprintf(buffer, sizeof(buffer),
                      "HRESULT failed (0x%08X): %s", static_cast<unsigned>(hr), expression);
        throw std::runtime_error(buffer);
    }
}

} // namespace common

// Usage: HR(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)));
#define HR(call) ::common::ThrowIfFailed((call), #call)