#include "material_bloom.h"

#include "bloom_shader_anchors.h"
#include "continuous_shape.h"

#include <android/log.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace {

using hyperround::Point;
using hyperround::Rect;

constexpr char kLogTag[] = "HyperRoundCorners";
constexpr std::size_t kCornerRadii = 84;
constexpr std::size_t kSmoothCorners = 100;
constexpr std::size_t kBloomParamSize = 104;
constexpr std::size_t kFilterEffect = 16;
constexpr std::size_t kFilterSize = 24;
constexpr std::size_t kStringData = 8;
constexpr int kExtensionSteps = 4096;

struct ShaderResult {
    void* effect = nullptr;
    const void* error = nullptr;

    ShaderResult() = default;
    ShaderResult(const ShaderResult&) = delete;
    ShaderResult& operator=(const ShaderResult&) = delete;
    ~ShaderResult();
};

// On AArch64, each SkRect is a four-float aggregate. The nontrivial image
// smart pointer and the 104-byte BloomStrokeParam are passed indirectly.
using DrawBloomImage = void (*)(void*, void*, Rect, Rect, const void*, void*, void*);
using MakeString = void (*)(void*, const char*, std::size_t);
using DestroyString = void (*)(void*);
using MakeShaderEffect = ShaderResult (*)(void*);
using DestroyEffectResult = void (*)(ShaderResult*);

void* originalDrawBloomImage;
MakeString makeString;
DestroyString destroyString;
MakeShaderEffect makeShaderEffect;
DestroyEffectResult destroyEffectResult;
std::string_view stockShader;
std::atomic_flag effectReported;

ShaderResult::~ShaderResult() {
    if (effect || error) {
        destroyEffectResult(this);
    }
}

template <typename T>
T readValue(const void* address, std::size_t offset = 0) {
    T value;
    std::memcpy(&value, static_cast<const std::byte*>(address) + offset, sizeof(value));
    return value;
}

struct Shape {
    int longExtension;
    int shortExtension;

    bool operator==(const Shape&) const = default;
};

using Effect = std::shared_ptr<const ShaderResult>;

struct CachedEffect {
    Shape shape{};
    Effect shader;
    std::uint64_t accessed = 0;
};

class ShapeEffects {
public:
    Effect find(const Shape& shape) {
        const auto end = slots_.begin() + kInitialCapacity + repeatedCount_;
        const auto slot = std::find_if(slots_.begin(), end, [&](const auto& entry) {
            return entry.shader && entry.shape == shape;
        });
        if (slot == end) {
            return {};
        }
        slot->accessed = ++clock_;
        return slot->shader;
    }

    std::array<Effect, 2> insert(const Shape& shape, const Effect& effect) {
        std::array<Effect, 2> retired;
        const auto repeated = slots_.begin() + kInitialCapacity;
        auto previous = std::find(evicted_.begin(), evicted_.end(), shape);
        const bool recompiled = previous != evicted_.end();
        auto slot = slots_.begin();
        if (recompiled) {
            *previous = {};
            slot = repeatedCount_ < kInitialCapacity ? repeated + repeatedCount_++
                                                     : oldest(repeated, slots_.end());
        } else {
            // A burst of new animation sizes can only occupy the original 12 slots.
            slot = oldest(slots_.begin(), repeated);
            if (repeatedCount_) {
                auto stale = oldest(repeated, repeated + repeatedCount_);
                if (clock_ - stale->accessed >= slots_.size()) {
                    remember(stale->shape);
                    retired[1] = std::move(stale->shader);
                    const auto last = repeated + --repeatedCount_;
                    if (last != stale) {
                        *stale = std::move(*last);
                    }
                }
            }
        }
        if (slot->shader) {
            remember(slot->shape);
        }
        if (hyperround::hwuiDiagnosticsEnabled()) {
            __android_log_print(ANDROID_LOG_DEBUG, kLogTag,
                                "Bloom shape %d/%d: %s, capacity=%zu",
                                shape.longExtension, shape.shortExtension,
                                recompiled ? "recompiled" : "compiled", kInitialCapacity + repeatedCount_);
        }
        retired[0] = std::move(slot->shader);
        *slot = {shape, effect, ++clock_};
        return retired;
    }

private:
    static constexpr std::size_t kInitialCapacity = 12;
    using Slots = std::array<CachedEffect, 2 * kInitialCapacity>;
    static Slots::iterator oldest(Slots::iterator begin, Slots::iterator end) {
        return std::min_element(begin, end, [](const auto& a, const auto& b) { return a.accessed < b.accessed; });
    }
    void remember(const Shape& shape) {
        evicted_[nextEviction_] = shape;
        nextEviction_ = (nextEviction_ + 1) % evicted_.size();
    }
    Slots slots_{};
    std::array<Shape, kInitialCapacity> evicted_{}; // (0, 0) never reaches the cache.
    std::size_t repeatedCount_ = 0;
    std::size_t nextEviction_ = 0;
    std::uint64_t clock_ = 0;
};

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;
using namespace std::chrono_literals;

