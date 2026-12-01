# Changelog

## v0.3.4 (17)

- 菜单展开和收起时，不同大小的圆角可复用同一套 Bloom 着色器，减少动画途中的编译等待。
- 控制中心与应用菜单绘制玻璃边缘和高光时，可根据实际光效深度减少曲线计算。动画中再次出现的圆角轮廓也可直接复用。

## v0.3.3 (16)

- HWUI 在绘制连续圆角和胶囊时复用曲线计算结果。Material Bloom 会保留反复使用的形状，减少动画中相同着色器的重新编译。
- 修正 MiGlass 窄边缘的抗锯齿覆盖。单次法线上传失败后，其他形状可以继续绘制，失败的形状稍后会重试。
- WebUI 支持边到边显示，并适配状态栏和导航栏的安全区。
- 本版处理 HWUI 绘制的内容。使用独立 Flutter/Impeller 引擎的 HyOS 界面继续使用宿主圆角。

## v0.3.2 (15)

- **全 HyperOS 4 通用适配**：改用 `.dynsym` + `.gnu_debugdata`（内置 `xz-embedded` 解压）+ 指令级结构 ABI 校验，通杀不同机型、编译器选项（PAC / BTI / 栈保护）与 11/12 参数 `MiGlassFilter::drawImage` 重载；保留重定位感知指令指纹作为剥离固件兜底。
- **Build-ID 预缓存快路径**：新增 `hwui-cache` 助手，在安装与 `post-fs-data` 阶段预生成并按 Build ID 校验 `hwui-profile.cache`，OTA 后自动刷新，保持应用冷启动 `< 0.05 ms` 定位开销。
- **KernelSU WebUI 应用范围管理**：新增采用 Glasmio Demo 组件样式的 WebUI，支持黑/白名单独立编辑、搜索与勾选应用、已选置顶、会话列表缓存、白名单预设规则命中标注以及导入导出配置。新安装默认启用白名单并预选系统应用、`com.xiaomi.*` 与 `com.miui.*`。
- **首启与 HyOS 兜底增强**：首次启动在 Zygote 前从 PackageManager 持久化数据补齐系统包快照；HyOS 模块目录推导失败时自动回退标准模块路径并保留 `se_info` 系统分区兜底判断。

## v0.3.1 (14)

- **MiGlass 法线图全面 GPU 化**：使用进程级单份 GPU `SkRuntimeEffect` 直接对三段三次 Bézier 做 4 步保护型 Newton 投影与解析光学深度斜率渲染至 `RGBA_F16`，消除 RenderThread CPU 软光栅、`writePixels` 拷贝与帧中强制 Vulkan Flush。
- **法线图尺寸收紧与 LRU 扩容**：将纹理边长收紧至数学精确下界 `ceil(max(tangent, 0.85 * edge)) + 3`（像素/显存减少 58%–65%），并在校验布局后将原生 LRU 项数上限由 20 提升至 256（内存上限 32 MB）。
- **Material Bloom 着色器与 CPU 路径优化**：预计算 Horner 系数与弦平面法线、改用 4 步保护型 Newton 投影、跳过未使用的原生 `maskTex`/插值 uniform 准备，并对常见胶囊与圆角矩形启用无锁快路径。
- **路径与曲率缓存升级**：`PathCache` 升级为 64 项 4 路组相联哈希 LRU；`CornerBuilder` 新增缩放不变 `(horizontal, vertical)` 缓存并补充数值域钳制保护。
- **在线更新支持**：在 `module.prop` 中接入 `updateJson`，支持在 KernelSU / Magisk 管理器内直接检查与更新。
