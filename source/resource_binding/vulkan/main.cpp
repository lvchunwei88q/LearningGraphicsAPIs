// Vulkan 资源绑定入口点。
// 所有公共骨架（命令行、窗口、context、帧循环、计时、异常）都在
// common/DemoRunner.h；示例本身位于 ResourceBindingDemo.h + ShaderBinding.*。
#include <volk.h>

#include "VkContext.h"
#include "ResourceBindingDemo.h"

#include "DemoRunner.h"

int main(int argc, char** argv) {
    return common::RunDemo<vk::Context, demo::ResourceBindingDemo>(argc, argv, "Vulkan Resource Binding");
}