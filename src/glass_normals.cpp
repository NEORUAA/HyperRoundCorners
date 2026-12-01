#include "glass_normals.h"

#include "continuous_shape.h"

#include <android/log.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string_view>
#include <utility>
#include <vector>

namespace hyperround {
namespace {

constexpr char kLogTag[] = "HyperRoundCorners";

constexpr size_t kGlassRadius = 168;
constexpr size_t kGlassClipBounds = 172;
constexpr size_t kGlassScaleX = 188;
constexpr size_t kGlassScaleY = 204;
constexpr size_t kCacheMaxCountOffset = 0x50;
constexpr size_t kCacheMaxMemoryOffset = 0x58;
constexpr size_t kStockCacheMaxCount = 20;
constexpr size_t kStockCacheMaxMemory = 52428800;
constexpr size_t kTunedCacheMaxCount = 256;
constexpr size_t kTunedCacheMaxMemory = 32 * 1024 * 1024;
constexpr size_t kStringData = 8;
constexpr int kGlassColorType = 16;
constexpr int kBlendModeSrc = 1;
constexpr int kTextureLimit = 512;
constexpr int kGeometrySubpixels = 8;
constexpr int kSubdivisions = 24;
constexpr float kDepthSaturation = 0.85f;
constexpr float kSingleCubicGuard = 0.85f;

struct SkCanvas;
struct SkPaint;
struct SkImage;

struct ImageRef;
struct ImageInfo;
struct DataRef;
struct ShaderRef;
struct ShaderResult;

void (*releaseImage)(ImageRef*);
void (*destroyImageInfo)(ImageInfo*);
void (*releaseData)(DataRef*);
void (*destroyEffectResult)(ShaderResult*);

// Non-trivial Skia return/parameter types use AArch64's indirect ABI (x8 / pointer in xN).
struct ImageRef {
    SkImage* image;

    ~ImageRef() {
        if (image) {
            releaseImage(this);
        }
    }

    ImageRef() : image(nullptr) {}
    ImageRef(ImageRef&& other) noexcept : image(std::exchange(other.image, nullptr)) {}
    ImageRef(const ImageRef&) = delete;
};

struct ImageInfo {
    void* colorSpace;
    int colorType;
    int alphaType;
    int width;
    int height;
    void* extension;

    ~ImageInfo() {
        destroyImageInfo(this);
    }
};
static_assert(sizeof(ImageInfo) == 32 && offsetof(ImageInfo, width) == 16);

struct DataRef {
    void* data = nullptr;

    ~DataRef() {
        if (data) {
            releaseData(this);
        }
    }

    DataRef() = default;
    DataRef(DataRef&& other) noexcept : data(std::exchange(other.data, nullptr)) {}
    DataRef(const DataRef&) = delete;
};

struct ShaderRef {
    void* shader = nullptr;

    ShaderRef() = default;
    ShaderRef(ShaderRef&& other) noexcept : shader(std::exchange(other.shader, nullptr)) {}
    ShaderRef(const ShaderRef&) = delete;
    ~ShaderRef() {}
};

struct ShaderResult {
    void* effect = nullptr;
    const void* error = nullptr;

    ShaderResult() = default;
    ShaderResult(const ShaderResult&) = delete;
    ShaderResult& operator=(const ShaderResult&) = delete;
    ~ShaderResult() {
        if (effect || error) {
            destroyEffectResult(this);
        }
    }
};

struct ChildSpan {
    const void* data;
    size_t size;
};

struct NormalKey {
    int circle;
    int radius;
    int edgeTenths;
    int powerHundredths;

    bool operator==(const NormalKey&) const = default;
};
static_assert(sizeof(NormalKey) == 16);

struct alignas(16) Float4Uniform {
    float x;
    float y;
    float z;
    float w;
};

struct alignas(16) NormalUniforms {
    Float4Uniform geom;    // halfWidth, halfHeight, edge, power
    Float4Uniform bounds;  // topTangent, leftTangent, singleCubicFlag, saturation
    Float4Uniform p3p6;    // P3.x, P3.y, P6.x, P6.y
    Float4Uniform c0y;     // C0 y(t) Horner: cy3, cy2, cy1, cy0  (x(t) = P3.x * t^3)
    Float4Uniform c2x;     // C2 x(t) Horner: cx3, cx2, cx1, cx0  (y(t) = P6.y * (1-t)^3)
    Float4Uniform c1x;     // C1 x(t) Horner: cx3, cx2, cx1, cx0
    Float4Uniform c1y;     // C1 y(t) Horner: cy3, cy2, cy1, cy0
    Float4Uniform chord0;  // P0->P3 inward unit normal (nx, ny), dot(P0, n) + flatDistance, 0
    Float4Uniform chord1;  // P3->P6 inward unit normal (nx, ny), dot(P3, n) + flatDistance, 0
    Float4Uniform chord2;  // P6->P9 inward unit normal (nx, ny), dot(P6, n) + flatDistance, 0
};
static_assert(sizeof(NormalUniforms) == 160);

using DrawImage12 = void (*)(void*, SkCanvas*, const Rect*, const Rect*, const void*, const ImageRef*,
                             const ImageRef*, const ImageRef*, const ImageRef*, SkPaint*, const void*, bool);
using DrawImage11 = void (*)(void*, SkCanvas*, const Rect*, const Rect*, const void*, const ImageRef*,
                             const ImageRef*, const ImageRef*, const ImageRef*, SkPaint*, const void*);
using FindNormalImage = ImageRef (*)(void*, void*, const NormalKey*);
using DrawNormal = void (*)(void*, SkCanvas*, const NormalKey*);
using GetImageInfo = ImageInfo (*)(const SkCanvas*);
using WritePixels = bool (*)(SkCanvas*, const ImageInfo*, const void*, size_t, int, int);
using MakeString = void (*)(void*, const char*, size_t);
using DestroyString = void (*)(void*);
using MakeShaderEffect = ShaderResult (*)(void*);
using MakeRuntimeShader = ShaderRef (*)(const void*, DataRef, ChildSpan, const void*);
using DataMakeWithCopy = DataRef (*)(const void*, size_t);
using PaintReset = void (*)(SkPaint*);
using PaintDestroy = void (*)(SkPaint*);
using PaintSetShader = void (*)(SkPaint*, ShaderRef);
using PaintSetBlendMode = void (*)(SkPaint*, int);
using CanvasDrawPaint = void (*)(SkCanvas*, const SkPaint*);

void* originalDrawImage;
void* originalFindNormalImage;
void* originalDrawNormal;
GetImageInfo imageInfo;
WritePixels writePixels;
MakeString makeString;
DestroyString destroyString;
MakeShaderEffect makeShaderEffect;
MakeRuntimeShader makeRuntimeShader;
DataMakeWithCopy dataMakeWithCopy;
PaintReset paintReset;
PaintDestroy paintDestroy;
PaintSetShader paintSetShader;
PaintSetBlendMode paintSetBlendMode;
CanvasDrawPaint canvasDrawPaint;
bool gpuPathAvailable;
bool cacheTuningVerified;
std::atomic<bool> glassHooksActive;
std::atomic<bool> gpuShaderFailed;
std::atomic<unsigned> uploadReports;
std::atomic<unsigned> traceReports;

struct LocalPaint {
    alignas(16) std::byte storage[128]{};

    LocalPaint() {
        paintReset(ptr());
    }

    ~LocalPaint() {
        paintDestroy(ptr());
    }

    SkPaint* ptr() {
        return reinterpret_cast<SkPaint*>(storage);
    }

