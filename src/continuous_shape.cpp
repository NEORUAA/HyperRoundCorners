// Copyright 2026 Kyant
// SPDX-License-Identifier: Apache-2.0
// Adapted from Kyant/Shapes at 032af02e0ee88bd050d77997f25dd8adc2c49e1d.
// Ported to C++ for Skia, with support for translated bounds and elliptical radii.

#include "continuous_shape.h"

#include <algorithm>
#include <cmath>

namespace hyperround {
namespace {

constexpr double kInvSqrt2 = 0.7071067811865476;
constexpr double kExtension = 2.0 / 3.0;
// Exact trigonometric and Kyant G2 cubic/quartic constants for theta = pi / 8.
constexpr double kCos = 0.9238795325112867;
constexpr double kSin = 0.3826834323650898;
constexpr double kCot = 2.4142135623730951;
constexpr double kInvSin3 = 1.5 / (kSin * kSin * kSin);
constexpr double kG = kInvSqrt2; // cos^2(pi/8) - sin^2(pi/8) = cos(pi/4) = 1/sqrt(2)
constexpr double kCubicB = -2.4007241026262718;
constexpr double kCubicC0 = 1.9103108419838386;
constexpr double kCubicCSlope = -0.017459426695964141;
constexpr double kCubicD = -0.50942685043936553;
constexpr double kCurvature0 = 0.9985192378051366;
constexpr double kCurvatureSlope = 0.1062310957941010;

constexpr std::uint8_t kMove = 0;
constexpr std::uint8_t kLine = 1;
constexpr std::uint8_t kCubic = 4;
constexpr std::uint8_t kClose = 5;

struct DoublePoint {
    double x;
    double y;
};

using Corner = std::array<DoublePoint, 10>;

double solveCurvature(double fraction) {
    // Interpolate the endpoint roots, then refine the normalized cubic.
    const double c1 = kCubicC0 + kCubicCSlope * fraction;
    double k = kCurvature0 + kCurvatureSlope * fraction;
    for (int i = 0; i < 4; ++i) {
        const double fk = ((k + kCubicB) * k + c1) * k + kCubicD;
        const double dfk = (3.0 * k + 2.0 * kCubicB) * k + c1;
        k -= fk / dfk;
    }
    return k;
}

double solveDepressedQuartic(double p, double q, double r, double horizontal, double vertical) {
    // The initial estimate is fitted to the root for horizontal >= vertical.
    double x = 0.26550793 - 0.03339929 * horizontal + 0.00786845 * vertical;
    for (int i = 0; i < 3; ++i) {
        const double x2 = x * x;
        const double fx = (x2 + p) * x2 + q * x + r;
        const double dfx = (4.0 * x2 + 2.0 * p) * x + q;
        x -= fx / dfx;
    }
    return x;
}

Corner mirrorCorner(const Corner& source) {
    Corner mirrored;
    for (std::size_t i = 0; i < source.size(); ++i) {
        const auto& pt = source[source.size() - 1 - i];
        mirrored[i] = {1.0 - pt.y, 1.0 - pt.x};
    }
    return mirrored;
}

class CornerBuilder {
public:
    CornerBuilder()
        : mEndpointHalves{buildHalf(0.0), buildHalf(1.0)},
          mCache{build(0.0, 0.0), build(0.0, 1.0), build(1.0, 0.0), build(1.0, 1.0)} {}

    const Corner& get(double horizontal, double vertical) const {
        if ((horizontal == 0.0 || horizontal == 1.0) && (vertical == 0.0 || vertical == 1.0)) {
            const auto index = static_cast<std::size_t>(horizontal) * 2
                + static_cast<std::size_t>(vertical);
            return mCache[index];
        }
        // Uniform scaling keeps (horizontal, vertical) invariant across animation frames.
        struct DynamicEntry {
            double horizontal = -1.0;
            double vertical = -1.0;
            uint64_t lastUse = 0;
            Corner corner{};
        };
        struct DynamicCache {
            std::array<DynamicEntry, 16> entries{};
            std::size_t lastHit = 0;
            uint64_t clock = 0;
        };
        static thread_local DynamicCache dynamic;
        auto& recent = dynamic.entries[dynamic.lastHit];
        if (recent.horizontal == horizontal && recent.vertical == vertical) {
            recent.lastUse = ++dynamic.clock;
            return recent.corner;
        }
        for (std::size_t i = 0; i < dynamic.entries.size(); ++i) {
            auto& entry = dynamic.entries[i];
            if (entry.horizontal == horizontal && entry.vertical == vertical) {
                entry.lastUse = ++dynamic.clock;
                dynamic.lastHit = i;
                return entry.corner;
            }
        }
        auto victim = std::min_element(dynamic.entries.begin(), dynamic.entries.end(),
                                       [](const auto& a, const auto& b) {
                                           return a.lastUse < b.lastUse;
                                       });
        *victim = {horizontal, vertical, ++dynamic.clock, build(horizontal, vertical)};
        dynamic.lastHit = static_cast<std::size_t>(victim - dynamic.entries.begin());
        return victim->corner;
    }

private:
    struct Half {
        double curvature;
        double x0;
        double x1;
        double x2;
        DoublePoint end;
    };

