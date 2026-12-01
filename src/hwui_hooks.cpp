#include "continuous_shape.h"
#include "glass_normals.h"
#include "hwui_hooks.h"
#include "hwui_profile.h"
#include "material_bloom.h"

#include <android/log.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

namespace {

constexpr char kLogTag[] = "HyperRoundCorners";

constexpr size_t kOptimizationDisabled = 156;
constexpr size_t kSmoothCornerDisabled = 157;
constexpr size_t kDefaultClipDepth = 776;
constexpr size_t kPaintPathEffect = 16;
constexpr size_t kGlassRadius = 168;
constexpr size_t kGlassClipBounds = 172;
constexpr size_t kOutlineType = 4;
constexpr size_t kOutlineBounds = 8;
constexpr size_t kOutlineRadius = 24;
constexpr size_t kOutlineSmooth = 56;
constexpr int kOutlineRoundRect = 3;

static_assert(sizeof(hyperround::Point) == 8);
static_assert(sizeof(hyperround::Outline) == 48);

struct SkCanvas;
struct SkPaint;
struct SkImageRef;
struct SkMatrix;

struct SkRRect {
    hyperround::Outline outline;
    int type;
};
static_assert(sizeof(SkRRect) == 52);

// The non-trivial return type makes AArch64 use the same indirect result
// register (x8) as SkPath::Raw. Skia also owns destruction of the result.
struct alignas(8) SkPath {
    SkPath(const SkPath& other);
    ~SkPath();
    std::byte storage[16];
};

template<typename T>
struct SkSpan {
    const T* data;
    size_t size;
};

using SmoothDraw = void (*)(void*, SkCanvas*, SkPaint*, const SkRRect*, const SkImageRef*,
                            const hyperround::Rect*, const SkMatrix*, float*);
using SmoothClip = void (*)(void*, SkCanvas*, const SkRRect*, int, bool, int);
using RawPath = SkPath (*)(SkSpan<hyperround::Point>, SkSpan<uint8_t>, SkSpan<float>, int, bool);
using CopyPath = void (*)(SkPath*, const SkPath*);
using DestroyPath = void (*)(SkPath*);
using DrawPath = void (*)(SkCanvas*, const SkPath*, const SkPaint*);
using ClipPath = void (*)(SkCanvas*, const SkPath*, int, bool);
using Save = int (*)(SkCanvas*);
using RestoreToCount = void (*)(SkCanvas*, int);
using DrawGlass12 = void (*)(void*, SkCanvas*, const hyperround::Rect*, const hyperround::Rect*,
                             const void*, const SkImageRef*, const SkImageRef*, const SkImageRef*,
                             const SkImageRef*, SkPaint*, const void*, bool);
using DrawGlass11 = void (*)(void*, SkCanvas*, const hyperround::Rect*, const hyperround::Rect*,
                             const void*, const SkImageRef*, const SkImageRef*, const SkImageRef*,
                             const SkImageRef*, SkPaint*, const void*);
using ClipBlurOutline = uintptr_t (*)(const void*, SkCanvas*);
using GetOutlinePath = const SkPath* (*)(const void*);
using IsRoundRect = bool (*)(const SkPath*, SkRRect*);

RawPath rawPath;
CopyPath copyPath;
DestroyPath destroyPath;
DrawPath drawPath;
ClipPath clipPath;
Save save;
RestoreToCount restoreToCount;
GetOutlinePath getOutlinePath;
IsRoundRect isRoundRect;
std::atomic<bool> hooksActive;
bool diagnosticsEnabled;
std::atomic_flag drawReported;
std::atomic_flag clipReported;
void* originalDraw;
void* originalClip;
void* originalGlass;
void* originalClipBlurOutline;
std::atomic_flag glassReported;
std::atomic_flag blurReported;

SkPath::SkPath(const SkPath& other) {
    copyPath(this, &other);
}

SkPath::~SkPath() {
    destroyPath(this);
}

template<typename T>
T readValue(const void* object, size_t offset = 0) {
    T result;
    std::memcpy(&result, static_cast<const std::byte*>(object) + offset, sizeof(result));
    return result;
}

bool smoothCornersEnabled(const void* smoothCorner) {
    return !readValue<uint8_t>(smoothCorner, kOptimizationDisabled) &&
           !readValue<uint8_t>(smoothCorner, kSmoothCornerDisabled);
}

SkPath makeSkPath(const hyperround::PathData& data, bool isVolatile) {
    const hyperround::HwuiTraceSection trace(isVolatile ? "HRC Volatile path creation"
                                                        : "HRC Retained path creation");
    return rawPath({data.points.data(), data.pointCount}, {data.verbs.data(), data.verbCount},
                   {nullptr, 0}, 0, isVolatile);
}

using hyperround::Outline;

bool sameOutline(const Outline& left, const Outline& right) {
    return std::memcmp(&left, &right, sizeof(Outline)) == 0;
}

uint64_t hashOutline(const Outline& outline) {
    std::array<uint32_t, sizeof(Outline) / sizeof(uint32_t)> words;
    std::memcpy(words.data(), &outline, sizeof(outline));
    uint64_t h = 0xcbf29ce484222325ULL;
    for (uint32_t word : words) {
        h = (h ^ word) * 0x100000001b3ULL;
    }
    return h ^ (h >> 33);
}

struct PathCache {
    static constexpr size_t kSets = 16;
    static constexpr size_t kWays = 4;
    static constexpr size_t kVolatileSlots = 4;
    using Clock = std::chrono::steady_clock;

