# `<demo>` — 一句话描述

> **模板。** 把本文件复制为 `docs/<demo>.md`，保持各节标题及其顺序完全不变，并替换所有 `<...>` 占位符。
> 用简洁中文、现在时写作，术语与 [graphics-pipeline-notes.md](graphics-pipeline-notes.md) 保持一致。
> 完成页面后删除这段引用块。

你将看到：`<一句话描述屏幕上的画面以及什么在动>`。
目标：`d3d12_<demo>`、`vulkan_<demo>` — HLSL：`shaders/<demo>.hlsl` — 源码：`source/<demo>/d3d12/`、`source/<demo>/vulkan/`。

## 展示什么

- `<API 概念 1 —— 解决什么问题，为什么上一个 demo 做不到>`
- `<API 概念 2>`
- `<API 概念 3>`

本 demo 的核心是 `<最值得记住的一个点>`；其余一切都在为它服务。

## 怎么跑

```powershell
.\out\debug\bin\d3d12_<demo>.exe --frames 120
.\out\debug\bin\vulkan_<demo>.exe --frames 120
```

- 屏幕上预期：`<两个窗口看起来怎样，包括动画及其速度>`。
- 控制：`ESC` 或关闭窗口退出；`--frames N` 在 N 帧后自动退出（`0` = 一直运行到关闭）。
- 成功时退出码 `0`；失败时向 stdout 打印 `[ERROR] ...` 并返回 `1`。
- 前置要求：`<demo 特有要求；没有则写“除仓库 README 之外无额外要求”>`。

## D3D12 关键步骤

1. `CreateCommittedResource` — `<什么资源、哪种堆类型、哪个初始状态>`。
2. `<CreateRenderTargetView / CreateDepthStencilView / CreateShaderResourceView ...>` — `<它描述什么>`。
3. `<按记录顺序的命令列表调用>` — `<为什么是这个顺序/时机>`。
4. `<屏障>` — `<从什么状态 → 到什么状态，哪个 pass 需要它>`。
5. `<清理>` — `<什么必须在设备之前释放>`。

## Vulkan 关键步骤

1. `vkCreateImage` / `vkCreateBuffer` — `<格式、usage 标志、内存类型>`。
2. `vkCreateImageView` / `vkCreateSampler` — `<aspect、格式、采样器状态>`。
3. `<render pass / pipeline layout / descriptor set 变化>` — `<给现有设置新增了什么>`。
4. `<按记录顺序的命令缓冲调用>` — `<布局转换、vkCmd... 顺序>`。
5. `<清理顺序>` — `<为什么是这个顺序（对象间的依赖）>`。

## D3D12 ↔ Vulkan 映射表

| 步骤 | D3D12 | Vulkan |
| --- | --- | --- |
| `<步骤名>` | `<D3D12 API / struct / field>` | `<Vulkan API / struct / field>` |
| `<步骤名>` | `<D3D12 API / struct / field>` | `<Vulkan API / struct / field>` |
| `<步骤名>` | `<D3D12 API / struct / field>` | `<Vulkan API / struct / field>` |

为本 demo 引入的每个新对象或状态添加一行；名字必须与代码完全一致。

## 踩坑

- **`<陷阱标题>`** — `<做错时会怎样，以及正确设置>`。
  `<屏幕或验证层上看到的症状>`。
- **`<陷阱标题>`** — `<...>`。
- **`<陷阱标题>`** — `<...>`。

本节规则：

- 只列本 demo 中实际遇到（或不可避免）的陷阱——不要写泛泛的建议。
- 每条先写症状（画面或日志是什么样），再写原因，最后写修复。
- 如果某个陷阱是验证层的已知误报，说明这一点，并提到它在共享白名单中，而不是把它写成 bug。

## 验证

| 检查 | D3D12 | Vulkan |
| --- | --- | --- |
| 构建（`build.bat clean`） | `<PASS/FAIL + 备注>` | `<PASS/FAIL + 备注>` |
| `--frames 120` 退出码 | `<0 / 其他>` | `<0 / 其他>` |
| stdout 中的 `[ERROR]` 行数 | `<0>` | `<0>` |
| `[WARN]` / validation 行 | `<数量 + 解释>` | `<数量 + 解释>` |
| 最后一行日志 | `Rendered 120 frames in total` | `<期望的精确文本>` |
| 截图比较（`99.5%` 像素满足 `ΔRGB ≤ 8`） | `<PASS/FAIL + 差异百分比>` | `<PASS/FAIL + 差异百分比>` |

结果：`<一句话结论，例如“PASS —— 两个后端在像素阈值内产生同一幅画面。”>`
工具：`scripts/verify.ps1` 运行整张表；所有 demo 的基线在 [verification.md](verification.md)。

---

### 提交本页前的检查清单

- [ ] 标题严格为：展示什么 / 怎么跑 / D3D12 关键步骤 / Vulkan 关键步骤 /
      D3D12 ↔ Vulkan 映射表 / 踩坑 / 验证。
- [ ] demo 名与目录 `source/<demo>/`、着色器 `shaders/<demo>.hlsl` 及目标 `d3d12_<demo>` / `vulkan_<demo>` 一致。
- [ ] 页面中每个 API 名都逐字出现在源码中。
- [ ] 验证数字来自真实运行，不是估计。
- [ ] `docs/learning-path.md` 链接到本页，且不再把该 demo 标为 pending。