// 着色器二进制读取：D3D12 吃 DXIL(.cso)，Vulkan 吃 SPIR-V(.spv)，两者都是"字节块"
#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

namespace common {

// 读整个文件到内存；失败抛异常
std::vector<std::uint8_t> LoadBinaryFile(const std::filesystem::path& path);

} // namespace common