struct ObservedShape {
    Shape shape{};
    TimePoint firstSeen{};
    TimePoint lastSeen{};
};

class ColdShapes {
public:
    bool admit(const Shape& shape, TimePoint now) {
        const bool isolated = lastMiss_ == TimePoint{} || now - lastMiss_ >= 120ms;
        lastMiss_ = now;
        auto slot = std::find_if(observed_.begin(), observed_.end(), [&](const auto& entry) {
            return entry.lastSeen != TimePoint{} && entry.shape == shape;
        });
        if (slot == observed_.end()) {
            slot = std::min_element(observed_.begin(), observed_.end(), [](const auto& x, const auto& y) {
                return x.lastSeen < y.lastSeen;
            });
            *slot = {shape, now, now};
        } else if (now - slot->lastSeen > 50ms) {
            slot->firstSeen = now;
        }
        slot->lastSeen = now;

        // An isolated shape may complete in one draw. While new shapes keep
        // arriving, require persistence across a frame before compiling.
        if ((!isolated && now - slot->firstSeen < 8ms) ||
            (lastCompile_ != TimePoint{} && now - lastCompile_ < 32ms)) {
            return false;
        }
        lastCompile_ = now;
        return true;
    }

private:
    std::array<ObservedShape, 8> observed_;
    TimePoint lastMiss_{};
    TimePoint lastCompile_{};
};

// Precomputed Horner cubic coefficients and outward unit chord planes are prepended
// before this helper block. Coordinates fold into the top-right quadrant in radii.
constexpr std::string_view kDistanceShader = R"(
float4 hrBloomProject(float2 p, float4 cx, float4 cy, float2 a, float2 b, float invChLenSq) {
    float2 ch = b - a;
    float lo = 0.0;
    float hi = 1.0;
    float t = clamp(dot(p - a, ch) * invChLenSq, 0.0, 1.0);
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
    float2 off0 = p - a;
    float sq0 = dot(off0, off0);
    if (sq0 < sq) {
        sq = sq0;
        off = off0;
        d1 = float2(cx.z, cy.z);
    }
    float2 off1 = p - b;
    float sq1 = dot(off1, off1);
    if (sq1 < sq) {
        sq = sq1;
        off = off1;
        d1 = float2(3.0 * cx.x + 2.0 * cx.y + cx.z, 3.0 * cy.x + 2.0 * cy.y + cy.z);
    }
    float sgn = (off.x * (-d1.y) + off.y * d1.x) >= 0.0 ? 1.0 : -1.0;
    return float4(sq, off.x, off.y, sgn);
}

