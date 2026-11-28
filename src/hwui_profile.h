#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace hyperround {

enum class HwuiFunction : std::uint8_t {
    SmoothDraw, SmoothClip, RawPath, CopyPath, DestroyPath, DrawPath, ClipPath,
    Save, Restore, BlurClip, OutlinePath, IsRoundRect,
    GlassDraw, GlassLookup, GlassNormal, ImageInfo, DestroyImageInfo, WritePixels, ReleaseImage,
    BloomDraw, StringCreate, StringDestroy, ShaderCreate, ShaderDestroy,
    MakeShader, DataMakeWithCopy, DataRelease, PaintReset, PaintDestroy,
    PaintSetShader, PaintSetBlendMode, DrawPaint, GlassEvict,
    Count,
};

constexpr auto kHwuiFunctionCount = static_cast<unsigned>(HwuiFunction::Count);

struct HwuiProfile {
    std::array<std::uintptr_t, kHwuiFunctionCount> code{};
    std::string_view bloomShader;
    std::string_view match;

    template<typename T = void*>
    T get(HwuiFunction function) const {
        return reinterpret_cast<T>(code[static_cast<unsigned>(function)]);
    }
};

HwuiProfile resolveHwuiProfile();

} // namespace hyperround
