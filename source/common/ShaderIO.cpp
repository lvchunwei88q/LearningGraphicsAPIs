#include "ShaderIO.h"

#include <fstream>
#include <stdexcept>

#include "Log.h"

namespace common {

std::vector<std::uint8_t> LoadBinaryFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        throw std::runtime_error("打不开文件：" + path.string());
    }

    const std::streamsize size = file.tellg();
    if (size <= 0) {
        throw std::runtime_error("文件是空的：" + path.string());
    }
    file.seekg(0, std::ios::beg);

    std::vector<std::uint8_t> data(static_cast<size_t>(size));
    if (!file.read(reinterpret_cast<char*>(data.data()), size)) {
        throw std::runtime_error("读取失败：" + path.string());
    }

    LOG_INFO("读取 %s（%lld 字节）", path.string().c_str(), static_cast<long long>(size));
    return data;
}

} // namespace common