float3 hrBloomEdge(float2 pixel, float2 halfView, float radius, float effectDepth) {
    float2 offset = pixel - halfView;
    bool vertical = halfView.y > halfView.x;
    float2 canonical = vertical ? abs(offset.yx) : abs(offset);
    float2 center = float2(max(halfView.x, halfView.y) - radius, min(halfView.x, halfView.y));
    float2 p = (canonical - center) / radius;
    float3 edge;
    if (p.x <= hrP0.x && (p.y > hrP9.y || p.y - hrP0.y >= p.x - hrP9.x)) {
        edge = float3(p.y - hrP0.y, 0.0, 1.0);
    } else if (p.y <= hrP9.y) {
        edge = float3(p.x - hrP9.x, 1.0, 0.0);
    } else {
        // Precomputed outward chord planes enclose a convex subset of the corner.
        // Past the inset planes, mask, stroke and lighting are constant.
        float inset = (effectDepth + 0.001) / radius;
        if (inset < 0.75 && p.y <= hrP0.y - inset && p.x <= hrP9.x - inset &&
            max(max(dot(p, hrN0.xy) - hrN0.z, dot(p, hrN1.xy) - hrN1.z),
                dot(p, hrN2.xy) - hrN2.z) <= -inset) {
            return float3(-effectDepth, 0.0, 1.0);
        }
        // A negative index tests all three segments in their original tie order.
        // Sharing the projection sites keeps Skia from inlining the four-step
        // solver twice for each segment when it compiles an animated shape.
        int segment = -1;
        if (inset < 0.60) {
            float s3 = dot(p - hrP3, float2(0.92387953, -0.38268343));
            float s6 = dot(p - hrP6, float2(0.38268343, -0.92387953));
            segment = s3 <= 0.0 ? 0 : (s6 >= 0.0 ? 2 : 1);
        }
        float4 best = float4(1e30, 0.0, 0.0, 0.0);
        if (segment <= 0) {
            best = hrBloomProject(p, hrC0X, hrC0Y, hrP0, hrP3, hrInv0);
        }
        if (segment < 0 || segment == 1) {
            float4 c1 = hrBloomProject(p, hrC1X, hrC1Y, hrP3, hrP6, hrInv1);
            if (c1.x < best.x) {
                best = c1;
            }
        }
        if (segment < 0 || segment == 2) {
            float4 c2 = hrBloomProject(p, hrC2X, hrC2Y, hrP6, hrP9, hrInv2);
            if (c2.x < best.x) {
                best = c2;
            }
        }
        float len = sqrt(best.x);
        float2 normal = len > 0.0001 ? (best.w / len) * best.yz : float2(0.70710678, 0.70710678);
        edge = float3(best.w * len, normal);
    }
    edge.x *= radius;
    if (vertical) {
        edge.yz = edge.zy;
    }
    edge.yz *= float2(offset.x < 0.0 ? -1.0 : 1.0,
                      offset.y < 0.0 ? -1.0 : 1.0);
    return edge;
}

float3 hrBloomLightNormal(float3 edge, float radius) {
    if (radius <= 0.0 || edge.x <= -radius) {
        return float3(0.0, 0.0, -1.0);
    }
    float depth = smoothstep(-radius, 0.0, edge.x);
    float z = sqrt(max(0.0, radius * radius - depth * depth));
    float3 normal = float3(edge.yz * (radius + edge.x), -z);
    return normalize(normal);
}
)";

using hyperround::kStockMaskTexDecl;
using hyperround::kStockInterpDecls;
using hyperround::kStockGetMaskAlpha;
using hyperround::kStockMaskBlock;
using hyperround::kStockNormalLines;
constexpr std::string_view kNewMaskBlock = R"(            float3 hrEdge = float3(0.0);
            float hrRadius = min(originRadius, min(uHalfView.x, uHalfView.y));
            bool hrContinuous = hrRadius > 0.0;
            if (hrContinuous) {
                float hrEffectDepth = max(1.0, max(uStrokeWidth, uInnerBlurRadius));
                hrEdge = hrBloomEdge(fragcoord, uHalfView, hrRadius, hrEffectDepth);
                outMask = smoothstep(0.0, -1.0, hrEdge.x);
                strokeAlpha = smoothstep(-uStrokeWidth, -uStrokeWidth + 1.0, hrEdge.x);
            } else {
                float sdf = roundedBoxSDF(xy, uHalfView, originRadius);
                outMask = smoothstep(0.0, -1.0, sdf);
                strokeAlpha = smoothstep(-uStrokeWidth, -uStrokeWidth + 1.0, sdf);
            })";
