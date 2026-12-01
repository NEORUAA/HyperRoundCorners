// Copyright 2026 Kyant
// SPDX-License-Identifier: Apache-2.0
// Adapted from Kyant/Shapes at 032af02e0ee88bd050d77997f25dd8adc2c49e1d.
// Ported to C++ for Skia, with support for translated bounds and elliptical radii.

#include "continuous_shape.h"

#include <algorithm>
#include <cmath>

namespace hyperround {
namespace {

constexpr double kSqrt2 = 1.4142135623730951;
constexpr double kInvSqrt2 = 0.7071067811865476;
constexpr double kTheta = 0.39269908169872414;
constexpr double kExtension = 2.0 / 3.0;

constexpr std::uint8_t kMove = 0;
constexpr std::uint8_t kLine = 1;
constexpr std::uint8_t kCubic = 4;
constexpr std::uint8_t kClose = 5;

struct DoublePoint {
    double x;
    double y;
};

using Corner = std::array<DoublePoint, 10>;

double solveCubicSingle(double a, double b, double c, double d) {
    const double f = (3.0 * c / a - b * b / (a * a)) / 3.0;
    const double g = (2.0 * b * b * b / (a * a * a) - 9.0 * b * c / (a * a)
                      + 27.0 * d / a) / 27.0;
    const double h = std::max(0.0, g * g / 4.0 + f * f * f / 27.0);
    const double sqrtH = std::sqrt(h);
    return std::cbrt(-g / 2.0 + sqrtH) + std::cbrt(-g / 2.0 - sqrtH) - b / (3.0 * a);
}

double solveDepressedQuarticSingle(double p, double q, double r) {
    const double b = -p / 2.0;
    const double c = -r;
    const double d = r * p / 2.0 - q * q / 8.0;
    const double f = (3.0 * c - b * b) / 3.0;
    const double g = (2.0 * b * b * b - 9.0 * b * c + 27.0 * d) / 27.0;
    const double radius = std::sqrt(std::max(0.0, -f * f * f / 27.0));
    const double cosArg = radius > 0.0 ? std::clamp(-g / (2.0 * radius), -1.0, 1.0) : 0.0;
    const double phi = std::acos(cosArg);
    const double y = 2.0 * std::sqrt(std::max(0.0, -f / 3.0)) * std::cos(phi / 3.0);
    const double z = y - b / 3.0;
    const double u = std::sqrt(std::max(0.0, 2.0 * z - p));
    const double inner = u > 0.0 ? std::max(0.0, u * u - 4.0 * (z + q / (2.0 * u))) : 0.0;
    return (u - std::sqrt(inner)) / 2.0;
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
            uint64_t clock = 0;
        };
        static thread_local DynamicCache dynamic;
        for (auto& entry : dynamic.entries) {
            if (entry.horizontal == horizontal && entry.vertical == vertical) {
                entry.lastUse = ++dynamic.clock;
                return entry.corner;
            }
        }
        auto victim = std::min_element(dynamic.entries.begin(), dynamic.entries.end(),
                                       [](const auto& a, const auto& b) {
                                           return a.lastUse < b.lastUse;
                                       });
        *victim = {horizontal, vertical, ++dynamic.clock, build(horizontal, vertical)};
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
        const double curvature = solveCubicSingle(
            mK3, mK2, mK1 + 8.0 * (-extension) * mSin3 * mSin, mK0);
        const DoublePoint end{
            kInvSqrt2 + (-kInvSqrt2 + mSin) / curvature,
            1.0 - kInvSqrt2 + (kInvSqrt2 - mCos) / curvature,
        };
        const double x2 = end.x - end.y * mCot;
        const double x1 = x2 - 1.5 * curvature * end.y * end.y / mSin3;
        return {curvature, -extension, x1, x2, end};
    }

    Half half(double fraction) const {
        if (fraction == 0.0 || fraction == 1.0) {
            return mEndpointHalves[static_cast<std::size_t>(fraction)];
        }
        return buildHalf(fraction);
    }

    Corner build(double horizontal, double vertical) const {
        const Half start = half(horizontal);
        const bool symmetric = horizontal == vertical;
        const Half finish = symmetric ? start : half(vertical);
        const DoublePoint p3 = start.end;
        const DoublePoint p6{1.0 - finish.end.y, 1.0 - finish.end.x};

        // Match the curvature of both side cubics at the central cubic's endpoints.
        const double a = 1.5 * start.curvature;
        const double g = mCos2 - mSin2;
        const double dx = p6.x - p3.x;
        const double dy = p6.y - p3.y;
        const double c = -(mCos * dy - mSin * dx);
        double lambda3;
        double lambda6;
        if (symmetric) {
            lambda3 = (-g + std::sqrt(g * g - 4.0 * a * c)) / (2.0 * a);
            lambda6 = lambda3;
        } else {
            const double b = 1.5 * finish.curvature;
            const double d = mSin * dy - mCos * dx;
            const double p = 2.0 * (d / b);
            const double q = g * g * g / (a * b * b);
            const double r = (a * d * d + c * g * g) / (a * b * b);
            lambda6 = solveDepressedQuarticSingle(p, q, r);
            lambda3 = (-d - b * lambda6 * lambda6) / g;
        }

        return {{{start.x0, 0.0},
                 {start.x1, 0.0},
                 {start.x2, 0.0},
                 p3,
                 {p3.x + lambda3 * mCos, p3.y + lambda3 * mSin},
                 {p6.x - lambda6 * mSin, p6.y - lambda6 * mCos},
                 p6,
                 {1.0, 1.0 - finish.x2},
                 {1.0, 1.0 - finish.x1},
                 {1.0, 1.0 - finish.x0}}};
    }

    const double mCos = std::cos(kTheta);
    const double mSin = std::sin(kTheta);
    const double mCot = 1.0 / std::tan(kTheta);
    const double mCos2 = mCos * mCos;
    const double mSin2 = mSin * mSin;
    const double mCos3 = mCos2 * mCos;
    const double mSin3 = mSin2 * mSin;
    const double mK0 = 27.0 * (kSqrt2 - 6.0 * mCos + 6.0 * kSqrt2 * mCos2 - 4.0 * mCos3) * mCot
        + 2.0 * mSin * (-9.0 + 2.0 * (kSqrt2 - 2.0 * mSin) * mSin3
                        + 2.0 * kSqrt2 * mCos * (9.0 + mSin2)
                        - 2.0 * mCos2 * (9.0 + 2.0 * mSin2));
    const double mK1 = -81.0 * (-2.0 + kSqrt2 + 4.0 * (-1.0 + kSqrt2) * mCos
                              + 2.0 * (-2.0 + kSqrt2) * mCos2) * mCot
        - 4.0 * mSin * (-9.0 + 9.0 * kSqrt2 + kSqrt2 * mSin3
                        + (-2.0 + kSqrt2) * mCos * (9.0 + mSin2));
    const double mK2 = 9.0 * (9.0 * (-4.0 + 3.0 * kSqrt2 + (-6.0 + 4.0 * kSqrt2) * mCos) * mCot
                             + (-6.0 + 4.0 * kSqrt2) * mSin);
    const double mK3 = 27.0 * (10.0 - 7.0 * kSqrt2) * mCot;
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