    LocalPaint(const LocalPaint&) = delete;
    LocalPaint& operator=(const LocalPaint&) = delete;
};

// Process-wide GPU shader pieces for exact analytic 3-cubic Kyant MiGlass normal fields.
constexpr std::string_view kGlassNormalShaderPrefix = R"(
uniform float4 uGeom;
uniform float4 uBounds;
uniform float4 uP3P6;
uniform float4 uC0Y;
uniform float4 uC2X;
uniform float4 uC1X;
uniform float4 uC1Y;
uniform float4 uChord0;
uniform float4 uChord1;
uniform float4 uChord2;

float hrOptDepth(float d, float edge, float power) {
    if (d <= 0.0) {
        return d / edge;
    }
    if (d >= 0.85 * edge) {
        return 1.0;
    }
    float t = 0.5 + 0.5 * sqrt(d / edge);
    float sm = t * t * t * (t * (6.0 * t - 15.0) + 10.0);
    return 1.0 - pow(clamp(2.0 - 2.0 * sm, 0.0, 1.0), power);
}
)";

constexpr std::string_view kGlassNormalProjections = R"(
float4 hrProjC0(float2 p, float x3, float4 cy) {
    float y0 = cy.w;
    float y3 = cy.x + cy.y + cy.z + cy.w;
    float2 ch = float2(x3, y3 - y0);
    float lo = 0.0;
    float hi = 1.0;
    float t = clamp(dot(p - float2(0.0, y0), ch) / max(dot(ch, ch), 1e-12), 0.0, 1.0);
    for (int i = 0; i < 4; ++i) {
        float t2 = t * t;
        float2 q = float2(x3 * t2 * t, ((cy.x * t + cy.y) * t + cy.z) * t + cy.w);
        float2 d1 = float2(3.0 * x3 * t2, (3.0 * cy.x * t + 2.0 * cy.y) * t + cy.z);
        float2 d2 = float2(6.0 * x3 * t, 6.0 * cy.x * t + 2.0 * cy.y);
        float2 diff = q - p;
        float f1 = dot(diff, d1);
        float f2 = dot(d1, d1) + dot(diff, d2);
        lo = f1 < 0.0 ? max(lo, t) : lo;
        hi = f1 >= 0.0 ? min(hi, t) : hi;
        float nt = t - f1 / (abs(f2) > 1e-6 ? f2 : 1.0);
        t = (f2 > 1e-6 && nt >= lo && nt <= hi) ? nt : 0.5 * (lo + hi);
    }
    float t2 = t * t;
    float2 q = float2(x3 * t2 * t, ((cy.x * t + cy.y) * t + cy.z) * t + cy.w);
    float2 d1 = float2(3.0 * x3 * t2, (3.0 * cy.x * t + 2.0 * cy.y) * t + cy.z);
    float2 off = p - q;
    float sq = dot(off, off);
    float2 off0 = p - float2(0.0, y0);
    float sq0 = dot(off0, off0);
    if (sq0 < sq) {
        sq = sq0;
        off = off0;
        d1 = float2(0.0, cy.z);
    }
    float2 off1 = p - float2(x3, y3);
    float sq1 = dot(off1, off1);
    if (sq1 < sq) {
        sq = sq1;
        off = off1;
        d1 = float2(3.0 * x3, 3.0 * cy.x + 2.0 * cy.y + cy.z);
    }
    float sgn = (d1.x * off.y - d1.y * off.x) >= 0.0 ? 1.0 : -1.0;
    return float4(sq, off.x, off.y, sgn);
}

float4 hrProjC2(float2 p, float y6, float4 cx) {
    float x0 = cx.w;
    float x3 = cx.x + cx.y + cx.z + cx.w;
    float2 ch = float2(x3 - x0, -y6);
    float lo = 0.0;
    float hi = 1.0;
    float t = clamp(dot(p - float2(x0, y6), ch) / max(dot(ch, ch), 1e-12), 0.0, 1.0);
    for (int i = 0; i < 4; ++i) {
        float s = 1.0 - t;
        float2 q = float2(((cx.x * t + cx.y) * t + cx.z) * t + cx.w, y6 * s * s * s);
        float2 d1 = float2((3.0 * cx.x * t + 2.0 * cx.y) * t + cx.z, -3.0 * y6 * s * s);
        float2 d2 = float2(6.0 * cx.x * t + 2.0 * cx.y, 6.0 * y6 * s);
        float2 diff = q - p;
        float f1 = dot(diff, d1);
        float f2 = dot(d1, d1) + dot(diff, d2);
        lo = f1 < 0.0 ? max(lo, t) : lo;
        hi = f1 >= 0.0 ? min(hi, t) : hi;
        float nt = t - f1 / (abs(f2) > 1e-6 ? f2 : 1.0);
        t = (f2 > 1e-6 && nt >= lo && nt <= hi) ? nt : 0.5 * (lo + hi);
    }
    float s = 1.0 - t;
    float2 q = float2(((cx.x * t + cx.y) * t + cx.z) * t + cx.w, y6 * s * s * s);
    float2 d1 = float2((3.0 * cx.x * t + 2.0 * cx.y) * t + cx.z, -3.0 * y6 * s * s);
    float2 off = p - q;
    float sq = dot(off, off);
    float2 off0 = p - float2(x0, y6);
    float sq0 = dot(off0, off0);
    if (sq0 < sq) {
        sq = sq0;
        off = off0;
        d1 = float2(cx.z, -3.0 * y6);
    }
    float2 off1 = p - float2(x3, 0.0);
    float sq1 = dot(off1, off1);
    if (sq1 < sq) {
        sq = sq1;
        off = off1;
        d1 = float2(3.0 * cx.x + 2.0 * cx.y + cx.z, 0.0);
    }
    float sgn = (d1.x * off.y - d1.y * off.x) >= 0.0 ? 1.0 : -1.0;
    return float4(sq, off.x, off.y, sgn);
}

float4 hrProjC1(float2 p, float4 cx, float4 cy) {
    float2 p3 = float2(cx.w, cy.w);
    float2 p6 = float2(cx.x + cx.y + cx.z + cx.w, cy.x + cy.y + cy.z + cy.w);
    float2 ch = p6 - p3;
    float lo = 0.0;
    float hi = 1.0;
    float t = clamp(dot(p - p3, ch) / max(dot(ch, ch), 1e-12), 0.0, 1.0);
    for (int i = 0; i < 4; ++i) {
        float2 q = float2(((cx.x * t + cx.y) * t + cx.z) * t + cx.w,
                          ((cy.x * t + cy.y) * t + cy.z) * t + cy.w);
        float2 d1 = float2((3.0 * cx.x * t + 2.0 * cx.y) * t + cx.z,
                           (3.0 * cy.x * t + 2.0 * cy.y) * t + cy.z);
        float2 d2 = float2(6.0 * cx.x * t + 2.0 * cx.y,
                           6.0 * cy.x * t + 2.0 * cy.y);
        float2 diff = q - p;
        float f1 = dot(diff, d1);
        float f2 = dot(d1, d1) + dot(diff, d2);
        lo = f1 < 0.0 ? max(lo, t) : lo;
        hi = f1 >= 0.0 ? min(hi, t) : hi;
        float nt = t - f1 / (abs(f2) > 1e-6 ? f2 : 1.0);
        t = (f2 > 1e-6 && nt >= lo && nt <= hi) ? nt : 0.5 * (lo + hi);
    }
    float2 q = float2(((cx.x * t + cx.y) * t + cx.z) * t + cx.w,
                      ((cy.x * t + cy.y) * t + cy.z) * t + cy.w);
    float2 d1 = float2((3.0 * cx.x * t + 2.0 * cx.y) * t + cx.z,
                       (3.0 * cy.x * t + 2.0 * cy.y) * t + cy.z);
    float2 off = p - q;
    float sq = dot(off, off);
    float2 off0 = p - p3;
    float sq0 = dot(off0, off0);
    if (sq0 < sq) {
        sq = sq0;
        off = off0;
        d1 = float2(cx.z, cy.z);
    }
    float2 off1 = p - p6;
    float sq1 = dot(off1, off1);
    if (sq1 < sq) {
        sq = sq1;
        off = off1;
        d1 = float2(3.0 * cx.x + 2.0 * cx.y + cx.z, 3.0 * cy.x + 2.0 * cy.y + cy.z);
    }
    float sgn = (d1.x * off.y - d1.y * off.x) >= 0.0 ? 1.0 : -1.0;
    return float4(sq, off.x, off.y, sgn);
}
)";