    struct Entry {
        uint64_t hash = 0;
        Outline outline{};
        std::unique_ptr<SkPath> path;
        uint64_t lastUse = 0;
    };

    struct VolatileEntry {
        uint64_t hash = 0;
        Outline outline{};
        std::optional<SkPath> path;
        Clock::time_point firstSeen{};
        uint64_t lastUse = 0;
    };

    struct RecentEntry {
        uint64_t hash = 0;
        Outline outline{};
        Clock::time_point firstSeen{};
        bool valid = false;
    };

    std::array<std::array<Entry, kWays>, kSets> retained{};
    std::array<VolatileEntry, kVolatileSlots> transient{};
    std::array<std::array<RecentEntry, kWays>, kSets> recent{};
    std::array<uint8_t, kSets> recentCursor{};
    uint64_t clock = 0;
    size_t diagnosticHits = 0;
    size_t diagnosticLookups = 0;

    void report(bool hit) {
        if (!diagnosticsEnabled) {
            return;
        }
        diagnosticHits += hit;
        if (++diagnosticLookups == 4096) {
            __android_log_print(ANDROID_LOG_DEBUG, kLogTag, "Reused %zu/%zu continuous paths",
                                diagnosticHits, diagnosticLookups);
            diagnosticHits = 0;
            diagnosticLookups = 0;
        }
    }
};

PathCache& threadPathCache() {
    static thread_local PathCache cache;
    return cache;
}

template<typename Draw>
bool withContinuousPath(const Outline& outline, Draw draw) {
    // Reject non-rounded rects before hashing or touching the path cache.
    bool anyPositiveRadius = false;
    for (const auto& r : outline.radii) {
        if (r.x > 0.0f && r.y > 0.0f) {
            anyPositiveRadius = true;
            break;
        }
    }
    if (!anyPositiveRadius) {
        return false;
    }

    const hyperround::HwuiTraceSection trace("HRC Continuous path");
    auto& cache = threadPathCache();
    const uint64_t hash = hashOutline(outline);
    const size_t setIndex = static_cast<size_t>(hash) & (PathCache::kSets - 1);
    auto& retainedSet = cache.retained[setIndex];
    for (auto& entry : retainedSet) {
        if (entry.path && entry.hash == hash && sameOutline(entry.outline, outline)) {
            entry.lastUse = ++cache.clock;
            cache.report(true);
            // Retain the Skia data across a virtual canvas call that may draw recursively.
            const SkPath path(*entry.path);
            draw(path);
            return true;
        }
    }

    const auto now = PathCache::Clock::now();
    constexpr auto kPromoteInterval = std::chrono::milliseconds(6);

    // Closely spaced clip and draw calls can share the same volatile geometry.
    bool promoteTransient = false;
    for (auto& entry : cache.transient) {
        if (entry.path && entry.hash == hash && sameOutline(entry.outline, outline)) {
            if (now - entry.firstSeen < kPromoteInterval) {
                entry.lastUse = ++cache.clock;
                cache.report(true);
                const SkPath path(*entry.path);
                draw(path);
                return true;
            }
            promoteTransient = true;
            entry.path.reset();
            entry.lastUse = 0;
            break;
        }
    }

    hyperround::PathData data;
    {
        const hyperround::HwuiTraceSection geometryTrace("HRC Path geometry");
        if (!hyperround::buildContinuousPath(outline, data)) {
            return false;
        }
    }
    cache.report(false);

    auto& recentSet = cache.recent[setIndex];
    PathCache::RecentEntry* matchingRecent = nullptr;
    for (auto& seen : recentSet) {
        if (seen.valid && seen.hash == hash && sameOutline(seen.outline, outline)) {
            matchingRecent = &seen;
            break;
        }
    }
    if (promoteTransient || (matchingRecent && now - matchingRecent->firstSeen >= kPromoteInterval)) {
        std::unique_ptr<SkPath> path(new (std::nothrow) SkPath(makeSkPath(data, false)));
        if (path) {
            auto entry = std::min_element(retainedSet.begin(), retainedSet.end(),
                                          [](const auto& a, const auto& b) {
                return a.lastUse < b.lastUse;
            });
            *entry = {hash, outline, std::move(path), ++cache.clock};
            const SkPath retained(*entry->path);
            draw(retained);
            return true;
        }
    }

    // Animated one-off sizes should not populate Skia's path cache.
    if (!matchingRecent) {
        const size_t slot = cache.recentCursor[setIndex]++ & (PathCache::kWays - 1);
        recentSet[slot] = {hash, outline, now, true};
    }
    auto volatileSlot = std::min_element(cache.transient.begin(), cache.transient.end(),
                                         [](const auto& a, const auto& b) {
        return a.lastUse < b.lastUse;
    });
    const SkPath path = makeSkPath(data, true);
    volatileSlot->path.emplace(path);
    volatileSlot->hash = hash;
    volatileSlot->outline = outline;
    volatileSlot->firstSeen = matchingRecent ? matchingRecent->firstSeen : now;
    volatileSlot->lastUse = ++cache.clock;
    draw(path);
    return true;
}

bool isMaterialCapsule(const Outline& outline) {
    const auto bounds = outline.bounds;
    const float width = bounds.right - bounds.left;
    const float height = bounds.bottom - bounds.top;
    const auto radius = outline.radii.front();
    return radius.x > 0.0f && radius.x == radius.y && std::abs(width - height) >= 2.0f &&
           0.5f * std::min(width, height) - radius.x <= 1.0f &&
           std::all_of(outline.radii.begin() + 1, outline.radii.end(), [radius](const auto& point) {
               return point.x == radius.x && point.y == radius.y;
           });
}

bool glassCapsuleOutline(const hyperround::Rect& destination, const void* material, Outline& outline) {
    // MiGlassFilter also uses this rectangle and tolerance to select its circular
    // material mask. Preserve other glass geometries and user-provided normal maps.
    const auto clip = readValue<hyperround::Rect>(material, kGlassClipBounds);
    const auto bounds = (clip.right - clip.left) * (clip.bottom - clip.top) > 1.0f
        ? clip : destination;
    const float width = bounds.right - bounds.left;
    const float height = bounds.bottom - bounds.top;
    const float halfShortEdge = 0.5f * std::min(width, height);
    const float radius = readValue<float>(material, kGlassRadius);
    if (!std::isfinite(radius) || radius <= 0.0f || halfShortEdge - radius > 1.0f ||
        std::abs(width - height) < 2.0f) {
        return false;
    }
    const hyperround::Point corner{std::min(radius, halfShortEdge), std::min(radius, halfShortEdge)};
    outline = {bounds, {corner, corner, corner, corner}};
    return true;
}

bool readBlurOutline(const void* source, Outline& outline) {
    const bool smooth = readValue<uint8_t>(source, kOutlineSmooth) == 1;
    if (readValue<int>(source, kOutlineType) == kOutlineRoundRect) {
        const auto bounds = readValue<hyperround::Rect>(source, kOutlineBounds);
        const float radius = readValue<float>(source, kOutlineRadius);
        const hyperround::Point corner{radius, radius};
        outline = {bounds, {corner, corner, corner, corner}};
    } else {
        if (!getOutlinePath || !isRoundRect) {
            return false;
        }
        const SkPath* path = getOutlinePath(source);
        SkRRect rrect;
        // Only recognize a real Skia round rect. Bit 1 encodes inverse fill.
        if (!path || (readValue<uint8_t>(path, 8) & 2) != 0 || !isRoundRect(path, &rrect)) {
            return false;
        }
        outline = rrect.outline;
    }
    return smooth || isMaterialCapsule(outline);
}

uintptr_t replaceClipBlurOutline(const void* outline, SkCanvas* canvas) {
    Outline geometry;
    if (!readBlurOutline(outline, geometry) ||
        !withContinuousPath(geometry, [&](const SkPath& path) {
            const hyperround::HwuiTraceSection trace("HRC Classic blur clip");
            clipPath(canvas, &path, 1, true);
        })) {
        return reinterpret_cast<ClipBlurOutline>(originalClipBlurOutline)(outline, canvas);
    }
    if (diagnosticsEnabled &&
        !blurReported.test_and_set(std::memory_order_relaxed)) {
        __android_log_write(ANDROID_LOG_DEBUG, kLogTag, "Clipped a continuous blur outline");
    }
    return 1;
}

template<typename Draw>
void drawGlassCapsule(SkCanvas* canvas, const hyperround::Rect* destination,
                      const SkImageRef* normal, const void* material, Draw draw) {
    Outline geometry;
    if (canvas && destination && material && normal && !readValue<void*>(normal) &&
        glassCapsuleOutline(*destination, material, geometry) &&
        withContinuousPath(geometry, [&](const SkPath& path) {
            const int saveCount = save(canvas);
            clipPath(canvas, &path, 1, true);
            draw();
            restoreToCount(canvas, saveCount);
        })) {
        if (diagnosticsEnabled &&
            !glassReported.test_and_set(std::memory_order_relaxed)) {
            __android_log_write(ANDROID_LOG_DEBUG, kLogTag, "Clipped a MiGlass capsule");
        }
        return;
    }
    draw();
}

void replaceDrawGlass12(void* self, SkCanvas* canvas, const hyperround::Rect* source,
                        const hyperround::Rect* destination, const void* extension,
                        const SkImageRef* refraction, const SkImageRef* blur, const SkImageRef* mask,
                        const SkImageRef* normal, SkPaint* paint, const void* material, bool offscreen) {
    drawGlassCapsule(canvas, destination, normal, material, [&] {
        reinterpret_cast<DrawGlass12>(originalGlass)(self, canvas, source, destination, extension,
                                                     refraction, blur, mask, normal, paint, material,
                                                     offscreen);
    });
}

void replaceDrawGlass11(void* self, SkCanvas* canvas, const hyperround::Rect* source,
                        const hyperround::Rect* destination, const void* extension,
                        const SkImageRef* refraction, const SkImageRef* blur, const SkImageRef* mask,
                        const SkImageRef* normal, SkPaint* paint, const void* material) {
    drawGlassCapsule(canvas, destination, normal, material, [&] {
        reinterpret_cast<DrawGlass11>(originalGlass)(self, canvas, source, destination, extension,
                                                     refraction, blur, mask, normal, paint, material);
    });
}

void replaceSmoothDraw(void* self, SkCanvas* canvas, SkPaint* paint, const SkRRect* rrect,
                       const SkImageRef* image, const hyperround::Rect* imageBounds,
                       const SkMatrix* imageMatrix, float* maskScale) {
    const auto drawStock = [&] {
        reinterpret_cast<SmoothDraw>(originalDraw)(self, canvas, paint, rrect, image,
                                                    imageBounds, imageMatrix, maskScale);
    };
    if (!hooksActive.load(std::memory_order_acquire) || !smoothCornersEnabled(self) ||
        readValue<void*>(paint, kPaintPathEffect)) {
        drawStock();
        return;
    }
    const auto geometry = readValue<Outline>(rrect);
    const bool textured = image && readValue<void*>(image);
    if (textured) {
        // The OEM blur draw owns source sampling and blend modes. For a capsule
        // keep that operation and narrow its mask with the continuous contour.
        if (!maskScale && clipPath && save && restoreToCount && isMaterialCapsule(geometry) &&
            withContinuousPath(geometry, [&](const SkPath& path) {
                const hyperround::HwuiTraceSection trace("HRC Textured smooth draw");
                const int saveCount = save(canvas);
                clipPath(canvas, &path, 1, true);
                drawStock();
                restoreToCount(canvas, saveCount);
            })) {
            return;
        }
    } else if (withContinuousPath(geometry, [&](const SkPath& path) {
        const hyperround::HwuiTraceSection trace("HRC Smooth path draw");
        drawPath(canvas, &path, paint);
    })) {
        if (diagnosticsEnabled && !drawReported.test_and_set(std::memory_order_relaxed)) {
            __android_log_write(ANDROID_LOG_DEBUG, kLogTag, "Rendered a continuous HWUI path");
        }
        if (maskScale) {
            *maskScale = -1.0f;
        }
        return;
    }
    drawStock();
}

void replaceSmoothClip(void* self, SkCanvas* canvas, const SkRRect* rrect, int operation,
                       bool antialias, int depth) {
    if (hooksActive.load(std::memory_order_acquire) &&
        depth <= 0 &&
        readValue<int>(self, kDefaultClipDepth) <= 0 &&
        smoothCornersEnabled(self) &&
        withContinuousPath(readValue<Outline>(rrect), [&](const SkPath& path) {
            const hyperround::HwuiTraceSection trace("HRC Smooth path clip");
            clipPath(canvas, &path, operation, antialias);
        })) {
        if (diagnosticsEnabled && !clipReported.test_and_set(std::memory_order_relaxed)) {
            __android_log_write(ANDROID_LOG_DEBUG, kLogTag, "Clipped to a continuous HWUI path");
        }
        return;
    }
    reinterpret_cast<SmoothClip>(originalClip)(self, canvas, rrect, operation, antialias, depth);
}

hyperround::InstallResult installHooks(const hyperround::HookBackend& backend,
                                       std::string_view profileCache) {
    using hyperround::HwuiFunction;
    using hyperround::InstallResult;
    diagnosticsEnabled = __android_log_is_loggable(ANDROID_LOG_DEBUG, kLogTag, ANDROID_LOG_INFO);
    const auto profile = hyperround::resolveHwuiProfile(profileCache);
    if (profile.match.empty()) {
        return InstallResult::Skipped;
    }

    rawPath = profile.get<RawPath>(HwuiFunction::RawPath);
    copyPath = profile.get<CopyPath>(HwuiFunction::CopyPath);
    destroyPath = profile.get<DestroyPath>(HwuiFunction::DestroyPath);
    drawPath = profile.get<DrawPath>(HwuiFunction::DrawPath);
    clipPath = profile.get<ClipPath>(HwuiFunction::ClipPath);
    save = profile.get<Save>(HwuiFunction::Save);
    restoreToCount = profile.get<RestoreToCount>(HwuiFunction::Restore);
    getOutlinePath = profile.get<GetOutlinePath>(HwuiFunction::OutlinePath);
    isRoundRect = profile.get<IsRoundRect>(HwuiFunction::IsRoundRect);
    const bool paths = rawPath && copyPath && destroyPath;
    const bool scopedClip = clipPath && save && restoreToCount;

    bool failed = false;
    const auto hook = [&](HwuiFunction function, void* replacement, void** original, const char* name) {
        auto* target = profile.get(function);
        if (!target || profile.size(function) < 16U) {
            return false;
        }
        const int result = backend.hook(target, replacement, original);
        if (result != 0) {
            failed = true;
            __android_log_print(ANDROID_LOG_WARN, kLogTag, "%s hook failed (%d)", name, result);
        }
        return result == 0;
    };

    const bool draw = paths && drawPath &&
        hook(HwuiFunction::SmoothDraw, reinterpret_cast<void*>(replaceSmoothDraw),
             &originalDraw, "SmoothCorner draw");
    const bool clip = paths && clipPath &&
        hook(HwuiFunction::SmoothClip, reinterpret_cast<void*>(replaceSmoothClip),
             &originalClip, "SmoothCorner clip");
    hooksActive.store(draw || clip, std::memory_order_release);

    const auto normals = hyperround::installGlassNormalHooks(backend, profile);
    void* glassCapsuleReplacement = profile.glassHasOffscreen
        ? reinterpret_cast<void*>(replaceDrawGlass12)
        : reinterpret_cast<void*>(replaceDrawGlass11);
    const bool glass = normals == InstallResult::Installed ||
        (normals == InstallResult::Skipped && paths && scopedClip &&
         hook(HwuiFunction::GlassDraw, glassCapsuleReplacement, &originalGlass, "MiGlass capsule"));
    const auto bloom = hyperround::installMaterialBloomHook(backend, profile);
    const bool blur = paths && clipPath &&
        hook(HwuiFunction::BlurClip, reinterpret_cast<void*>(replaceClipBlurOutline),
             &originalClipBlurOutline, "Blur outline");

    if (diagnosticsEnabled) {
        __android_log_print(ANDROID_LOG_DEBUG, kLogTag,
                            "HWUI %.*s: smooth draw=%d clip=%d, blur=%d, glass=%d normals=%d offscreen=%d cache=%d, bloom=%d",
                            static_cast<int>(profile.match.size()), profile.match.data(),
                            draw, clip, blur, glass, normals == InstallResult::Installed,
                            profile.glassHasOffscreen, profile.glassCacheTunable,
                            bloom == InstallResult::Installed);
    }
    if (draw || clip || blur || glass || bloom == InstallResult::Installed) {
        return InstallResult::Installed;
    }
    return failed || normals == InstallResult::Failed || bloom == InstallResult::Failed
        ? InstallResult::Failed : InstallResult::Skipped;
}

}  // namespace

bool hyperround::hwuiDiagnosticsEnabled() {
    return diagnosticsEnabled;
}

hyperround::InstallResult hyperround::installHwuiHooks(const HookBackend& backend,
                                                       std::string_view profileCache) {
    static std::once_flag once;
    static InstallResult result;
    std::call_once(once, [&] { result = installHooks(backend, profileCache); });
    return result;
}
