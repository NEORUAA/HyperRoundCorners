#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace hyperround {

struct Point {
    float x;
    float y;
};

struct Rect {
    float left;
    float top;
    float right;
    float bottom;
};

struct Outline {
    Rect bounds;
    std::array<Point, 4> radii; // Top left, top right, bottom right, bottom left.
};

struct PathData {
    std::array<Point, 40> points;
    std::array<std::uint8_t, 18> verbs;
    std::size_t pointCount;
    std::size_t verbCount;
};

// Rectangles, full ovals and invalid outlines are left to the caller's native path.
bool buildContinuousPath(const Outline& outline, PathData& path);

// The same clockwise top-left contour used by a uniform path with an origin of (0, 0).
bool buildTopLeftCorner(float halfWidth, float halfHeight, float radius, std::array<Point, 10>& points);

} // namespace hyperround