constexpr std::string_view kGlassNormalMainPrefix = R"(
half4 main(float2 grid) {
    float2 pixel = min(grid, uGeom.xy);
    float sat = uBounds.w;
    float flatDistance = max(sat, 0.5);
    if (pixel.x >= flatDistance && pixel.y >= flatDistance &&
        dot(pixel, uChord0.xy) >= uChord0.z &&
        dot(pixel, uChord1.xy) >= uChord1.z &&
        dot(pixel, uChord2.xy) >= uChord2.z) {
        return half4(0.5, 0.5, 1.0, 1.0);
    }

    float topT = uBounds.x;
    float leftT = uBounds.y;
    float dist = 1e15;
    float2 normal = float2(0.0);
    if (pixel.x >= topT) {
        dist = pixel.y;
        normal = float2(0.0, -1.0);
    }
    if (pixel.y >= leftT && pixel.x < dist) {
        dist = pixel.x;
        normal = float2(-1.0, 0.0);
    }

    float closest = dist * dist;
    float2 outside = max(pixel - float2(topT, leftT), 0.0);
    if (dot(outside, outside) < min(closest, flatDistance * flatDistance)) {
)";

constexpr std::string_view kGlassNormalSingleSeg = R"(
        float4 best;
        float s3 = dot(pixel - uP3P6.xy, float2(0.38268343, -0.92387953));
        float s6 = dot(pixel - uP3P6.zw, float2(0.92387953, -0.38268343));
        if (s3 <= 0.0) {
            best = hrProjC0(pixel, uP3P6.x, uC0Y);
        } else if (s6 >= 0.0) {
            best = hrProjC2(pixel, uP3P6.w, uC2X);
        } else {
            best = hrProjC1(pixel, uC1X, uC1Y);
        }
)";

constexpr std::string_view kGlassNormalMultiSeg = R"(
        float4 best;
        best = hrProjC0(pixel, uP3P6.x, uC0Y);
        float4 c1 = hrProjC1(pixel, uC1X, uC1Y);
        if (c1.x < best.x) {
            best = c1;
        }
        float4 c2 = hrProjC2(pixel, uP3P6.w, uC2X);
        if (c2.x < best.x) {
            best = c2;
        }
)";

constexpr std::string_view kGlassNormalShaderSuffix = R"(
        if (best.x < closest) {
            float len = sqrt(best.x);
            dist = best.w * len;
            normal = len > 0.0001 ? (-best.w / len) * best.yz : float2(0.0);
        }
    }

    float edge = uGeom.z;
    float power = uGeom.w;
    float coverage = clamp(dist + 0.5, 0.0, 1.0);
    if (dist >= sat) {
        return half4(0.5, 0.5, coverage, 1.0);
    }
    if (dist <= 0.0) {
        float depth = dist / edge;
        if (dist < -2.0) {
            return half4(0.5, 0.5, coverage, depth);
        }
        float slope = dist < -0.001
            ? 1.0
            : edge * 500.0 * (hrOptDepth(dist + 0.001, edge, power) - hrOptDepth(dist - 0.001, edge, power));
        float2 tilt = float2(grid.x >= uGeom.x ? 0.0 : slope * normal.x,
                             grid.y >= uGeom.y ? 0.0 : slope * normal.y);
        float invLen = inversesqrt(dot(tilt, tilt) + 1.0);
        return half4(float2(0.5) + (0.5 * tilt) * invLen, coverage, depth);
    }

    float s = sqrt(dist / edge);
    float t = 0.5 + 0.5 * s;
    float omt = 1.0 - t;
    float sm = t * t * t * (t * (6.0 * t - 15.0) + 10.0);
    float w = clamp(2.0 - 2.0 * sm, 0.0, 1.0);
    float wPow = pow(w, power);
    float depth = 1.0 - wPow;
    if (depth >= 1.0) {
        return half4(0.5, 0.5, coverage, depth);
    }
    float slope;
    if (dist > 0.002 && dist < sat - 0.002) {
        slope = 15.0 * power * (wPow / max(w, 1e-6)) * (t * t * omt * omt) / s;
    } else {
        slope = edge * 500.0 * (hrOptDepth(dist + 0.001, edge, power) - hrOptDepth(dist - 0.001, edge, power));
    }
    float2 tilt = float2(grid.x >= uGeom.x ? 0.0 : slope * normal.x,
                         grid.y >= uGeom.y ? 0.0 : slope * normal.y);
    float invLen = inversesqrt(dot(tilt, tilt) + 1.0);
    return half4(float2(0.5) + (0.5 * tilt) * invLen, coverage, depth);
}
)";

struct GlassGeometry {
    float halfWidth;
    float halfHeight;
    float radius;
};

struct NormalWrite {
    NormalKey key;
    GlassGeometry geometry;
    float edge;
    float power;
    bool failed = false;
    bool usedGpu = false;
};

// Both the generation and the optical power must fit in the last exact-match
// word. The stock power is at most 1000. Geometry and allocation size stay intact.
constexpr int kGenerationStride = 1024;
constexpr unsigned kMaxGeneration = std::numeric_limits<int>::max() / kGenerationStride;
std::atomic<unsigned>& normalGeneration(const NormalKey& key) {
    static std::array<std::atomic<unsigned>, 64> generations{};
    // A failure only invalidates keys in the same bucket. Keep the generation
    // tag itself out of this hash so both lookup and upload select the same one.
    const auto geometry = static_cast<unsigned>(key.circle);
    return generations[(geometry ^ (geometry >> 16) ^ key.radius ^ key.edgeTenths) % generations.size()];
}

struct FailedContext {
    void* context = nullptr;
    NormalKey key{};
    bool multipleKeys = false;
    std::chrono::steady_clock::time_point retryAfter{};
};

class NormalBackoff {
public:
    using Clock = std::chrono::steady_clock;

    bool blocks(void* context, const NormalKey& key) {
        if (!count_) {
            return false;
        }
        if (retryAllAfter_ != Clock::time_point{}) {
            if (Clock::now() < retryAllAfter_) {
                return true;
            }
            count_ = 0;
            retryAllAfter_ = {};
            return false;
        }
        const auto entry = find(context);
        return entry && (entry->multipleKeys || entry->key == key) && Clock::now() < entry->retryAfter;
    }

