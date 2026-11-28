# Hyper Round Corners

HyperOS 原生 HWUI 平滑圆角与平滑胶囊模块（Zygisk / Zygisk Next）。

本模块在进程内无侵入式替换 HyperOS HWUI 预烘焙的平滑圆角算法，将其升级为与 [Kyant0/Shapes](https://github.com/Kyant0/Shapes) / [Kyant0/Capsule](https://github.com/Kyant0/Capsule) 同源的 **G2 连续曲率（Continuous Curvature）** 曲线，让系统平滑圆角、经典模糊、MiGlass 液态玻璃与 Material Bloom 均获得更柔和自然的过渡，并原生支持**横向与竖向平滑胶囊**。

## 效果对比

![Hyper Round Corners 效果对比](assets/preview.jpg)

## 核心作用

- **原生平滑圆角填充、描边与常规裁剪**：将 `SmoothCorner::drawSmoothCorner` 与 `SmoothCorner::clipSmoothCorner` 替换为 Kyant G2 连续轮廓，统一覆盖圆角卡片与横/竖向平滑胶囊。
- **MiGlass 液态玻璃连续法线场**：为内置等半径圆角与胶囊生成连续曲率法线图，让边缘高光、折射与轮廓严格贴合，缩放动画过程中的动态尺寸同样实时生效。
- **经典背景模糊轮廓裁剪**：识别原生平滑圆角及可还原为圆角矩形的路径，带贴图的胶囊保留原生采样后再施加连续轮廓裁剪。
- **Material Bloom 发光描边与内高光**：使 Bloom 描边和双光源边缘法线与 G2 连续轮廓完全一致。
- **克制的接管边界**：普通 Canvas 圆角、正圆与满半径椭圆、应用自定义手绘路径、自带法线图以及带深度的专用裁剪均自动沿用系统原生渲染，避免误伤第三方绘制逻辑。

## 实现与性能优化

模块采用 **Zygisk API v4 + Zygisk Next HyOS Runtime API** 架构，通过 `zn_modules.txt` 挂载 `/system_ext/bin/hyos_spawner` 覆盖小米原生应用进程，并通过 `skip_mount` 保持 `/system` 零修改。所有 Hook 均在应用进程内完成，禁用或卸载模块并重启即可完全恢复。

针对 120Hz 高刷交互（如控制中心下拉、音量条缩放、全局动画），模块在**零画质妥协**前提下做了以下核心优化：

1. **MiGlass 法线图全 GPU 解析渲染**：
   - 进程内仅编译 1 份 `SkRuntimeEffect` 着色器，每次缓存未命中仅传递 160 字节（10 个 `float4`）精确三次 Bézier 多项式与内侧弦平面 uniform，直接在 GPU-backed `RGBA_F16` 表面上通过 `SkBlendMode::kSrc` + `SkCanvas::drawPaint` 生成法线图。
   - 彻底消除 RenderThread CPU 软光栅、`writePixels` 像素拷贝以及帧中强制 Vulkan Flush，片元内采用 4 步保护型 Newton 投影（`rtsafe`）与解析光学深度斜率（每像素 `3× pow` → `1× pow`），并消除 24 段折线离散带来的微弱折面。
   - 法线纹理边长收紧至数学精确下界 `ceil(max(tangent, 0.85 * edge)) + 3`（典型场景像素与显存占用减少 **58%–65%**），并在指令指纹与运行时哨兵双重校验通过后将原生法线 LRU 上限由 20 项扩容至 256 项（内存上限收紧至 32 MB，低于系统原生 50 MB 预算）。
2. **Material Bloom 轻量化着色器**：
   - 编译期预计算三段三次曲线的 Horner 多项式系数与外法线弦平面，片元改用 4 步保护型 Newton 投影并移除死代码 `roundedBoxSDF()`；
   - 在本地拷贝的参数结构中跳过 OEM 未被使用的 `maskTex` 绑定与插值 uniform 计算，并对常驻胶囊/圆角矩形着色器提供无锁原子快路径。
3. **路径与曲率缓存**：
   - `PathCache` 采用 64 项（16 组 × 4 路）组相联哈希 LRU，避免多卡片界面反复构造 `isVolatile` 路径；
   - `CornerBuilder` 内置 16 项缩放不变 `(horizontal, vertical)` 缓存，在等比缩放动画中跳过三次/四次方程重复求解。
4. **多构建安全定位与自动回退**：
   - 已知构建通过 `libhwui.so` ELF Build ID + 完整函数指令指纹直达定位；
   - 其他同代构建在加载时自动扫描唯一指令签名并校验调用链关系，任一子功能依赖校验未通过时自动安全回退系统原生实现。

### 实机性能参考（`bixi` / HyperOS 4 / 120Hz 控制中心连续下拉）

| 场景（`TX - VRI-NotificationShade`） | 原生 HWUI | 本模块 `v0.3.1` |
| --- | --- | --- |
| 连续下拉掉帧率 (`missed`) | 0.0% | **0.0%**（0 / 960 帧） |
| 连续下拉卡顿率 (`janky`) | 0.2% | **0.0%**（0 / 960 帧） |
| 帧耗时 `p50` / `p95` | 3.5–3.8 ms / 6.5–6.8 ms | **3.8–4.2 ms / 6.9–7.4 ms** |
| 6 档变速随机拖拽（冷未命中压力测试） | — | **0 掉帧 / 0 卡顿，p95 6.9–7.4 ms** |

## 适用环境及系统要求

- **设备架构**：仅支持 `arm64-v8a`（64 位 ARM）。
- **系统版本**：小米 HyperOS（Android 15 / 16，SDK 35+）。
  - 已完成完整指纹验证的构建：`bixi` (`OS4.0.4.0.XOHCNXM`)、`pandora` (`OS4.0.8.0.XBLCNXM`)。
  - 其他同代 HyperOS 构建会通过唯一指令签名自动适配；如系统升级导致部分函数签名变动，受影响的子路径会自动回退系统原生渲染，不会阻塞开机或应用运行。
- **Root 与注入框架**：
  - **KernelSU / Magisk**（支持 Zygisk 模块）
  - **Zygisk Next 1.5.3 及以上**（提供 Zygisk API v4 与 HyOS Runtime API 以覆盖小米原生 `hyos_spawner` 进程）
- **注入策略说明**：普通应用是否生效取决于 Zygisk Next 的排斥/注入策略，「仅还原挂载（Unmount Only）」模式允许模块注入应用进程。

## 安装与在线更新

1. 前往 [Releases](https://github.com/NEORUAA/HyperRoundCorners/releases) 下载最新的 `HyperRoundCorners-v*.zip`。
2. 在 **KernelSU** 或 **Magisk** 管理器中刷入 ZIP 模块，完成后重启设备即可全局生效。
3. **检查更新**：模块内置 `updateJson` 指向本仓库 [`update.json`](update.json)，后续发布新版本后可直接在 KernelSU / Magisk 管理器的模块列表中点击检查与一键更新。
4. **恢复原生**：在管理器中禁用或卸载模块并重启设备即可完全还原。

## 从源码构建

构建环境需要 Android NDK（推荐 `28.2.13676358`）、CMake（`>= 3.22`）与 Ninja：

```sh
./build.sh
```

构建产物输出至 `build/HyperRoundCorners-v*.zip`。如需为新的 HyperOS `libhwui.so` 构建生成直达指纹表，可参考 [`tools/generate_hwui_profiles.py`](tools/generate_hwui_profiles.py)。

## 开源致谢

- [**Kyant0/Shapes**](https://github.com/Kyant0/Shapes) & [**Kyant0/Capsule**](https://github.com/Kyant0/Capsule)（Apache-2.0）：G2 连续曲率圆角与平滑胶囊曲线算法来源，本模块中的 C++ 曲线构造器移植并扩展自该仓库。
- [**Zygisk Next**](https://github.com/Dr-TSNG/ZygiskNext)：提供 Zygisk 与 HyOS Runtime API（`hyos_spawner` 进程介入能力）。
- [**Magisk / Zygisk API v4**](https://github.com/topjohnwu/zygisk-module-sample)：`zygisk.hpp` 公共接口定义。
- [**Dobby (JingMatrix fork)**](https://github.com/JingMatrix/Dobby)（Apache-2.0）：ARM64 inline hook 实现。
- [**wxxsfxyzm**](https://github.com/wxxsfxyzm?tab=repositories)：HyperOS 原生渲染管线与 Zygisk Next 模块化介入思路参考。

完整第三方声明与许可证文本见 [`licenses/`](licenses/) 目录，并随模块 ZIP 打包分发。

## 许可证

本项目基于 [Apache License 2.0](LICENSE) 开源。
