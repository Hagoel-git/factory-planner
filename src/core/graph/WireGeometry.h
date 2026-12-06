#ifndef WIREGEOMETRY_H
#define WIREGEOMETRY_H

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "core/graph/GraphMath.h"

enum class LinkStyle {
    Bezier,
    Straight,
    RightAngle
};

struct CubicBezierSegment {
    Vec2 p0;
    Vec2 p1;
    Vec2 p2;
    Vec2 p3;
    size_t waypointSpan = 0;
};

struct WireStraightRun {
    size_t startPolyIndex = 0;
    size_t endPolyIndex = 0;
    float length = 0.0f;
    bool isStub = false;
};

struct WirePath {
    LinkStyle style = LinkStyle::Bezier;
    std::vector<Vec2> polyline;
    std::vector<float> cumulativeLengths;
    // Size == max(0, polyline.size() - 1): waypoint span index [0..waypoints.size()] for each polyline edge
    std::vector<size_t> edgeWaypointSpan;
    std::vector<CubicBezierSegment> bezierSegments;
    std::vector<WireStraightRun> straightRuns;
    float totalLength = 0.0f;
    Rect bounds{};
};

struct WirePointHitResult {
    bool hit = false;
    float distance = 0.0f;
    Vec2 closestPoint{};
    size_t waypointSpan = 0;
    float arcDistance = 0.0f;
};

struct FlowLabelAnchor {
    Vec2 position{};
    Vec2 tangent{1.0f, 0.0f};
    float t = 0.5f;
    float totalLength = 0.0f;
    size_t waypointSpan = 0;
    bool anchoredOnWaypoint = false;
    bool visible = false;
};

struct LinkTopologyEntry {
    uint64_t connectionId = 0;
    uint64_t fromPortId = 0;
    uint64_t toPortId = 0;
    uint64_t fromNodeId = 0;
    uint64_t toNodeId = 0;
    float fromNodeY = 0.0f;
    float toNodeY = 0.0f;
    size_t fromPortOrder = 0;
    size_t toPortOrder = 0;
};

namespace wire_geom {

inline constexpr float kStraightPinStub = 12.0f;
inline constexpr float kStraightCornerRadius = 4.0f;
inline constexpr float kRightAnglePinStub = 16.0f;
inline constexpr float kRightAngleCornerRadius = 6.0f;
inline constexpr float kDefaultMinLabelZoom = 0.45f;
inline constexpr float kDefaultMinLabelScreenLength = 24.0f;
inline constexpr float kWaypointLabelClearance = 18.0f;

inline constexpr float kStaggerFractions[5] = { 0.50f, 0.36f, 0.64f, 0.28f, 0.72f };

// Computes render-ready, hit-test-ready multi-segment geometry for a wire
// connecting `start` (exiting along `startDir`) through `waypoints` to `end`
// (pin outward direction `endDir`, i.e., wire arrives along `-endDir`).
WirePath computeWirePath(
    Vec2 start,
    Vec2 end,
    Vec2 startDir,
    Vec2 endDir,
    std::span<const Vec2> waypoints,
    LinkStyle style,
    float linkStrength = 100.0f);

// Samples a point, optional unit tangent, and optional waypoint span along a WirePath at arc-length `dist`.
Vec2 sampleWirePathPoint(
    const WirePath& path,
    float dist,
    Vec2* outTangent = nullptr,
    size_t* outWaypointSpan = nullptr);

// Tests distance from `point` to `path` and returns the closest point and waypoint insertion span.
WirePointHitResult hitTestWirePathPoint(const WirePath& path, Vec2 point, float maxDistance);

// Tests whether `path` is contained in (or intersects, when `allowIntersect` is true) `rect`.
bool hitTestWirePathRect(const WirePath& path, const Rect& rect, bool allowIntersect = true);

// Tests whether a line segment intersects an axis-aligned rectangle.
bool segmentIntersectsRect(Vec2 a, Vec2 b, const Rect& rect);

// Computes the connection flow-label anchor position, tangent, waypoint span, and visibility.
// When `labelWaypointIndex` is set and in range, the label sits directly on that waypoint.
// Otherwise it floats automatically along the wire and nudges clear of existing waypoint handles.
FlowLabelAnchor computeFlowLabelAnchor(
    const WirePath& path,
    std::span<const Vec2> waypoints,
    size_t staggerIndex = 0,
    float zoom = 1.0f,
    float minZoom = kDefaultMinLabelZoom,
    float minScreenLengthPx = kDefaultMinLabelScreenLength,
    std::optional<size_t> labelWaypointIndex = std::nullopt);

// Computes deterministic per-connection stagger indices for fan-out splitters
// (>= 2 outgoing links on the same output port) and parallel multi-wires
// (>= 2 links connecting the same pair of nodes). Returns one index per input entry.
std::vector<size_t> computeLinkStaggerIndices(std::span<const LinkTopologyEntry> links);

} // namespace wire_geom

#endif // WIREGEOMETRY_H
