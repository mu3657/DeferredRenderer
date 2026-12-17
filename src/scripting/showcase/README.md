# Lua Light Gallery

用现有脚本系统驱动的独立渲染器展示，不依赖 Bistro 等外部场景资产。
场景搭建由 `script_gallery.cpp` 统一提供，编辑器和 `script_showcase.cpp` 的离线导出共用同一套场景；全部物体及灯光动画通过 `SceneScripts` 执行 Lua。

## 正常编辑器中播放和调参

在编辑器顶部点击 **Lua gallery**，或从 `bin` 目录启动：

```powershell
./engine.exe --script-gallery
```

画廊会自动播放，并选中 `Orbit light 0`。右侧 Inspector 的 Selection 页面优先显示 Scripts；播放时可直接修改 `intensity`、`radius`、`range`、`speed`、`color_a` / `color_b` 等数值，下一次脚本更新即生效。也可从 Hierarchy 选择其他灯光、雕塑或遮挡板修改对应脚本参数。

- **Pause / Resume**：暂停时可以编辑参数，恢复后应用到场景。
- **Stop / Play**：Stop 恢复播放前的节点和灯光状态；手动编辑的脚本参数保留，下次 Play 生效。
- **Save scripts**：保存挂载关系、启用状态和参数。默认配置位于 `.runtime/gallery-editor/gallery.pfb.scripts.json`，重新启动后自动读取；不会导出完整 prefab 或保存任意手动修改的场景几何。
- **Reload**：修改 Lua 文件后手动重载；直接改参数不需要重载。

该入口运行正常 `VulkanEngine::run()`：输入和 Inspector → 一次 Lua 更新 → 一次 GPU 渲染，使用真实帧间隔，`offline_capture` 关闭。它不执行离线八次采样，不以成片稳定性代替实时 TAA 稳定性验证。正常无参数启动保留原来的默认场景，工具栏入口始终可用。

程序化画廊没有实体 prefab；首次打开时创建默认脚本配置，后续打开复用场景和已有参数。参数由脚本驱动时，直接编辑节点变换 / 灯光原始属性的控件继续锁定，避免和动画相互覆盖；使用 Scripts 中的参数调节。

开发验证使用隐藏入口 `bin/engine.exe --script-gallery-validation`（工作目录 `bin`）。它通过真实 ImGui 控件的键盘输入路径修改参数，验证 Play / Pause / Resume / Stop、保存 / 重开以及 GPU 结果，输出到 `.runtime/gallery-editor-validation/<run>/`。正常交互入口只在用户手动运行时打开窗口；自动验证始终隐藏。

## 展示内容

- 10 个脚本灯光绕场运动，2 个主灯投射点光阴影，配合方向光 CSM / PCSS。
- 金属、陶瓷、玉石等 PBR 材质与透明展示球；中心雕塑浮动旋转，三个遮挡板摆动。
- 动态 DDGI、移动物体 TAA，以及 Lua 变换到 raster / TLAS、灯光采集的实际运行检查。
- 固定相机和姿态下的 GI / 阴影开关图、cluster 热力图、探针图、albedo 和 normal 图。
- Pause 后继续渲染以收敛历史；Stop 恢复全部节点及灯光，再检查恢复后的 GPU 图像。

## 构建、后台运行

在已初始化 MSVC 环境的终端构建主工程 `engine` 目标。仓库根目录运行：

```powershell
./src/scripting/showcase/run-background.ps1 -Wait
```

默认导出 12 秒、24 fps、1280×800 的 288 张 PNG；输出到带时间戳的 `.runtime/script-showcase-*`。
`-Frames 48` 可缩短动画部分；固定场景预热及功能检查仍会完整执行。省略 `-Wait` 时立即返回 PID 和输出目录。

启动器使用 `Start-Process -WindowStyle Hidden` 隐藏控制台；引擎 `--script-showcase` 在 `SDL_CreateWindow` 时使用 `SDL_WINDOW_HIDDEN`，整个路径不会调用 Show / Raise / Restore 或抓取鼠标。它仍使用真实 Vulkan surface / swapchain 和 GPU 渲染，不是无 surface 的 headless 后端。
后台窗口保持隐藏，程序完成后自行退出。该模式跳过默认大型场景加载。正常无参数启动保持原有编辑器行为。

可以指定新的空输出目录：

```powershell
./src/scripting/showcase/run-background.ps1 -OutputDirectory D:/EngineWork/DeferredRenderer/.runtime/my-gallery -Wait
python ./src/scripting/showcase/make-preview.py D:/EngineWork/DeferredRenderer/.runtime/my-gallery
```

预览工具需要 Pillow，生成 `contact-sheet.jpg` 和 768×480、24 fps 无损编码的 `showcase.webp`，保留全部 288 帧。`report.json` / `checks.txt` 记录真实 GPU 检查；`stdout.log` / `stderr.log` 保存运行诊断。结果不是帧率基准，也不代表启用了 Vulkan validation layers。