    void failed(void* context, const NormalKey& key, Clock::time_point now) {
        const auto deadline = now + std::chrono::seconds(1);
        auto entry = find(context);
        if (!entry) {
            if (count_ < entries_.size()) {
                entry = &entries_[count_++];
            } else {
                entry = &*std::min_element(entries_.begin(), entries_.end(),
                    [](const auto& a, const auto& b) { return a.retryAfter < b.retryAfter; });
                if (entry->retryAfter > now) {
                    // All four contexts failed during this second. Prevent an
                    // incompatible backend cycling through contexts every frame.
                    retryAllAfter_ = deadline;
                    return;
                }
            }
        }
        const bool multiple = entry->context == context && entry->retryAfter > now && entry->key != key;
        *entry = {context, key, multiple, deadline};
    }

    void succeeded(void* context, const NormalKey& key) {
        if (auto entry = find(context); entry && (entry->multipleKeys || entry->key == key)) {
            *entry = entries_[--count_];
        }
    }

private:
    FailedContext* find(void* context) {
        for (std::size_t i = 0; i < count_; ++i) {
            if (entries_[i].context == context) {
                return &entries_[i];
            }
        }
        return nullptr;
    }

    std::array<FailedContext, 4> entries_{};
    std::size_t count_ = 0;
    Clock::time_point retryAllAfter_{};
};

thread_local NormalBackoff normalBackoff;
thread_local const GlassGeometry* activeGeometry;
thread_local NormalWrite* activeNormalWrite;

template<typename T>
T readValue(const void* address, size_t offset = 0) {
    T value;
    std::memcpy(&value, static_cast<const std::byte*>(address) + offset, sizeof(value));
    return value;
}

template<typename T>
void writeValue(void* address, size_t offset, T value) {
    std::memcpy(static_cast<std::byte*>(address) + offset, &value, sizeof(value));
}

bool readGlassGeometry(const Rect& destination, const void* material, bool offscreen, GlassGeometry& out) {
    const Rect clip = readValue<Rect>(material, kGlassClipBounds);
    const float clipWidth = clip.right - clip.left;
    const float clipHeight = clip.bottom - clip.top;
    if (!std::isfinite(clipWidth) || !std::isfinite(clipHeight)) {
        return false;
    }
    const bool hasClip = clipWidth * clipHeight > 1.0f;
    const float width = hasClip ? clipWidth : destination.right - destination.left;
    const float height = hasClip ? clipHeight : destination.bottom - destination.top;
    const float halfShortSide = 0.5f * std::min(width, height);
    const float radius = readValue<float>(material, kGlassRadius);
    const float scaleX = offscreen ? 1.0f : readValue<float>(material, kGlassScaleX);
    const float scaleY = offscreen ? 1.0f : readValue<float>(material, kGlassScaleY);
    if (!std::isfinite(width) || !std::isfinite(height) || !std::isfinite(radius) ||
        !std::isfinite(scaleX) || !std::isfinite(scaleY) || halfShortSide < 2.0f ||
        radius <= 0.0f || scaleX <= 0.0f || scaleY <= 0.0f ||
        (width == height && radius >= halfShortSide)) {
        return false;
    }
    const float scale = std::min(scaleX, scaleY);
    out = {width * 0.5f * scale, height * 0.5f * scale, std::min(radius, halfShortSide) * scale};
    return std::isfinite(out.halfWidth) && std::isfinite(out.halfHeight) &&
           out.radius >= 2.0f && out.radius < static_cast<float>(kTextureLimit);
}

Float4Uniform cubicPolynomial(float p0, float p1, float p2, float p3) {
    return {p3 - 3.0f * p2 + 3.0f * p1 - p0,
            3.0f * (p2 - 2.0f * p1 + p0),
            3.0f * (p1 - p0),
            p0};
}

Float4Uniform inwardChordPlane(Point a, Point b, float flatDistance) {
    const float dx = b.x - a.x;
    const float dy = b.y - a.y;
    const float invLen = 1.0f / std::max(std::hypot(dx, dy), 1e-6f);
    const float nx = -dy * invLen;
    const float ny = dx * invLen;
    return {nx, ny, a.x * nx + a.y * ny + flatDistance, 0.0f};
}

const void* glassNormalEffect(bool singleSegment) {
    struct Variant {
        std::once_flag once;
        const void* effect = nullptr;
    };
    static std::array<Variant, 2> variants;
    auto& slot = variants[singleSegment ? 1 : 0];
    std::call_once(slot.once, [&] {
        const auto mid = singleSegment ? kGlassNormalSingleSeg : kGlassNormalMultiSeg;
        const std::array pieces{kGlassNormalShaderPrefix, kGlassNormalProjections,
                                kGlassNormalMainPrefix, mid, kGlassNormalShaderSuffix};
        std::size_t length = 0;
        for (const auto piece : pieces) {
            length += piece.size();
        }
        std::unique_ptr<char[]> source(new (std::nothrow) char[length]);
        if (!source) {
            return;
        }
        char* next = source.get();
        for (const auto piece : pieces) {
            std::memcpy(next, piece.data(), piece.size());
            next += piece.size();
        }
        void* skString = nullptr;
        makeString(&skString, source.get(), length);
        auto result = makeShaderEffect(&skString);
        destroyString(&skString);
        if (!result.effect) {
            if (result.error) {
                const auto* message = static_cast<const char*>(result.error) + kStringData;
                __android_log_print(ANDROID_LOG_WARN, kLogTag,
                                    "MiGlass GPU normal shader failed: %.160s", message);
            }
            gpuShaderFailed.store(true, std::memory_order_release);
            return;
        }
        // Keep the compiled SkRuntimeEffect alive for the lifetime of this process.
        auto* permanent = new (std::nothrow) ShaderResult();
        if (!permanent) {
            gpuShaderFailed.store(true, std::memory_order_release);
            return;
        }
        permanent->effect = std::exchange(result.effect, nullptr);
        slot.effect = permanent->effect;
    });
    return slot.effect;
}

bool drawNormalGpu(SkCanvas* canvas, const NormalWrite& request) {
    using Clock = std::chrono::steady_clock;
    static thread_local Clock::time_point retryAfter{};
    if (!gpuPathAvailable || gpuShaderFailed.load(std::memory_order_acquire) ||
        (retryAfter != Clock::time_point{} && Clock::now() < retryAfter)) {
        return false;
    }
    const auto& g = request.geometry;
    const float sat = kDepthSaturation * request.edge;
    // Depth can saturate before the half-pixel coverage ramp has finished.
    const float flatDistance = std::max(sat, 0.5f);
    const bool singleSegment = flatDistance < kSingleCubicGuard * g.radius;
    const void* effect = glassNormalEffect(singleSegment);
    if (!effect) {
        return false;
    }
    std::array<Point, 10> tl;
    if (!buildTopLeftCorner(g.halfWidth, g.halfHeight, g.radius, tl)) {
        return false;
    }
    const NormalUniforms uniforms{
        {g.halfWidth, g.halfHeight, request.edge, request.power},
        {tl[9].x, tl[0].y, singleSegment ? 1.0f : 0.0f, sat},
        {tl[3].x, tl[3].y, tl[6].x, tl[6].y},
        cubicPolynomial(tl[0].y, tl[1].y, tl[2].y, tl[3].y),
        cubicPolynomial(tl[6].x, tl[7].x, tl[8].x, tl[9].x),
        cubicPolynomial(tl[3].x, tl[4].x, tl[5].x, tl[6].x),
        cubicPolynomial(tl[3].y, tl[4].y, tl[5].y, tl[6].y),
        inwardChordPlane(tl[0], tl[3], flatDistance),
        inwardChordPlane(tl[3], tl[6], flatDistance),
        inwardChordPlane(tl[6], tl[9], flatDistance),
    };

    const HwuiTraceSection trace("HRC MiGlass normal gpu");
    DataRef data = dataMakeWithCopy(&uniforms, sizeof(uniforms));
    if (!data.data) {
        return false;
    }
    ShaderRef shader = makeRuntimeShader(effect, std::move(data), {nullptr, 0}, nullptr);
    if (!shader.shader) {
        retryAfter = Clock::now() + std::chrono::seconds(1);
        return false;
    }
    retryAfter = {};
    LocalPaint paint;
    paintSetBlendMode(paint.ptr(), kBlendModeSrc);
    paintSetShader(paint.ptr(), std::move(shader));
    canvasDrawPaint(canvas, paint.ptr());
    return true;
}

