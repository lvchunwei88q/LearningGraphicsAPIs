// Vulkan 最小三角形入口点。
// 所有公共骨架（命令行、窗口、context、帧循环、计时、异常）都在
// common/DemoRunner.h；示例本身位于同目录的 TriangleDemo.h。
#include <volk.h>

#include "VkContext.h"
#include "TriangleDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::TriangleDemo>(argc, argv, "Vulkan Minimal Triangle");
}