## 可复用脚本

Inspector 的 Example 列表新增了以下脚本，也可直接输入文件路径挂载：

| 脚本 | 挂载对象 | 主要参数 |
| --- | --- | --- |
| `gallery_orbit_light.lua` | Point LightNode | center、radius、speed、phase_degrees、intensity、range、color_a / color_b、pulse |
| `gallery_sculpture.lua` | 普通节点 / MeshNode | spin_degrees、amplitude、speed、phase_degrees |
| `gallery_occluder.lua` | 普通节点 / MeshNode | swing_degrees、travel、speed、phase_degrees |

所有位置均使用局部坐标。灯光脚本的可选 `marker_name` 使用 `scene.find()` 绑定唯一名称的现有节点；灯光与标记应处于相同父空间。该参数留空即可用于已有场景而不绑定标记。

所有参数都有 Inspector 元数据，可启停、手动重载、保存；停止恢复由现有 SceneScripts 快照处理。生成的 `gallery.pfb.scripts.json` 使用稳定 `showcase/<name>` ID；`gallery.pfb` 是程序内场景标识，并未导出完整 prefab，sidecar 需与本展示程序重建的节点共同使用。

GI、阴影开关对比关闭 TAA，contact shadow 全程关闭，防止其随机历史干扰。动画部分开启 TAA；透明层位于 TAA 之后，画面不作为透明 TAA 的能力证明。灯光球标记使用固定发光材质，实际灯光色彩由 Lua 独立变化。

每个导出帧先推进一次 1/24 秒的 Lua 动画，再保持该姿态完成 8 个 GPU 帧，覆盖完整 Halton 周期，固定导出时的采样相位。该模式增加离线导出的每帧采样量，不能代表正常实时帧率下的 TAA 稳定性或性能。

展示显式启用 `TAAPass::set_offline_capture(true)`，只跳过磁盘 / GPU 读回延迟引发的墙钟暂停重置；相机切换、资源、场景与投影变化仍会使历史失效。普通编辑器默认保持原有 250 ms 暂停规则。报告逐 GPU 帧累计动画期间的 history 使用和 miss，避免仅检查最后一帧。

## 固定姿态的时序排查

### 阴影近景检查

设置 `$env:SCRIPT_SHOWCASE_SHADOWS = '1'` 后运行后台启动器，可固定相机对准背墙横梁，
输出 `all.png`、`sun.png`、`punctual.png`、`unshadowed.png` 和 `taa.png`，
报告为 `shadow-report.json`。前四张关闭 TAA，全部关闭 GI；最后一张保持固定姿态收敛 32 帧 TAA。
运行后用 `Remove-Item Env:SCRIPT_SHOWCASE_SHADOWS` 清除开关。此模式优先于稳定性检查。

画廊使用 20 m CSM 范围、32 次遮挡搜索和 64 次 PCSS 滤波。共享方向光采样对接收面做深度梯度补偿，
使用静态屏幕空间旋转打散重复采样条带，接触边缘以 1.5 texel 为基础，
根据屏幕到阴影纹素的局部映射在 1.5–3 texel 间平滑调整重建半径。
这是抑制纹素放大台阶的有界启发式，会使放大的接触边缘变软，不恢复缺失的几何细节。
未找到 blocker 时也使用同一半径和配置的滤波采样数，避免两条路径的重建质量不同。
同时设置 `$env:SCRIPT_SHOWCASE_SHADOW_SWEEP = '1'` 可额外输出 `sweep/000.png` 至
`sweep/023.png`：冻结场景、关闭 TAA，相机由近向远移动。该检查验证有限像素输出，
不自动判定级联切换无闪烁；运行后清除该环境变量。
相比旧的 16/24 采样，该画廊预设增加阴影采样成本；近景截图验证不作为性能基准。

### 时序稳定性检查

```powershell
$env:SCRIPT_SHOWCASE_STABILITY = '1'
./src/scripting/showcase/run-background.ps1 -Wait
Remove-Item Env:SCRIPT_SHOWCASE_STABILITY
python ./src/scripting/showcase/analyze-stability.py <上一步输出目录>
```

此模式冻结同一场景的相机、物体和灯光，分别记录原先两子步导出、离线墙钟处理、完整八采样周期，以及关闭 GI / 阴影 / TAA 的六组序列。`stability.json` 保存采样偏移和 history 使用情况；分析脚本需要 NumPy + Pillow，生成固定 ROI 的相邻帧差和时间标准差。指标均取实际 GPU 输出，不是 WebP 编码后的帧。

TAA 常规失效语义的后台 GPU 回归入口是 `bin/engine.exe --taa-validation-hidden`（工作目录 `bin`），输出到 `.runtime/taa/checks.txt`。
