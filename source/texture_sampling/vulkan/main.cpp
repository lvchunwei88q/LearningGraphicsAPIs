// Vulkan texture sampling 入口点。
// 所有公共骨架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）
// 位于 common/DemoRunner.h；示例本身位于同目录的 TextureSamplingDemo.h。
#include <volk.h>

#include "VkContext.h"
#include "TextureSamplingDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::TextureSamplingDemo>(argc, argv, "Vulkan Texture Sampling");
}