// --- Optimized CPU fallback path (used only if GPU shader symbols are unavailable) ---

Point evaluateCubic(const Point* control, float t) {
    const float s = 1.0f - t;
    const float b0 = s * s * s;
    const float b1 = 3.0f * s * s * t;
    const float b2 = 3.0f * s * t * t;
    const float b3 = t * t * t;
    return {b0 * control[0].x + b1 * control[1].x + b2 * control[2].x + b3 * control[3].x,
            b0 * control[0].y + b1 * control[1].y + b2 * control[2].y + b3 * control[3].y};
}

struct EdgeSegment {
    Point start;
    Point delta;
    float inverseLengthSquared;
};

struct CornerCurve {
    std::array<EdgeSegment, 3 * kSubdivisions> segments;
    float leftTangent;
    float topTangent;
};

bool flattenCorner(const GlassGeometry& geometry, CornerCurve& result) {
    std::array<Point, 10> topLeft;
    if (!buildTopLeftCorner(geometry.halfWidth, geometry.halfHeight, geometry.radius, topLeft)) {
        return false;
    }

    result.leftTangent = topLeft[0].y;
    result.topTangent = topLeft[9].x;
    Point last = topLeft[0];
    size_t index = 0;
    for (size_t bezier = 0; bezier < 3; ++bezier) {
        for (int i = 1; i <= kSubdivisions; ++i) {
            const Point next = evaluateCubic(topLeft.data() + bezier * 3, i / float{kSubdivisions});
            const Point delta{next.x - last.x, next.y - last.y};
            const float lengthSquared = delta.x * delta.x + delta.y * delta.y;
            if (!(lengthSquared > 0.0f)) {
                return false;
            }
            result.segments[index++] = {last, delta, 1.0f / lengthSquared};
            last = next;
        }
    }
    return true;
}

struct EdgeDistance {
    float insideDistance;
    Point outward;
};

Point offsetFromSegment(const EdgeSegment& segment, float x, float y) {
    const float dx = x - segment.start.x;
    const float dy = y - segment.start.y;
    const float along = std::clamp((dx * segment.delta.x + dy * segment.delta.y) *
                                       segment.inverseLengthSquared, 0.0f, 1.0f);
    return {dx - along * segment.delta.x, dy - along * segment.delta.y};
}

float lengthSquared(Point point) {
    return point.x * point.x + point.y * point.y;
}

EdgeDistance straightEdgeAt(const CornerCurve& curve, float x, float y) {
    const bool top = x >= curve.topTangent;
    if (y >= curve.leftTangent && (!top || x < y)) {
        return {x, {-1.0f, 0.0f}};
    }
    return top ? EdgeDistance{y, {0.0f, -1.0f}} : EdgeDistance{INFINITY, {}};
}

EdgeDistance curvedEdgeAt(const EdgeSegment& segment, float x, float y, float squared, Point offset) {
    const bool inside = segment.delta.x * (y - segment.start.y) -
                        segment.delta.y * (x - segment.start.x) >= 0.0f;
    const float distance = std::sqrt(squared);
    const float sign = inside ? 1.0f : -1.0f;
    const float normalScale = distance > 0.0001f ? -sign / distance : 0.0f;
    return {sign * distance, {normalScale * offset.x, normalScale * offset.y}};
}

float opticalDepth(float distance, float edge, float power) {
    if (distance <= 0.0f) {
        return distance / edge;
    }
    if (distance >= kDepthSaturation * edge) {
        return 1.0f;
    }
    const float t = 0.5f + 0.5f * std::sqrt(distance / edge);
    const float smoother = t * t * t * (t * (6.0f * t - 15.0f) + 10.0f);
    return 1.0f - std::pow(std::clamp(2.0f - 2.0f * smoother, 0.0f, 1.0f), power);
}

using Half = _Float16;
struct NormalPixel {
    Half normalX;
    Half normalY;
    Half coverage;
    Half depth;
};
static_assert(sizeof(NormalPixel) == 8);

NormalPixel encodeNormalPixel(const NormalWrite& request, EdgeDistance nearest, bool clampX, bool clampY) {
    const float d = nearest.insideDistance;
    const float coverage = std::clamp(d + 0.5f, 0.0f, 1.0f);
    const float sat = kDepthSaturation * request.edge;
    if (d >= sat) {
        return {Half{0.5f}, Half{0.5f}, static_cast<Half>(coverage), Half{1.0f}};
    }
    float depth;
    float slope;
    if (d <= 0.0f) {
        depth = d / request.edge;
        if (d < -2.0f) {
            return {Half{0.5f}, Half{0.5f}, static_cast<Half>(coverage), static_cast<Half>(depth)};
        }
        slope = d < -0.001f
            ? 1.0f
            : request.edge * 500.0f *
                  (opticalDepth(d + 0.001f, request.edge, request.power) -
                   opticalDepth(d - 0.001f, request.edge, request.power));
    } else {
        const float s = std::sqrt(d / request.edge);
        const float t = 0.5f + 0.5f * s;
        const float omt = 1.0f - t;
        const float smoother = t * t * t * (t * (6.0f * t - 15.0f) + 10.0f);
        const float w = std::clamp(2.0f - 2.0f * smoother, 0.0f, 1.0f);
        const float wPow = std::pow(w, request.power);
        depth = 1.0f - wPow;
        if (depth >= 1.0f) {
            return {Half{0.5f}, Half{0.5f}, static_cast<Half>(coverage), static_cast<Half>(depth)};
        }
        if (d > 0.002f && d < sat - 0.002f) {
            slope = 15.0f * request.power * (wPow / std::max(w, 1e-6f)) * (t * t * omt * omt) / s;
        } else {
            slope = request.edge * 500.0f *
                (opticalDepth(d + 0.001f, request.edge, request.power) -
                 opticalDepth(d - 0.001f, request.edge, request.power));
        }
    }
    const float dx = clampX ? 0.0f : slope * nearest.outward.x;
    const float dy = clampY ? 0.0f : slope * nearest.outward.y;
    const float inverseLength = 1.0f / std::sqrt(dx * dx + dy * dy + 1.0f);
    return {static_cast<Half>(0.5f + 0.5f * dx * inverseLength),
            static_cast<Half>(0.5f + 0.5f * dy * inverseLength),
            static_cast<Half>(coverage), static_cast<Half>(depth)};
}

using Float4 = float __attribute__((ext_vector_type(4)));
using Int4 = int __attribute__((ext_vector_type(4)));

