// D3D12 cubemap_skybox 入口点。
// 共享脚手架（窗口、context、帧循环、--screenshot/--self-test/--freeze-time）位于
// common/DemoRunner.h；本示例的代码就在本文件旁边：
//   CubemapSkyboxResources.h —— cubemap 上传 + TEXTURECUBE SRV，天空盒/物体 PSO
//   CubemapSkyboxDemo.h      —— 逐帧录制：天空盒全屏 pass + 反射立方体 pass
#include "CubemapSkyboxDemo.h"

#include "DemoRunner.h"
#include "D3D12Context.h"

int main(int argc, char** argv) {
    return common::RunDemo<d3d12::Context, demo::CubemapSkyboxDemo>(argc, argv, "D3D12 Cubemap Skybox");
}