constexpr std::string_view kNewNormalLines =
    "            vec3 n = hrContinuous ? hrBloomLightNormal(hrEdge, uInnerBlurRadius) :\n"
    "                getNormal(fragcoord, roundedBoxSDF(xy, uHalfView, originRadius), R);";

// bloomEffect admits positive, finite view dimensions and four equal positive radii.
constexpr std::string_view kReferenceMask = R"(            float hrRadius = min(originRadius, min(uHalfView.x, uHalfView.y));
            float hrEffectDepth = max(1.0, max(uStrokeWidth, uInnerBlurRadius));
            float3 hrEdge = hrBloomEdge(fragcoord, uHalfView, hrRadius, hrEffectDepth);
            if (hrEdge.x >= 0.0) {
                return half4(0.0);
            }
            if (hrEdge.x <= -hrEffectDepth && blurBg.a == 1.0) {
                return clamp(blurBg, 0.0, 1.0);
            }
            outMask = smoothstep(0.0, -1.0, hrEdge.x);
            strokeAlpha = smoothstep(-uStrokeWidth, -uStrokeWidth + 1.0, hrEdge.x);)";

bool replaceUnique(std::string& source, std::string_view from, std::string_view to) {
    const auto position = source.find(from);
    if (position == std::string::npos || source.find(from, position + from.size()) != std::string::npos) {
        return false;
    }
    source.replace(position, from.size(), to);
    return true;
}

bool appendFormatted(std::string& out, const char* fmt, auto... args) {
    char buffer[160];
    const int length = std::snprintf(buffer, sizeof(buffer), fmt, args...);
    if (length <= 0 || static_cast<std::size_t>(length) >= sizeof(buffer)) {
        return false;
    }
    out.append(buffer, static_cast<std::size_t>(length));
    return true;
}

bool appendCubicConsts(std::string& out, int id, Point p0, Point p1, Point p2, Point p3) {
    const float cx0 = p0.x, cx1 = 3.0f * (p1.x - p0.x),
                cx2 = 3.0f * (p2.x - 2.0f * p1.x + p0.x), cx3 = p3.x - 3.0f * p2.x + 3.0f * p1.x - p0.x;
    const float cy0 = p0.y, cy1 = 3.0f * (p1.y - p0.y),
                cy2 = 3.0f * (p2.y - 2.0f * p1.y + p0.y), cy3 = p3.y - 3.0f * p2.y + 3.0f * p1.y - p0.y;
    const float dx = p3.x - p0.x;
    const float dy = p3.y - p0.y;
    const float chLenSq = std::max(dx * dx + dy * dy, 1e-12f);
    const float invLen = 1.0f / std::sqrt(chLenSq);
    const float nx = -dy * invLen;
    const float ny = dx * invLen;
    const float nd = p0.x * nx + p0.y * ny;
    return appendFormatted(out, "const float4 hrC%dX = float4(%.9f, %.9f, %.9f, %.9f);\n", id, cx3, cx2, cx1, cx0) &&
           appendFormatted(out, "const float4 hrC%dY = float4(%.9f, %.9f, %.9f, %.9f);\n", id, cy3, cy2, cy1, cy0) &&
           appendFormatted(out, "const float3 hrN%d = float3(%.9f, %.9f, %.9f);\n", id, nx, ny, nd) &&
           appendFormatted(out, "const float hrInv%d = %.9f;\n", id, 1.0f / chLenSq);
}