    Half buildHalf(double fraction) const {
        const double extension = kExtension * fraction;
        const double curvature = solveCurvature(fraction);
        const double invCurvature = 1.0 / curvature;
        const DoublePoint end{
            kInvSqrt2 + (-kInvSqrt2 + kSin) * invCurvature,
            1.0 - kInvSqrt2 + (kInvSqrt2 - kCos) * invCurvature,
        };
        const double x2 = end.x - end.y * kCot;
        const double x1 = x2 - kInvSin3 * curvature * end.y * end.y;
        return {curvature, -extension, x1, x2, end};
    }

    Half half(double fraction) const {
        if (fraction == 0.0 || fraction == 1.0) {
            return mEndpointHalves[static_cast<std::size_t>(fraction)];
        }
        return buildHalf(fraction);
    }

    Corner build(double horizontal, double vertical) const {
        if (horizontal < vertical) {
            return mirrorCorner(build(vertical, horizontal));
        }
        const Half start = half(horizontal);
        const bool symmetric = horizontal == vertical;
        const Half finish = symmetric ? start : half(vertical);
        const DoublePoint p3 = start.end;
        const DoublePoint p6{1.0 - finish.end.y, 1.0 - finish.end.x};

        // Match the curvature of both side cubics at the central cubic's endpoints.
        const double a = 1.5 * start.curvature;
        const double dx = p6.x - p3.x;
        const double dy = p6.y - p3.y;
        const double c = -(kCos * dy - kSin * dx);
        double lambda3;
        double lambda6;
        if (symmetric) {
            lambda3 = (-kG + std::sqrt(kG * kG - 4.0 * a * c)) / (2.0 * a);
            lambda6 = lambda3;
        } else {
            const double b = 1.5 * finish.curvature;
            const double d = kSin * dy - kCos * dx;
            const double invAB2 = 1.0 / (a * b * b);
            const double p = 2.0 * (d / b);
            const double q = (kG * kG * kG) * invAB2;
            const double r = (a * d * d + c * kG * kG) * invAB2;
            lambda6 = solveDepressedQuartic(p, q, r, horizontal, vertical);
            lambda3 = (-d - b * lambda6 * lambda6) / kG;
        }

        return {{{start.x0, 0.0},
                 {start.x1, 0.0},
                 {start.x2, 0.0},
                 p3,
                 {p3.x + lambda3 * kCos, p3.y + lambda3 * kSin},
                 {p6.x - lambda6 * kSin, p6.y - lambda6 * kCos},
                 p6,
                 {1.0, 1.0 - finish.x2},
                 {1.0, 1.0 - finish.x1},
                 {1.0, 1.0 - finish.x0}}};
    }

