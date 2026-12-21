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
inline constexpr float kDefaultLinkCullPadding = 120.0f;

inline constexpr float kFlowLodWireMinZoom = 0.15f;
inline constexpr float kFlowLodMarkerMinZoom = 0.35f;
inline constexpr float kFlowLodHighPolyMinZoom = 0.75f;
inline constexpr float kFlowMinScreenMarkerSpacing = 24.0f;

// Low-zoom wire tessellation LOD thresholds (applied in Link::Draw only; hit-testing m_Path unchanged).
inline constexpr float kWireDrawLodThreshold = 0.20f;
inline constexpr float kWireDrawUltraLowZoom = 0.08f;

enum class FlowLodMode {
    Skip,
    WireOnly,
    LowPolyMarkers,
    FullMarkers
};

struct FlowLodParams {
    FlowLodMode mode = FlowLodMode::Skip;
    float effectiveMarkerDistance = 30.0f;
    int markerSegments = 0;
};

struct WireDrawLodParams {
    bool simplified = false;            // True when zoom < kWireDrawLodThreshold (0.20)
    int bezierSegments = 0;             // 0 = adaptive ImGui tessellation; >0 = coarse segments per Bezier span
    float polylineMinCanvasStep = 0.0f; // >0 = decimate consecutive polyline vertices closer than this canvas step
};

// Pin-proximate flow-label anchor encoding (passed transparently via staggerIndex):
// Bit 16 selects anchoring near the target (input) pin instead of the source (output) pin
// (used automatically for fan-out splitter branches and alternating parallel multi-wires).
inline constexpr size_t kLabelTargetSideFlag = static_cast<size_t>(1u) << 16;
inline constexpr float kLabelPinBaseOffsetPx = 50.0f;
inline constexpr float kLabelPinOffsets[5] = { 50.0f, 92.0f, 134.0f, 70.0f, 112.0f };
inline constexpr float kStaggerFractions[5] = { 0.50f, 0.36f, 0.64f, 0.28f, 0.72f };

// Computes zoom-adaptive flow animation LOD parameters (REV-8, §5.2):
// - zoom < 0.15: Skip draw entirely
// - 0.15 <= zoom < 0.35: Wire glow only (0 markers)
// - 0.35 <= zoom < 0.75: Wire glow + 6-segment markers, spacing >= max(base, 24/zoom)
// - zoom >= 0.75: Wire glow + 12-segment markers, spacing >= max(base, 24/zoom)
FlowLodParams computeFlowLodParams(float zoom, float baseMarkerDistance);

// Computes zoom-adaptive wire draw tessellation LOD parameters (without affecting wire hit-testing):
// - zoom >= 0.20: full adaptive Bezier tessellation & full polyline with sharp-turn caps
// - 0.08 <= zoom < 0.20: 5-segment cubic Bezier spans & 2px-screen decimated polylines
// - zoom < 0.08: 3-segment cubic Bezier spans & 2px-screen decimated polylines
WireDrawLodParams computeWireDrawLodParams(float zoom);

// Computes a conservative axis-aligned bounding box enclosing endpoint rects `fromBounds` and
// `toBounds` plus all finite `waypoints`, expanded outward by `padding`.
Rect computeConnectionAABB(
    const Rect& fromBounds,
    const Rect& toBounds,
    std::span<const Vec2> waypoints,
    float padding = kDefaultLinkCullPadding);

// Computes an axis-aligned bounding box enclosing points `start`, `end`, and all finite `waypoints`,
// expanded outward by `padding`.
Rect computeLinkPointsAABB(
    Vec2 start,
    Vec2 end,
    std::span<const Vec2> waypoints,
    float padding = 0.0f);

// Returns true iff two axis-aligned rectangles overlap (inclusive of edges).
bool rectsOverlap(const Rect& a, const Rect& b);

// Returns true iff a connection's conservative AABB (endpoints + waypoints + padding) overlaps `viewRect`.
bool isConnectionVisibleInRect(
    const Rect& fromBounds,
    const Rect& toBounds,
    std::span<const Vec2> waypoints,
    const Rect& viewRect,
    float padding = kDefaultLinkCullPadding);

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
// Otherwise it floats near the source/target pin and slides clear of endpoint node bounds and waypoint handles.
FlowLabelAnchor computeFlowLabelAnchor(
    const WirePath& path,
    std::span<const Vec2> waypoints,
    size_t staggerIndex = 0,
    float zoom = 1.0f,
    float minZoom = kDefaultMinLabelZoom,
    float minScreenLengthPx = kDefaultMinLabelScreenLength,
    std::optional<size_t> labelWaypointIndex = std::nullopt,
    Vec2 labelHalfSize = Vec2{24.0f, 8.0f},
    const Rect* startNodeBounds = nullptr,
    const Rect* endNodeBounds = nullptr);

// Computes deterministic per-connection stagger indices for fan-out splitters
// (>= 2 outgoing links on the same output port) and parallel multi-wires
// (>= 2 links connecting the same pair of nodes). Returns one index per input entry.
std::vector<size_t> computeLinkStaggerIndices(std::span<const LinkTopologyEntry> links);

} // namespace wire_geom

#endif // WIREGEOMETRY_H