std::string buildShaderBody(std::string_view stock) {
    std::string body(kDistanceShader);
    body.append(stock);
    const bool reference = hyperround::isReferenceBloomShader(stock);
    if (!replaceUnique(body, kStockMaskTexDecl, "") ||
        !replaceUnique(body, kStockInterpDecls, "") ||
        !replaceUnique(body, kStockGetMaskAlpha, "") ||
        !replaceUnique(body, kStockMaskBlock, reference ? kReferenceMask : kNewMaskBlock) ||
        !replaceUnique(body, kStockNormalLines, reference
            ? "            vec3 n = hrBloomLightNormal(hrEdge, uInnerBlurRadius);" : kNewNormalLines)) {
        return {};
    }
    if (reference) {
        // The reference material uses a solid stroke. Its gradient and the OEM
        // SDF/lighting helpers have no callers after installing the continuous mask.
        constexpr std::array<std::string_view, 4> boundaries{
            "        const mat4 color_stops =", "        half4 blend(half4 src, half4 dst) {",
            "        half4 gradient(in half t) {", "        half4 main(vec2 fragcoord) {"
        };
        std::array<std::size_t, boundaries.size()> positions;
        for (std::size_t i = 0; i < boundaries.size(); ++i) {
            const auto boundary = boundaries[i];
            const auto pos = body.find(boundary);
            if (pos == std::string::npos || (i > 0 && pos <= positions[i - 1]) ||
                body.find(boundary, pos + boundary.size()) != std::string::npos) {
                return body;
            }
            positions[i] = pos;
        }
        body.erase(positions[2], positions[3] - positions[2]);
        body.erase(positions[0], positions[1] - positions[0]);
    }
    return body;
}

std::string shaderSource(const Shape& shape) {
    static const std::string body = buildShaderBody(stockShader);
    if (body.empty()) {
        return {};
    }
    constexpr Point radius{1.0f, 1.0f};
    const float width = 2.0f * (1.0f + static_cast<float>(shape.longExtension) / kExtensionSteps);
    const float height = 2.0f * (1.0f + static_cast<float>(shape.shortExtension) / kExtensionSteps);
    hyperround::PathData path;
    if (!hyperround::buildContinuousPath({{0, 0, width, height}, {radius, radius, radius, radius}},
                                        path)) {
        return {};
    }

    std::array<Point, 10> pts{};
    for (std::size_t index = 0; index < pts.size(); ++index) {
        const auto point = path.points[index];
        pts[index] = {point.x - width + radius.x, -point.y};
    }

    std::string overlay;
    overlay.reserve(body.size() + 2000);
    if (!appendFormatted(overlay, "const float2 hrP0 = float2(%.9f, %.9f);\n", pts[0].x, pts[0].y) ||
        !appendFormatted(overlay, "const float2 hrP3 = float2(%.9f, %.9f);\n", pts[3].x, pts[3].y) ||
        !appendFormatted(overlay, "const float2 hrP6 = float2(%.9f, %.9f);\n", pts[6].x, pts[6].y) ||
        !appendFormatted(overlay, "const float2 hrP9 = float2(%.9f, %.9f);\n", pts[9].x, pts[9].y) ||
        !appendCubicConsts(overlay, 0, pts[0], pts[1], pts[2], pts[3]) ||
        !appendCubicConsts(overlay, 1, pts[3], pts[4], pts[5], pts[6]) ||
        !appendCubicConsts(overlay, 2, pts[6], pts[7], pts[8], pts[9])) {
        return {};
    }
    overlay.append(body);
    return overlay;
}

