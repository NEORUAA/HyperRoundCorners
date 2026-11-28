# Changelog

## v0.3.1 (14)

- **MiGlass 法线图全面 GPU 化**：使用进程级单份 GPU `SkRuntimeEffect` 直接对三段三次 Bézier 做 4 步保护型 Newton 投影与解析光学深度斜率渲染至 `RGBA_F16`，消除 RenderThread CPU 软光栅、`writePixels` 拷贝与帧中强制 Vulkan Flush。
- **法线图尺寸收紧与 LRU 扩容**：将纹理边长收紧至数学精确下界 `ceil(max(tangent, 0.85 * edge)) + 3`（像素/显存减少 58%–65%），并在校验布局后将原生 LRU 项数上限由 20 提升至 256（内存上限 32 MB）。
- **Material Bloom 着色器与 CPU 路径优化**：预计算 Horner 系数与弦平面法线、改用 4 步保护型 Newton 投影、跳过未使用的原生 `maskTex`/插值 uniform 准备，并对常见胶囊与圆角矩形启用无锁快路径。
- **路径与曲率缓存升级**：`PathCache` 升级为 64 项 4 路组相联哈希 LRU；`CornerBuilder` 新增缩放不变 `(horizontal, vertical)` 缓存并补充数值域钳制保护。
- **在线更新支持**：在 `module.prop` 中接入 `updateJson`，支持在 KernelSU / Magisk 管理器内直接检查与更新。
