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

模块采用 **Zygisk API v4 + Zygisk Next HyOS Runtime API** 架构，通过 `zn_modules.txt` 注册 HyOS 子进程回调，在命中的进程中处理由 HWUI 绘制的内容，并通过 `skip_mount` 保持 `/system` 零修改。桌面和部分原生应用使用独立的 Flutter/Impeller 渲染界面，这些界面沿用引擎自身的圆角。所有绘制改动均在应用进程内完成，禁用或卸载模块并重启即可恢复。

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
4. **全 HyperOS 4 通用定位、Build-ID 缓存与结构级安全回退**：
   - **开机预缓存（`< 0.05 ms`）**：安装及开机 `post-fs-data` 阶段由 `hwui-cache` 解析当前系统 `/system/lib64/libhwui.so` 并生成 312 字节 Build-ID 缓存，应用冷启动零解压开销，OTA 升级后自动增量刷新；
   - **通用 MiniDebugInfo 符号解析**：内置 `xz-embedded` 解析 `libhwui.so` 的 `.dynsym` 与 `.gnu_debugdata`，无需维护机型偏移表即可直接适配不同芯片/编译选项（PAC / BTI / 栈保护）及 11/12 参数版 `MiGlassFilter::drawImage`；
   - **指令级结构 ABI 校验（Fail-Closed）**：按功能分组校验 `SmoothCorner`、`Outline`、`MiGlassFilterParam`、`MiGlassNormalImageLRUCache`、`BloomStrokeParam` 的关键结构体偏移、调用边及 Bloom SkSL 锚点，任意不匹配功能均独立回退系统原生渲染；
   - **剥离固件兜底**：无 `.gnu_debugdata` 时保留已知布局与重定位感知指令指纹扫描作为最后兜底。

### 实机性能参考（`bixi` / HyperOS 4 / 120Hz 控制中心连续下拉）

| 场景（`TX - VRI-NotificationShade`） | 原生 HWUI | 本模块 `v0.3.1` |
| --- | --- | --- |
| 连续下拉掉帧率 (`missed`) | 0.0% | **0.0%**（0 / 960 帧） |
| 连续下拉卡顿率 (`janky`) | 0.2% | **0.0%**（0 / 960 帧） |
| 帧耗时 `p50` / `p95` | 3.5–3.8 ms / 6.5–6.8 ms | **3.8–4.2 ms / 6.9–7.4 ms** |
| 6 档变速随机拖拽（冷未命中压力测试） | — | **0 掉帧 / 0 卡顿，p95 6.9–7.4 ms** |

## 适用环境及系统要求

- **设备架构**：仅支持 `arm64-v8a`（64 位 ARM）。
- **系统版本**：小米 HyperOS 4（SDK 35+）。已实测全 33/33 位点覆盖 `bixi` (`OS4.0.4.0.XOHCNXM`)、`pandora` (`OS4.0.8.0.XBLCNXM`)、`annibale` (`OS4.0.7.0.XPKCNXM`) 及 BTI + 栈保护 + 11 参数 MiGlass 的 OS4 固件，通过通用符号与结构 ABI 校验适配各机型与 OTA 更新。
- **Root 与注入框架**：
  - **KernelSU / Magisk**（支持 Zygisk 模块）
  - **Zygisk Next 1.5.3 及以上**（提供 Zygisk API v4 与 HyOS Runtime API 以覆盖小米原生 `hyos_spawner` 进程）
- **注入策略说明**：普通应用是否生效取决于 Zygisk Next 的排斥/注入策略，「仅还原挂载（Unmount Only）」模式允许模块注入应用进程。

## 安装与在线更新