Effect compileBloomEffect(const Shape& shape) {
    const hyperround::HwuiTraceSection trace("HRC Bloom compile");
    const std::string source = shaderSource(shape);
    if (source.empty()) {
        return {};
    }

    void* skString = nullptr;
    makeString(&skString, source.data(), source.size());
    auto result = makeShaderEffect(&skString);
    destroyString(&skString);
    if (!result.effect) {
        if (result.error) {
            const auto* message = static_cast<const char*>(result.error) + kStringData;
            __android_log_print(ANDROID_LOG_WARN, kLogTag, "Material bloom shader failed: %.160s",
                                message);
        }
        return {};
    }
    if (hyperround::hwuiDiagnosticsEnabled() && !effectReported.test_and_set(std::memory_order_relaxed)) {
        __android_log_write(ANDROID_LOG_DEBUG, kLogTag, "Built a continuous material bloom shader");
    }
    auto compiled = std::make_shared<ShaderResult>();
    compiled->effect = std::exchange(result.effect, nullptr);
    return compiled;
}

struct ResolvedEffect {
    void* raw = nullptr;
    Effect owned; // Null for immutable process-lifetime canonical shaders.
};

ResolvedEffect findBloomEffect(const Shape& shape) {
    static std::atomic<void*> fastLongCapsule{nullptr};
    static std::atomic<void*> fastRoundedRect{nullptr};
    if (shape.longExtension == kExtensionSteps) {
        if (shape.shortExtension == 0) {
            if (void* raw = fastLongCapsule.load(std::memory_order_acquire)) {
                return {raw, {}};
            }
        } else if (shape.shortExtension == kExtensionSteps) {
            if (void* raw = fastRoundedRect.load(std::memory_order_acquire)) {
                return {raw, {}};
            }
        }
    }

    static std::mutex mutex;
    static Effect longCapsule;
    static Effect roundedRectangle;
    static ShapeEffects effects;
    static ColdShapes coldShapes;
    static bool compileFailed = false;
    static bool compiling = false;
    std::unique_lock lock(mutex);

    Effect* canonical = nullptr;
    std::atomic<void*>* fastSlot = nullptr;
    if (shape.longExtension == kExtensionSteps) {
        if (shape.shortExtension == 0) {
            canonical = &longCapsule;
            fastSlot = &fastLongCapsule;
        } else if (shape.shortExtension == kExtensionSteps) {
            canonical = &roundedRectangle;
            fastSlot = &fastRoundedRect;
        }
    }
    if (canonical && *canonical) {
        return {(*canonical)->effect, {}};
    }
    if (!canonical) {
        if (auto effect = effects.find(shape)) {
            return {effect->effect, std::move(effect)};
        }
    }

    if (compileFailed || compiling || (!canonical && !coldShapes.admit(shape, Clock::now()))) {
        return {};
    }
    // Keep cache hits available to other drawing threads while Skia compiles.
    compiling = true;
    lock.unlock();
    const auto effect = compileBloomEffect(shape);
    lock.lock();
    compiling = false;
    if (!effect) {
        compileFailed = true;
        return {};
    }
    if (canonical) {
        *canonical = effect;
        fastSlot->store(effect->effect, std::memory_order_release);
        return {effect->effect, {}};
    }

    auto retired = effects.insert(shape, effect);
    lock.unlock(); // Release the evicted Skia program outside the cache lock.
    return {effect->effect, effect};
}

int shapeExtension(float halfEdge, float radius) {
    const float extension = std::clamp((halfEdge - radius) / radius, 0.0f, 1.0f);
    return static_cast<int>(std::lround(extension * kExtensionSteps));
}

