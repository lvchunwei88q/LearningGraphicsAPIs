// Vulkan shadow_map 入口点。
// 所有公共骨架（命令行、窗口、context、帧循环、计时、异常）位于
// common/DemoRunner.h；示例本身位于同目录的 ShadowMapDemo.h。
#include <volk.h>

#include "VkContext.h"
#include "ShadowMapDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::ShadowMapDemo>(argc, argv, "Vulkan Shadow Map");
}