    const std::array<Half, 2> mEndpointHalves;
    const std::array<Corner, 4> mCache;
};

const Corner& cornerFor(DoublePoint halfSize, DoublePoint radius) {
    static const CornerBuilder builder;
    const double horizontal = std::clamp((halfSize.x - radius.x) / radius.x, 0.0, 1.0);
    const double vertical = std::clamp((halfSize.y - radius.y) / radius.y, 0.0, 1.0);
    return builder.get(horizontal, vertical);
}

void writeCorner(Point* output, Point edge, DoublePoint radius, const Corner& corner,
                 bool right, bool bottom, bool reverse) {
    const double scaleX = right ? radius.x : -radius.x;
    const double scaleY = bottom ? -radius.y : radius.y;
    const double x = edge.x - scaleX;
    const double y = edge.y;
    for (std::size_t i = 0; i < corner.size(); ++i) {
        const DoublePoint point = corner[reverse ? corner.size() - 1 - i : i];
        output[i] = {
            static_cast<float>(x + point.x * scaleX),
            static_cast<float>(y + point.y * scaleY),
        };
    }
}

void writeUniformPath(const Rect& bounds, DoublePoint radius, const Corner& corner, PathData& path) {
    path.verbs = {kMove, kCubic, kCubic, kCubic, kLine, kCubic, kCubic, kCubic,
                  kLine, kCubic, kCubic, kCubic, kLine, kCubic, kCubic, kCubic, kClose};
    path.verbCount = 17;
    path.pointCount = 4 * corner.size();
    auto* out = path.points.data();
    writeCorner(out, {bounds.right, bounds.top}, radius, corner, true, false, false);
    writeCorner(out + 10, {bounds.right, bounds.bottom}, radius, corner, true, true, true);
    writeCorner(out + 20, {bounds.left, bounds.bottom}, radius, corner, false, true, false);
    writeCorner(out + 30, {bounds.left, bounds.top}, radius, corner, false, false, true);
}

} // namespace

bool buildTopLeftCorner(float halfWidth, float halfHeight, float radius, std::array<Point, 10>& points) {
    if (!std::isfinite(halfWidth) || !std::isfinite(halfHeight) || !std::isfinite(radius)) {
        return false;
    }
    const double clamped = std::min({halfWidth, halfHeight, radius});
    if (clamped <= 0.0 || (clamped == halfWidth && clamped == halfHeight)) {
        return false;
    }
    const DoublePoint radii{clamped, clamped};
    writeCorner(points.data(), {0, 0}, radii, cornerFor({halfWidth, halfHeight}, radii),
                false, false, true);
    return true;
}

bool buildContinuousPath(const Outline& outline, PathData& path) {
    path.pointCount = 0;
    path.verbCount = 0;
    const Rect bounds = outline.bounds;
    const DoublePoint halfSize{
        (static_cast<double>(bounds.right) - bounds.left) * 0.5,
        (static_cast<double>(bounds.bottom) - bounds.top) * 0.5,
    };
    if (!std::isfinite(halfSize.x) || !std::isfinite(halfSize.y)
        || halfSize.x <= 0.0 || halfSize.y <= 0.0) {
        return false;
    }

    const auto first = outline.radii.front();
    if (first.x == first.y && std::all_of(outline.radii.begin() + 1, outline.radii.end(),
            [first](Point p) { return p.x == first.x && p.y == first.y; })) {
        const double clamped = std::min({static_cast<double>(first.x), halfSize.x, halfSize.y});
        if (!std::isfinite(first.x) || clamped <= 0.0 ||
            (clamped == halfSize.x && clamped == halfSize.y)) {
            return false;
        }
        const DoublePoint radius{clamped, clamped};
        writeUniformPath(bounds, radius, cornerFor(halfSize, radius), path);
        return true;
    }

    std::array<DoublePoint, 4> radii{};
    bool anyRounded = false;
    bool fullOval = true;
    for (std::size_t i = 0; i < radii.size(); ++i) {
        const Point radius = outline.radii[i];
        if (!std::isfinite(radius.x) || !std::isfinite(radius.y)) {
            return false;
        }
        if (radius.x <= 0.0f || radius.y <= 0.0f) {
            fullOval = false;
            continue;
        }

        // Shapes caps scalar radii at half the short edge. Scale both axes together
        // for elliptical corners to retain the requested axis ratio.
        if (radius.x == radius.y) {
            const double clamped = std::min({static_cast<double>(radius.x), halfSize.x, halfSize.y});
            radii[i] = {clamped, clamped};
        } else {
            const double scaleX = halfSize.x / radius.x;
            const double scaleY = halfSize.y / radius.y;
            const double scale = std::min({1.0, scaleX, scaleY});
            radii[i] = {scale == scaleX ? halfSize.x : radius.x * scale,
                        scale == scaleY ? halfSize.y : radius.y * scale};
        }
        anyRounded = true;
        fullOval = fullOval && radii[i].x == halfSize.x && radii[i].y == halfSize.y;
    }
    if (!anyRounded || fullOval) {
        return false;
    }

    constexpr std::array<std::size_t, 4> clockwiseFromTopRight{1, 2, 3, 0};
    DoublePoint lastRadius{};
    const Corner* corner = nullptr;
    for (std::size_t i : clockwiseFromTopRight) {
        const DoublePoint radius = radii[i];
        const bool right = i == 1 || i == 2;
        const bool bottom = i == 2 || i == 3;
        const Point edge{right ? bounds.right : bounds.left, bottom ? bounds.bottom : bounds.top};
        path.verbs[path.verbCount++] = path.pointCount == 0 ? kMove : kLine;
        if (radius.x == 0.0 || radius.y == 0.0) {
            path.points[path.pointCount++] = edge;
            continue;
        }
        if (radius.x != lastRadius.x || radius.y != lastRadius.y) {
            corner = &cornerFor(halfSize, radius);
            lastRadius = radius;
        }
        std::fill_n(path.verbs.data() + path.verbCount, 3, kCubic);
        path.verbCount += 3;
        writeCorner(path.points.data() + path.pointCount, edge, radius, *corner,
                    right, bottom, i == 0 || i == 2);
        path.pointCount += corner->size();
    }
    path.verbs[path.verbCount++] = kClose;
    return true;
}

} // namespace hyperround
