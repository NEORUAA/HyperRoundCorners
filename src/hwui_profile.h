#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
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
constexpr std::size_t kHwuiBuildIdSize = 16;

struct BloomDepthFields {
    std::uint8_t strokeWidth = 0xff;
    std::uint8_t innerBlurRadius = 0xff;

    bool verified() const { return strokeWidth != 0xff && innerBlurRadius != 0xff; }
};

struct HwuiProfile {
    std::array<std::uintptr_t, kHwuiFunctionCount> code{};
    std::array<std::uint32_t, kHwuiFunctionCount> sizes{};
    std::string_view bloomShader;
    std::string_view match;
    bool glassHasOffscreen = true;
    bool glassCacheTunable = false;
    BloomDepthFields bloomDepthFields;

    template<typename T = void*>
    T get(HwuiFunction function) const {
        return reinterpret_cast<T>(code[static_cast<unsigned>(function)]);
    }

    std::uint32_t size(HwuiFunction function) const {
        return sizes[static_cast<unsigned>(function)];
    }
};

HwuiProfile resolveHwuiProfile(std::string_view cachedProfile = {});
bool isReferenceBloomShader(std::string_view shader);
std::string buildHwuiProfileCache(const char* libraryPath);
bool hwuiCacheMatchesFile(const char* libraryPath, std::string_view cachedProfile);

} // namespace hyperround