ResolvedEffect bloomEffect(const Rect& destination, const void* params) {
    const float width = destination.right - destination.left;
    const float height = destination.bottom - destination.top;
    const float shortHalf = std::min(width, height) * 0.5f;
    const float longHalf = std::max(width, height) * 0.5f;
    const auto radii = readValue<std::array<float, 4>>(params, kCornerRadii);
    const float radius = radii.front();
    if (!std::isfinite(width) || !std::isfinite(height) || !std::isfinite(radius) ||
        shortHalf < 1.0f || longHalf > 16384.0f || radius < 1.0f ||
        !std::all_of(radii.begin() + 1, radii.end(), [radius](float value) { return value == radius; })) {
        return {};
    }

    const bool smooth = readValue<std::uint32_t>(params, kSmoothCorners) == 1;
    const bool capsule = shortHalf - radius <= 1.0f && longHalf - shortHalf > 1.0f;
    if (!smooth && !capsule) {
        return {};
    }

    const auto clampedRadius = std::min(radius, shortHalf);
    const Shape shape{shapeExtension(longHalf, clampedRadius),
                      shapeExtension(shortHalf, clampedRadius)};
    if (shape.longExtension == 0) {
        return {};
    }
    return findBloomEffect(shape);
}

void replaceDrawBloomImage(void* self, void* canvas, Rect source, Rect destination,
                           const void* image, void* paint, void* params) {
    const auto original = reinterpret_cast<DrawBloomImage>(originalDrawBloomImage);
    static std::atomic<unsigned> traceReports;
    if (params && hyperround::hwuiDiagnosticsEnabled() &&
        traceReports.load(std::memory_order_relaxed) < 16 &&
        traceReports.fetch_add(1, std::memory_order_relaxed) < 16) {
        const auto r = readValue<std::array<float, 4>>(params, kCornerRadii);
        __android_log_print(ANDROID_LOG_DEBUG, kLogTag,
                            "Bloom material %.1fx%.1f radii %.2f %.2f %.2f %.2f smooth=%u image=%d",
                            destination.right - destination.left, destination.bottom - destination.top,
                            r[0], r[1], r[2], r[3], readValue<std::uint32_t>(params, kSmoothCorners),
                            image && readValue<void*>(image));
    }
    if (params && image && readValue<void*>(image) && readValue<void*>(self, kFilterEffect)) {
        if (const auto effect = bloomEffect(destination, params); effect.raw) {
            const hyperround::HwuiTraceSection trace("HRC Bloom draw");
            // Keep OEM's shared filter singleton untouched and clear the smooth flag
            // in a local copy so drawImage skips unused OEM maskTex/interp uniform setup.
            alignas(8) std::array<std::byte, kFilterSize> filter;
            std::memcpy(filter.data(), self, filter.size());
            std::memcpy(filter.data() + kFilterEffect, &effect.raw, sizeof(effect.raw));
            alignas(8) std::array<std::byte, kBloomParamSize> localParams;
            std::memcpy(localParams.data(), params, localParams.size());
            constexpr std::uint32_t kZero = 0;
            std::memcpy(localParams.data() + kSmoothCorners, &kZero, sizeof(kZero));
            original(filter.data(), canvas, source, destination, image, paint, localParams.data());
            return;
        }
    }
    original(self, canvas, source, destination, image, paint, params);
}

} // namespace

hyperround::InstallResult hyperround::installMaterialBloomHook(const HookBackend& backend,
                                                               const HwuiProfile& profile) {
    auto* filter = profile.get(HwuiFunction::BloomDraw);
    makeString = profile.get<MakeString>(HwuiFunction::StringCreate);
    destroyString = profile.get<DestroyString>(HwuiFunction::StringDestroy);
    makeShaderEffect = profile.get<MakeShaderEffect>(HwuiFunction::ShaderCreate);
    destroyEffectResult = profile.get<DestroyEffectResult>(HwuiFunction::ShaderDestroy);
    if (!filter || !makeString || !destroyString || !makeShaderEffect || !destroyEffectResult ||
        profile.size(HwuiFunction::BloomDraw) < 16U || profile.bloomShader.empty()) {
        return InstallResult::Skipped;
    }
    stockShader = profile.bloomShader;

    const int result = backend.hook(filter, reinterpret_cast<void*>(replaceDrawBloomImage),
                                    &originalDrawBloomImage);
    if (result != 0) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag, "Material bloom hook failed (%d)", result);
        return InstallResult::Failed;
    }
    return InstallResult::Installed;
}
