// Vulkan depth_test 入口点。
// 所有公共骨架（命令行、窗口、context、帧循环、计时、异常）位于
// common/DemoRunner.h；示例本身位于同目录的 DepthTestDemo.h。
#include <volk.h>

#include "VkContext.h"
#include "DepthTestDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::DepthTestDemo>(argc, argv, "Vulkan Depth Test");
}