void encodeNormalPixels4(const NormalWrite& request, const CornerCurve& curve, float gridX, float gridY,
                         const EdgeSegment* segments, size_t count, const NormalPixel* left,
                         NormalPixel top, NormalPixel* output, int remaining) {
    const auto& geometry = request.geometry;
    const float y = std::min(gridY, geometry.halfHeight);
    const Float4 grid{gridX, gridX + 1, gridX + 2, gridX + 3};
    const Float4 xs = __builtin_elementwise_min(grid, Float4(geometry.halfWidth));
    const float outsideY = std::max(y - curve.leftTangent, 0.0f);
    const float flatDistance = std::max(kDepthSaturation * request.edge, 0.5f);
    std::array<EdgeDistance, 4> straight;
    Float4 closestSquared;
    Int4 active;
    for (int lane = 0; lane < 4; ++lane) {
        straight[lane] = straightEdgeAt(curve, xs[lane], y);
        closestSquared[lane] = straight[lane].insideDistance * straight[lane].insideDistance;
        const float outsideX = std::max(xs[lane] - curve.topTangent, 0.0f);
        active[lane] = -(outsideX * outsideX + outsideY * outsideY <
                         std::min(closestSquared[lane], flatDistance * flatDistance));
    }

    Int4 closestIndex = Int4(-1);
    Float4 closestOffsetX{};
    Float4 closestOffsetY{};
    if (__builtin_reduce_or(active)) {
        closestSquared = active ? closestSquared : Float4(0.0f);
        for (size_t i = 0; i < count; ++i) {
            const auto& segment = segments[i];
            const auto dx = xs - segment.start.x;
            const float dy = y - segment.start.y;
            const auto projection = (dx * segment.delta.x + dy * segment.delta.y) *
                                    segment.inverseLengthSquared;
            const auto along = __builtin_elementwise_min(
                __builtin_elementwise_max(projection, Float4(0.0f)), Float4(1.0f));
            const auto offsetX = dx - along * segment.delta.x;
            const auto offsetY = dy - along * segment.delta.y;
            const auto squared = offsetX * offsetX + offsetY * offsetY;
            const auto better = squared < closestSquared;
            closestSquared = better ? squared : closestSquared;
            closestOffsetX = better ? offsetX : closestOffsetX;
            closestOffsetY = better ? offsetY : closestOffsetY;
            closestIndex = better ? Int4(static_cast<int>(i)) : closestIndex;
        }
    }

    for (int lane = 0; lane < remaining; ++lane) {
        if (closestIndex[lane] < 0 && std::isfinite(straight[lane].insideDistance)) {
            output[lane] = straight[lane].outward.y == -1.0f ? top : left[lane];
            continue;
        }
        auto nearest = straight[lane];
        if (closestIndex[lane] >= 0) {
            nearest = curvedEdgeAt(segments[closestIndex[lane]], xs[lane], y, closestSquared[lane],
                                   {closestOffsetX[lane], closestOffsetY[lane]});
        }
        output[lane] = encodeNormalPixel(request, nearest, grid[lane] >= geometry.halfWidth,
                                         gridY >= geometry.halfHeight);
    }
}

bool makeNormalWrite(const GlassGeometry& shape, const NormalKey& stock, NormalWrite& output) {
    if ((stock.circle != 0 && stock.circle != 1) || stock.radius != std::lround(shape.radius) ||
        stock.radius < 2 || stock.radius >= kTextureLimit ||
        stock.edgeTenths < 5 || stock.edgeTenths > 1280 ||
        stock.powerHundredths <= 0 || stock.powerHundredths > 1000) {
        return false;
    }
    const float edge = stock.edgeTenths / 10.0f;
    const float sat = kDepthSaturation * edge;
    const auto quantize = [](float length) { return static_cast<int>(std::round(length * kGeometrySubpixels)); };
    // Extension saturates at 2*r and optical edge saturates at 0.85*edge; clamping
    // past both produces identical pixels while sharing cache entries across sizes.
    const float saturate = std::max(2.0f * shape.radius, sat + 1.0f);
    const int qw = quantize(std::min(shape.halfWidth, saturate));
    const int qh = quantize(std::min(shape.halfHeight, saturate));
    const int qr = std::min({quantize(shape.radius), qw, qh});
    const GlassGeometry geometry{qw / float{kGeometrySubpixels}, qh / float{kGeometrySubpixels},
                                 qr / float{kGeometrySubpixels}};
    const float topTangent = geometry.radius + (2.0f / 3.0f) *
        std::clamp(geometry.halfWidth - geometry.radius, 0.0f, geometry.radius);
    const float leftTangent = geometry.radius + (2.0f / 3.0f) *
        std::clamp(geometry.halfHeight - geometry.radius, 0.0f, geometry.radius);
    // Beyond max(tangent, 0.85*edge) on each axis, every pixel matches the clamped
    // straight-edge border under CLAMP_TO_EDGE bilinear sampling.
    const float activeX = std::min(geometry.halfWidth, std::max(topTangent, sat));
    const float activeY = std::min(geometry.halfHeight, std::max(leftTangent, sat));
    const int size = static_cast<int>(std::ceil(std::max(activeX, activeY))) + 3;
    if (size > kTextureLimit || qw >= 32768 || qh >= 65536 || qr <= 0 ||
        (qw == qh && qr == qw)) {
        return false;
    }

    // OEM keys are 4 exact 32-bit compares. A negative first word isolates the
    // new field while retaining the stock allocation, context lifetime and LRU.
    const NormalKey custom{-1 - ((qw << 16) | qh), size - 3,
                           (qr << 16) | stock.edgeTenths, stock.powerHundredths};
    output = {custom, geometry, edge, stock.powerHundredths / 100.0f};
    return true;
}

int uniqueSampleCount(float halfExtent, int size) {
    return std::min(size, static_cast<int>(std::ceil(halfExtent - 0.5f)) + 1);
}

