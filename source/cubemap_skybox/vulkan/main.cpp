// Vulkan cubemap_skybox 入口点。
// 共享脚手架（窗口、context、帧循环、--screenshot/--self-test/--freeze-time）位于
// common/DemoRunner.h；整个示例都在本文件旁边的 CubemapSkyboxDemo.h 里。
#include "CubemapSkyboxDemo.h"

#include "DemoRunner.h"
#include "VkContext.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::CubemapSkyboxDemo>(argc, argv, "Vulkan Cubemap Skybox");
}