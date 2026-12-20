#ifndef GRAPHMATH_H
#define GRAPHMATH_H

#include <cmath>

struct Vec2 {
    float x = 0.0f;
    float y = 0.0f;

    constexpr Vec2() = default;
    constexpr Vec2(float x_, float y_) : x(x_), y(y_) {}

    constexpr Vec2 operator+(const Vec2& rhs) const { return {x + rhs.x, y + rhs.y}; }
    constexpr Vec2 operator-(const Vec2& rhs) const { return {x - rhs.x, y - rhs.y}; }
    constexpr Vec2 operator*(float s) const { return {x * s, y * s}; }

    Vec2& operator+=(const Vec2& rhs) {
        x += rhs.x;
        y += rhs.y;
        return *this;
    }
    Vec2& operator-=(const Vec2& rhs) {
        x -= rhs.x;
        y -= rhs.y;
        return *this;
    }

    constexpr bool operator==(const Vec2& rhs) const { return x == rhs.x && y == rhs.y; }
    constexpr bool operator!=(const Vec2& rhs) const { return !(*this == rhs); }

    bool isFinite() const { return std::isfinite(x) && std::isfinite(y); }
};

struct Rect {
    Vec2 min{0.0f, 0.0f};
    Vec2 max{0.0f, 0.0f};

    constexpr Rect() = default;
    constexpr Rect(Vec2 min_, Vec2 max_) : min(min_), max(max_) {}
    constexpr Rect(float x0, float y0, float x1, float y1) : min{x0, y0}, max{x1, y1} {}

    constexpr float width() const { return max.x - min.x; }
    constexpr float height() const { return max.y - min.y; }
    constexpr Vec2 size() const { return {width(), height()}; }
    constexpr Vec2 center() const { return {(min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f}; }

    constexpr bool operator==(const Rect& rhs) const { return min == rhs.min && max == rhs.max; }
    constexpr bool operator!=(const Rect& rhs) const { return !(*this == rhs); }
};

#endif // GRAPHMATH_H