1. 前往 [Releases](https://github.com/NEORUAA/HyperRoundCorners/releases) 下载最新的 `HyperRoundCorners-v*.zip`。
2. 在 **KernelSU** 或 **Magisk** 管理器中刷入 ZIP 模块，完成后重启设备即可按应用范围生效。
3. **检查更新**：模块内置 `updateJson` 指向本仓库 [`update.json`](update.json)，后续发布新版本后可直接在 KernelSU / Magisk 管理器的模块列表中点击检查与一键更新。
4. **恢复原生**：在管理器中禁用或卸载模块并重启设备即可完全还原。

### 应用范围

在 KernelSU 管理器打开 **Hyper Round Corners → WebUI**，按需切换黑名单或白名单。用应用名或包名搜索并勾选应用，也可以手填包名。两份名单各自保存，应用选择器会缓存当前会话的已安装应用列表，将已选与导入的未安装条目置顶显示，并在白名单模式下标注已被预设规则覆盖的应用。

- **白名单**是新安装的默认模式，预选全部系统应用、`com.xiaomi.*` 和 `com.miui.*`。系统应用按 Android 包管理器的分类判断。三条规则可独立关闭，也可手动加入应用。
- **黑名单**中的应用使用原生 HWUI，其余应用启用模块。

可导入或导出包含模式、预设规则和两份名单的配置。导入后先预览，点击保存才应用。

保存后重新打开应用，标准 Zygisk 进程会读取新设置。重启设备可同时应用到 HyOS 进程。模块更新时保留设置。没有 WebUI 的管理器可编辑 `/data/adb/modules/hyperroundcorners/scope.conf`，使用 `mode=exclude` 或 `mode=include` 选择模式，`rules=system,xiaomi,miui` 选择规则，再用 `exclude=包名` 或 `include=包名` 逐行设置。

## 从源码构建

构建环境需要 Android NDK（推荐 `28.2.13676358`）、CMake（`>= 3.22`）与 Ninja：

```sh
./build.sh
```

构建产物输出至 `build/HyperRoundCorners-v*.zip`。可在 macOS 或 Linux 上用同一套运行时匹配逻辑验证任意数量的固件 `libhwui.so`：

```sh
cc -O2 -I src/xz -c src/xz/xz_crc32.c src/xz/xz_crc64.c src/xz/xz_dec_stream.c src/xz/xz_dec_lzma2.c src/xz/xz_dec_bcj.c
c++ -std=c++20 -O2 -I tools/elf_compat -I src tools/verify_hwui_profiles.cpp src/hwui_profile.cpp xz_*.o -o build/verify_hwui_profiles
build/verify_hwui_profiles /path/to/libhwui.so
```

重新生成内置兜底指纹表需安装 Capstone 5，正常构建直接使用已生成的表。[指纹生成脚本](tools/generate_hwui_profiles.py)

## 开源致谢

- [**Kyant0/Shapes**](https://github.com/Kyant0/Shapes) & [**Kyant0/Capsule**](https://github.com/Kyant0/Capsule)（Apache-2.0）：G2 连续曲率圆角与平滑胶囊曲线算法来源，本模块中的 C++ 曲线构造器移植并扩展自该仓库。
- [**Zygisk Next**](https://github.com/Dr-TSNG/ZygiskNext)：提供 Zygisk 与 HyOS Runtime API（`hyos_spawner` 进程介入能力）。
- [**Magisk / Zygisk API v4**](https://github.com/topjohnwu/zygisk-module-sample)：`zygisk.hpp` 公共接口定义。
- [**Dobby (JingMatrix fork)**](https://github.com/JingMatrix/Dobby)（Apache-2.0）：ARM64 inline hook 实现。
- [**XZ Embedded**](https://github.com/tukaani-project/xz-embedded)（0BSD / Public Domain）：用于解压 `libhwui.so` 的 `.gnu_debugdata`（MiniDebugInfo）符号表。
- [**wxxsfxyzm**](https://github.com/wxxsfxyzm?tab=repositories)：HyperOS 原生渲染管线与 Zygisk Next 模块化介入思路参考。

完整第三方声明与许可证文本见 [`licenses/`](licenses/) 目录，并随模块 ZIP 打包分发。

## 许可证

本项目基于 [Apache License 2.0](LICENSE) 开源。