void rasterNormalPixels(const NormalWrite& request, const CornerCurve& curve,
                        NormalPixel* pixels, int size) {
    const auto& geometry = request.geometry;
    const int width = uniqueSampleCount(geometry.halfWidth, size);
    const int height = uniqueSampleCount(geometry.halfHeight, size);
    const int tileSize = request.edge >= 15.0f && request.edge < 32.0f ? 4 : 8;
    const float flatDistance = std::max(kDepthSaturation * request.edge, 0.5f);
    const float flatSquared = flatDistance * flatDistance;
    constexpr NormalPixel flat{0.5f, 0.5f, 1.0f, 1.0f};
    std::array<NormalPixel, kTextureLimit> topPixels;
    std::array<NormalPixel, kTextureLimit> leftPixels;
    for (int y = 0; y < height; ++y) {
        const float pos = std::min(y + 0.5f, geometry.halfHeight);
        topPixels[y] = encodeNormalPixel(request, {pos, {0.0f, -1.0f}}, false,
                                         y + 0.5f >= geometry.halfHeight);
    }
    for (int x = 0; x < width; ++x) {
        const float pos = std::min(x + 0.5f, geometry.halfWidth);
        leftPixels[x] = encodeNormalPixel(request, {pos, {-1.0f, 0.0f}},
                                          x + 0.5f >= geometry.halfWidth, false);
    }

    for (int y = 0; y < height; y += tileSize) {
        const int endY = std::min(y + tileSize, height);
        const float minY = std::min(y + 0.5f, geometry.halfHeight);
        const float maxY = std::min(endY - 0.5f, geometry.halfHeight);
        const float centerY = 0.5f * (minY + maxY);
        const float belowCurve = std::max(minY - curve.leftTangent, 0.0f);
        for (int x = 0; x < width; x += tileSize) {
            const int endX = std::min(x + tileSize, width);
            const float minX = std::min(x + 0.5f, geometry.halfWidth);
            const float maxX = std::min(endX - 0.5f, geometry.halfWidth);
            const float rightOfCurve = std::max(minX - curve.topTangent, 0.0f);
            const float outsideSquared = rightOfCurve * rightOfCurve + belowCurve * belowCurve;
            if (minX >= curve.topTangent && (maxY < curve.leftTangent || minX >= maxY) &&
                outsideSquared >= std::min(maxY * maxY, flatSquared)) {
                for (int row = y; row < endY; ++row) {
                    std::fill(pixels + size * row + x, pixels + size * row + endX, topPixels[row]);
                }
                continue;
            }
            if (minY >= curve.leftTangent && (maxX < curve.topTangent || minY > maxX) &&
                outsideSquared >= std::min(maxX * maxX, flatSquared)) {
                for (int row = y; row < endY; ++row) {
                    std::copy(leftPixels.data() + x, leftPixels.data() + endX, pixels + size * row + x);
                }
                continue;
            }

            const float centerX = 0.5f * (minX + maxX);
            const float halfDiagonal = std::sqrt(lengthSquared({maxX - centerX, maxY - centerY}));
            const float straight = straightEdgeAt(curve, centerX, centerY).insideDistance;
            float closest = straight * straight;
            float nearestSquared = INFINITY;
            bool inside = true;
            std::array<float, 3 * kSubdivisions> centerDistances;
            for (size_t i = 0; i < curve.segments.size(); ++i) {
                const auto& segment = curve.segments[i];
                const float squared = lengthSquared(offsetFromSegment(segment, centerX, centerY));
                centerDistances[i] = squared;
                nearestSquared = std::min(nearestSquared, squared);
                if (squared < closest) {
                    closest = squared;
                    inside = segment.delta.x * (centerY - segment.start.y) -
                             segment.delta.y * (centerX - segment.start.x) >= 0.0f;
                }
            }
            const float flatThreshold = flatDistance + halfDiagonal;
            if (inside && closest >= flatThreshold * flatThreshold) {
                for (int row = y; row < endY; ++row) {
                    std::fill(pixels + size * row + x, pixels + size * row + endX, flat);
                }
                continue;
            }

            const float limit = std::sqrt(nearestSquared) + 2.0f * halfDiagonal + 0.001f;
            const float limitSquared = limit * limit;
            std::array<EdgeSegment, 3 * kSubdivisions> candidates;
            size_t count = 0;
            for (size_t i = 0; i < curve.segments.size(); ++i) {
                if (centerDistances[i] <= limitSquared) {
                    candidates[count++] = curve.segments[i];
                }
            }
            for (int row = y; row < endY; ++row) {
                for (int col = x; col < endX; col += 4) {
                    encodeNormalPixels4(request, curve, col + 0.5f, row + 0.5f, candidates.data(),
                                        count, leftPixels.data() + col, topPixels[row],
                                        pixels + size * row + col, std::min(4, endX - col));
                }
            }
        }
    }

    for (int y = 0; y < height; ++y) {
        auto* row = pixels + size * y;
        std::fill(row + width, row + size, row[width - 1]);
    }
    for (int y = height; y < size; ++y) {
        std::copy_n(pixels + size * (height - 1), size, pixels + size * y);
    }
}

bool uploadNormalPixels(SkCanvas* canvas, NormalWrite& request) {
    const ImageInfo info = imageInfo(canvas);
    const int size = request.key.radius + 3;
    if (info.width != size || info.height != size || info.colorType != kGlassColorType) {
        return false;
    }
    if (drawNormalGpu(canvas, request)) {
        request.usedGpu = true;
        return true;
    }
    CornerCurve curve;
    if (!flattenCorner(request.geometry, curve)) {
        return false;
    }
    const size_t pixels = size_t{static_cast<unsigned>(size)} * size;
    static thread_local std::vector<NormalPixel> buffer;
    if (buffer.size() < pixels) {
        buffer.resize(pixels);
    }
    {
        const HwuiTraceSection trace("HRC MiGlass normal raster");
        rasterNormalPixels(request, curve, buffer.data(), size);
    }
    const HwuiTraceSection trace("HRC MiGlass normal pixels");
    return writePixels(canvas, &info, buffer.data(), static_cast<size_t>(size) * sizeof(NormalPixel), 0, 0);
}

void tuneNormalCacheIfVerified(void* cache) {
    if (!cacheTuningVerified || !cache) {
        return;
    }
    if (readValue<size_t>(cache, kCacheMaxCountOffset) == kStockCacheMaxCount &&
        readValue<size_t>(cache, kCacheMaxMemoryOffset) == kStockCacheMaxMemory) {
        writeValue<size_t>(cache, kCacheMaxCountOffset, kTunedCacheMaxCount);
        writeValue<size_t>(cache, kCacheMaxMemoryOffset, kTunedCacheMaxMemory);
        if (hwuiDiagnosticsEnabled()) {
            __android_log_print(ANDROID_LOG_DEBUG, kLogTag,
                                "Tuned MiGlass normal LRU cache: %zu -> %zu entries (%zu MB)",
                                kStockCacheMaxCount, kTunedCacheMaxCount,
                                kTunedCacheMaxMemory >> 20);
        }
    }
}

void replaceDrawNormal(void* self, SkCanvas* canvas, const NormalKey* key) {
    auto* request = activeNormalWrite;
    if (request && *key == request->key) {
        const HwuiTraceSection trace("HRC MiGlass normal upload");
        request->failed = request->failed || !canvas || !uploadNormalPixels(canvas, *request);
        if (request->failed) {
            // Invalidate before returning to the OEM cache: it may publish an
            // image even when its void draw callback failed to write pixels.
            unsigned generation = static_cast<unsigned>(key->powerHundredths) / kGenerationStride;
            const unsigned next = generation + 1;
            normalGeneration(*key).compare_exchange_strong(generation, next, std::memory_order_acq_rel);
        } else {
            const auto reports = uploadReports.load(std::memory_order_relaxed);
            if (reports < 3 && hwuiDiagnosticsEnabled() &&
                uploadReports.fetch_add(1, std::memory_order_relaxed) < 3) {
                __android_log_print(ANDROID_LOG_DEBUG, kLogTag,
                                    "Rendered MiGlass normals %.1fx%.1f r=%.2f map=%d gpu=%d",
                                    2 * request->geometry.halfWidth, 2 * request->geometry.halfHeight,
                                    request->geometry.radius, request->key.radius + 3,
                                    request->usedGpu);
            }
        }
        return;
    }
    if (canvas) {
        reinterpret_cast<DrawNormal>(originalDrawNormal)(self, canvas, key);
    }
}

ImageRef replaceFindNormalImage(void* self, void* context, const NormalKey* key) {
    const auto original = reinterpret_cast<FindNormalImage>(originalFindNormalImage);
    NormalWrite request;
    if (activeGeometry && context && makeNormalWrite(*activeGeometry, *key, request)) {
        const auto geometryKey = request.key;
        if (normalBackoff.blocks(context, geometryKey)) {
            return original(self, context, key);
        }
        auto& generationSlot = normalGeneration(request.key);
        const unsigned generation = generationSlot.load(std::memory_order_acquire);
        if (generation > kMaxGeneration) {
            return original(self, context, key);
        }
        request.key.powerHundredths += static_cast<int>(generation) * kGenerationStride;
        tuneNormalCacheIfVerified(self);
        const HwuiTraceSection trace("HRC MiGlass normal lookup");
        auto* previous = std::exchange(activeNormalWrite, &request);
        ImageRef result = original(self, context, &request.key);
        activeNormalWrite = previous;
        if (request.failed) {
            normalBackoff.failed(context, geometryKey, NormalBackoff::Clock::now());
            if (generation == 0) {
                __android_log_write(ANDROID_LOG_WARN, kLogTag, "MiGlass normal upload failed; retrying later");
            }
        } else if (result.image && generation == generationSlot.load(std::memory_order_acquire)) {
            normalBackoff.succeeded(context, geometryKey);
            return result;
        }
    }
    return original(self, context, key);
}

