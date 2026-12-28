// D3D12 resize_swapchain_rebuild 入口。
// 共享脚手架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）
// 位于 common/DemoRunner.h；本示例的代码与文件同目录：
//   ResizeSwapchainResources.h —— root signature、depth_test PSO（着色器复用，不复制）、立方体
//                                VB/IB、命令列表，以及与尺寸相关的深度缓冲 + DSV
//                                （resize 时 RebuildDepthTarget）
//   ResizeSwapchainDemo.h      —— 每帧立方体录制、Resize(width,height) 路径、WM_SIZE
//                                事件接入（经 DemoRunner + Window）、--resize-test 脚本
#include "ResizeSwapchainDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::ResizeSwapchainDemo>(argc, argv, "D3D12 Resize Swap Chain Rebuild");
}