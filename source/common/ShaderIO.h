// Shader binary loading: D3D12 consumes DXIL (.cso), Vulkan consumes SPIR-V (.spv); both are just "blobs of bytes".
#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

namespace common {

// Reads a whole file into memory; throws on failure.
std::vector<std::uint8_t> LoadBinaryFile(const std::filesystem::path& path);

} // namespace common