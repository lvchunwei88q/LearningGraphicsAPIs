// 着色器二进制加载：D3D12 用 DXIL（.cso），Vulkan 用 SPIR-V（.spv）；两者本质上都只是「一堆字节」。
#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

namespace common {

// 把整个文件读进内存；失败时抛异常。
std::vector<std::uint8_t> LoadBinaryFile(const std::filesystem::path& path);

} // namespace common