template<typename CallOriginal>
void runDrawImage(SkCanvas* canvas, const Rect* destination, const ImageRef* normal,
                  const void* material, bool offscreen, CallOriginal callOriginal) {
    GlassGeometry geometry;
    const bool useField = glassHooksActive.load(std::memory_order_acquire) && canvas &&
                          destination && material && normal && !normal->image &&
                          readGlassGeometry(*destination, material, offscreen, geometry);
    if (destination && material && traceReports.load(std::memory_order_relaxed) < 12 &&
        hwuiDiagnosticsEnabled() &&
        traceReports.fetch_add(1, std::memory_order_relaxed) < 12) {
        const auto clip = readValue<Rect>(material, kGlassClipBounds);
        __android_log_print(ANDROID_LOG_DEBUG, kLogTag,
                            "MiGlass geometry %.1fx%.1f clip %.1fx%.1f r=%.1f map=%d candidate=%d",
                            destination->right - destination->left,
                            destination->bottom - destination->top, clip.right - clip.left,
                            clip.bottom - clip.top, readValue<float>(material, kGlassRadius),
                            normal && normal->image, useField);
    }
    const auto* previous = std::exchange(activeGeometry, useField ? &geometry : nullptr);
    callOriginal();
    activeGeometry = previous;
}

void replaceDrawImage12(void* self, SkCanvas* canvas, const Rect* source, const Rect* destination,
                        const void* extension, const ImageRef* refraction, const ImageRef* blur,
                        const ImageRef* mask, const ImageRef* normal, SkPaint* paint,
                        const void* material, bool offscreen) {
    runDrawImage(canvas, destination, normal, material, offscreen, [&] {
        reinterpret_cast<DrawImage12>(originalDrawImage)(self, canvas, source, destination, extension,
                                                         refraction, blur, mask, normal, paint,
                                                         material, offscreen);
    });
}

void replaceDrawImage11(void* self, SkCanvas* canvas, const Rect* source, const Rect* destination,
                        const void* extension, const ImageRef* refraction, const ImageRef* blur,
                        const ImageRef* mask, const ImageRef* normal, SkPaint* paint,
                        const void* material) {
    runDrawImage(canvas, destination, normal, material, false, [&] {
        reinterpret_cast<DrawImage11>(originalDrawImage)(self, canvas, source, destination, extension,
                                                         refraction, blur, mask, normal, paint,
                                                         material);
    });
}

} // namespace

InstallResult installGlassNormalHooks(const HookBackend& backend, const HwuiProfile& profile) {
    if (glassHooksActive.load(std::memory_order_acquire)) {
        return InstallResult::Installed;
    }
    auto* drawImageTarget = profile.get(HwuiFunction::GlassDraw);
    auto* findNormalTarget = profile.get(HwuiFunction::GlassLookup);
    auto* drawNormalEntry = profile.get<std::byte*>(HwuiFunction::GlassNormal);
    imageInfo = profile.get<GetImageInfo>(HwuiFunction::ImageInfo);
    writePixels = profile.get<WritePixels>(HwuiFunction::WritePixels);
    destroyImageInfo = profile.get<decltype(destroyImageInfo)>(HwuiFunction::DestroyImageInfo);
    releaseImage = profile.get<decltype(releaseImage)>(HwuiFunction::ReleaseImage);
    if (!drawImageTarget || !findNormalTarget || !drawNormalEntry || !imageInfo || !writePixels ||
        !destroyImageInfo || !releaseImage ||
        profile.size(HwuiFunction::GlassDraw) < 16U ||
        profile.size(HwuiFunction::GlassLookup) < 16U ||
        profile.size(HwuiFunction::GlassNormal) < 16U) {
        return InstallResult::Skipped;
    }
    // Skip a leading `cbz x1, ...` null-Canvas branch when present so the hook lands on the body prologue.
    const bool skipLeadingNullCheck =
        (readValue<uint32_t>(drawNormalEntry) & 0xff00001fU) == 0xb4000001U;
    if (skipLeadingNullCheck && profile.size(HwuiFunction::GlassNormal) < 20U) {
        return InstallResult::Skipped;
    }
    auto* drawNormalTarget = drawNormalEntry + (skipLeadingNullCheck ? 4 : 0);

    makeString = profile.get<MakeString>(HwuiFunction::StringCreate);
    destroyString = profile.get<DestroyString>(HwuiFunction::StringDestroy);
    makeShaderEffect = profile.get<MakeShaderEffect>(HwuiFunction::ShaderCreate);
    destroyEffectResult = profile.get<decltype(destroyEffectResult)>(HwuiFunction::ShaderDestroy);
    makeRuntimeShader = profile.get<MakeRuntimeShader>(HwuiFunction::MakeShader);
    dataMakeWithCopy = profile.get<DataMakeWithCopy>(HwuiFunction::DataMakeWithCopy);
    releaseData = profile.get<decltype(releaseData)>(HwuiFunction::DataRelease);
    paintReset = profile.get<PaintReset>(HwuiFunction::PaintReset);
    paintDestroy = profile.get<PaintDestroy>(HwuiFunction::PaintDestroy);
    paintSetShader = profile.get<PaintSetShader>(HwuiFunction::PaintSetShader);
    paintSetBlendMode = profile.get<PaintSetBlendMode>(HwuiFunction::PaintSetBlendMode);
    canvasDrawPaint = profile.get<CanvasDrawPaint>(HwuiFunction::DrawPaint);
    gpuPathAvailable = makeString && destroyString && makeShaderEffect && destroyEffectResult &&
                       makeRuntimeShader && dataMakeWithCopy && releaseData &&
                       paintReset && paintDestroy && paintSetShader &&
                       paintSetBlendMode && canvasDrawPaint;

    cacheTuningVerified = profile.glassCacheTunable;

    void* drawImageReplacement = profile.glassHasOffscreen
        ? reinterpret_cast<void*>(replaceDrawImage12)
        : reinterpret_cast<void*>(replaceDrawImage11);

    struct Hook {
        void* target;
        void* replacement;
        void** original;
    };
    const std::array hooks{
        Hook{drawNormalTarget, reinterpret_cast<void*>(replaceDrawNormal), &originalDrawNormal},
        Hook{findNormalTarget, reinterpret_cast<void*>(replaceFindNormalImage), &originalFindNormalImage},
        Hook{drawImageTarget, drawImageReplacement, &originalDrawImage},
    };
    for (size_t i = 0; i < hooks.size(); ++i) {
        const auto& hook = hooks[i];
        const int result = backend.hook(hook.target, hook.replacement, hook.original);
        if (result != 0) {
            for (size_t j = i; j > 0; --j) {
                backend.unhook(hooks[j - 1].target);
            }
            __android_log_print(ANDROID_LOG_WARN, kLogTag, "MiGlass normal hook %zu failed (%d)", i, result);
            return InstallResult::Failed;
        }
    }
    glassHooksActive.store(true, std::memory_order_release);
    return InstallResult::Installed;
}

} // namespace hyperround
