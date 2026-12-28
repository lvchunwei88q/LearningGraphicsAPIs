// D3D12 render_to_texture 入口。
// 共享脚手架（命令行、窗口、context、帧循环、计时、--screenshot/--self-test）
// 位于 common/DemoRunner.h；本示例代码与本文件同级：
//   RenderToTextureResources.h — 一次性设置（两个根签名/PSO、离屏 RGBA8 目标 + D32 深度、RTV/DSV/SRV、立方体缓冲）
//   RenderToTextureDemo.h      — 逐帧录制：pass 1 立方体 -> 离屏，pass 2 全屏三角形采样 -> 后台缓冲
#include "RenderToTextureDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::RenderToTextureDemo>(argc, argv, "D3D12 Render To Texture");
}