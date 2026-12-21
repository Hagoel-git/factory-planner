#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <set>
#include <vector>

#include "common/CopyBuffer.h"
#include "core/data/GameDataLoader.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/WireGeometry.h"
#include "services/ProjectIo.h"
#include "services/SettingsManager.h"
#include "services/UndoRedoSystem.h"

namespace {

gamedata::GamePackage makeSimpleTestPackage() {
    const char* kManifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "wire_test", "name": "Wire Test", "data_version": "1.0" },
      "units": { "recipe_time": "s", "default_rate": "min" },
      "resources": [
        { "id": "iron_ore", "name": "Iron Ore" },
        { "id": "iron_ingot", "name": "Iron Ingot" },
        { "id": "iron_plate", "name": "Iron Plate" }
      ],
      "machines": [
        { "id": "miner", "name": "Miner", "speed": 1.0, "categories": ["mine"] },
        { "id": "smelter", "name": "Smelter", "speed": 1.0, "categories": ["smelt"] },
        { "id": "press", "name": "Press", "speed": 1.0, "categories": ["press"] }
      ],
      "recipes": [
        { "id": "mine_iron", "name": "Mine Iron", "category": "mine", "time": 1.0,
          "in": [], "out": [["iron_ore", 1]] },
        { "id": "smelt_iron", "name": "Smelt Iron", "category": "smelt", "time": 1.0,
          "in": [["iron_ore", 1]], "out": [["iron_ingot", 1]] },
        { "id": "press_plate", "name": "Press Plate", "category": "press", "time": 1.0,
          "in": [["iron_ingot", 1]], "out": [["iron_plate", 1]] }
      ]
    })JSON";
    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    const bool ok = gamedata::loadGamePackageFromMemory(kManifest, {}, pkg, report);
    EXPECT_TRUE(ok) << (report.errors.empty() ? "" : report.errors.front().formatted);
    return pkg;
}

float vecLen(Vec2 v) {
    return std::sqrt(v.x * v.x + v.y * v.y);
}

Vec2 vecNorm(Vec2 v) {
    const float l = vecLen(v);
    return (l > 1e-6f) ? Vec2{v.x / l, v.y / l} : Vec2{0.0f, 0.0f};
}

} // namespace

// =============================================================================
// 1. Pure WireGeometry Tests (Bezier, Straight, RightAngle, Bounds, Hit-Testing)
// =============================================================================

TEST(WireGeometryTest, BezierSingleAndMultiSegmentC1ContinuityAndBounds) {
    const Vec2 start{0.0f, 0.0f};
    const Vec2 end{400.0f, 120.0f};
    const Vec2 startDir{1.0f, 0.0f};
    const Vec2 endDir{-1.0f, 0.0f};

    // Single segment (no waypoints)
    const WirePath single = wire_geom::computeWirePath(start, end, startDir, endDir, {}, LinkStyle::Bezier, 100.0f);
    ASSERT_EQ(single.bezierSegments.size(), 1u);
    EXPECT_EQ(single.bezierSegments[0].p0, start);
    EXPECT_EQ(single.bezierSegments[0].p3, end);
    EXPECT_GT(single.totalLength, vecLen(end - start));
    EXPECT_LE(single.bounds.min.x, start.x);
    EXPECT_GE(single.bounds.max.x, end.x);
    EXPECT_LE(single.bounds.min.y, start.y);
    EXPECT_GE(single.bounds.max.y, end.y);

    // Multi-segment through 2 waypoints
    const std::vector<Vec2> wps{{120.0f, 200.0f}, {280.0f, -60.0f}};
    const WirePath multi = wire_geom::computeWirePath(start, end, startDir, endDir, wps, LinkStyle::Bezier, 100.0f);
    ASSERT_EQ(multi.bezierSegments.size(), 3u);

    // Passes exactly through every waypoint
    EXPECT_EQ(multi.bezierSegments[0].p0, start);
    EXPECT_EQ(multi.bezierSegments[0].p3, wps[0]);
    EXPECT_EQ(multi.bezierSegments[1].p0, wps[0]);
    EXPECT_EQ(multi.bezierSegments[1].p3, wps[1]);
    EXPECT_EQ(multi.bezierSegments[2].p0, wps[1]);
    EXPECT_EQ(multi.bezierSegments[2].p3, end);

    // Pin exit and entry tangents are horizontal (+X)
    const Vec2 exitDir = vecNorm(multi.bezierSegments[0].p1 - multi.bezierSegments[0].p0);
    const Vec2 enterDir = vecNorm(multi.bezierSegments[2].p3 - multi.bezierSegments[2].p2);
    EXPECT_NEAR(exitDir.x, 1.0f, 1e-4f);
    EXPECT_NEAR(exitDir.y, 0.0f, 1e-4f);
    EXPECT_NEAR(enterDir.x, 1.0f, 1e-4f);
    EXPECT_NEAR(enterDir.y, 0.0f, 1e-4f);

    // C1 / G1 tangent direction continuity across each interior waypoint
    for (size_t i = 0; i < wps.size(); ++i) {
        const auto& prevSeg = multi.bezierSegments[i];
        const auto& nextSeg = multi.bezierSegments[i + 1];
        const Vec2 inDir = vecNorm(prevSeg.p3 - prevSeg.p2);
        const Vec2 outDir = vecNorm(nextSeg.p1 - nextSeg.p0);
        const float cosAngle = inDir.x * outDir.x + inDir.y * outDir.y;
        EXPECT_GT(cosAngle, 0.9999f) << "Tangent discontinuity at waypoint " << i;
    }

    // Bounds enclose endpoints and waypoints
    for (const Vec2& wp : wps) {
        EXPECT_LE(multi.bounds.min.x, wp.x + 1e-3f);
        EXPECT_GE(multi.bounds.max.x, wp.x - 1e-3f);
        EXPECT_LE(multi.bounds.min.y, wp.y + 1e-3f);
        EXPECT_GE(multi.bounds.max.y, wp.y - 1e-3f);
    }
}

TEST(WireGeometryTest, StraightStubsCornerRoundingAndBounds) {
    const Vec2 start{0.0f, 0.0f};
    const Vec2 end{300.0f, 100.0f};
    const std::vector<Vec2> wps{{150.0f, 180.0f}};

    const WirePath path = wire_geom::computeWirePath(
        start, end, {1.0f, 0.0f}, {-1.0f, 0.0f}, wps, LinkStyle::Straight);

    ASSERT_GE(path.polyline.size(), 6u);
    EXPECT_EQ(path.polyline.front(), start);
    EXPECT_EQ(path.polyline.back(), end);
    EXPECT_GT(path.totalLength, vecLen(end - start));

    // Bounds cover start, end, and waypoint
    EXPECT_LE(path.bounds.min.x, 0.0f);
    EXPECT_GE(path.bounds.max.x, 300.0f);
    EXPECT_LE(path.bounds.min.y, 0.0f);
    EXPECT_GE(path.bounds.max.y, 180.0f);

    // Waypoint lies close to rounded corner (within bevel radius)
    const auto hitWp = wire_geom::hitTestWirePathPoint(path, wps[0], 5.0f);
    EXPECT_TRUE(hitWp.hit);
    EXPECT_LE(hitWp.distance, wire_geom::kStraightCornerRadius);

    // Short horizontal gap does not create oversized stubs that overshoot
    const WirePath shortPath = wire_geom::computeWirePath(
        {0.0f, 0.0f}, {16.0f, 0.0f}, {1.0f, 0.0f}, {-1.0f, 0.0f}, {}, LinkStyle::Straight);
    EXPECT_NEAR(shortPath.totalLength, 16.0f, 0.5f);

    // Backward almost-horizontal Straight link omits backward-fighting stubs (no 180-deg hairpin spike)
    const Vec2 bStart{300.0f, 100.0f};
    const Vec2 bEnd{0.0f, 112.0f};
    const WirePath backPath = wire_geom::computeWirePath(
        bStart, bEnd, {1.0f, 0.0f}, {-1.0f, 0.0f}, {}, LinkStyle::Straight);
    ASSERT_EQ(backPath.polyline.size(), 2u);
    EXPECT_EQ(backPath.polyline.front(), bStart);
    EXPECT_EQ(backPath.polyline.back(), bEnd);
    EXPECT_GE(backPath.bounds.min.x, bEnd.x - 1e-3f);
    EXPECT_LE(backPath.bounds.max.x, bStart.x + 1e-3f);
    EXPECT_NEAR(backPath.totalLength, vecLen(bEnd - bStart), 1e-3f);

    // Backward waypoint behind start pin also suppresses the start stub without hairpin overshoot
    const std::vector<Vec2> backWp{{120.0f, 105.0f}};
    const WirePath backWpPath = wire_geom::computeWirePath(
        bStart, bEnd, {1.0f, 0.0f}, {-1.0f, 0.0f}, backWp, LinkStyle::Straight);
    EXPECT_GE(backWpPath.bounds.min.x, bEnd.x - 1e-3f);
    EXPECT_LE(backWpPath.bounds.max.x, bStart.x + 1e-3f);
}

TEST(WireGeometryTest, RightAngleForwardLoopbackAndWaypointsAxisAligned) {
    auto assertStraightRunsAxisAligned = [](const WirePath& path) {
        ASSERT_FALSE(path.straightRuns.empty());
        for (const auto& run : path.straightRuns) {
            ASSERT_LT(run.startPolyIndex, path.polyline.size());
            ASSERT_LT(run.endPolyIndex, path.polyline.size());
            const Vec2 a = path.polyline[run.startPolyIndex];
            const Vec2 b = path.polyline[run.endPolyIndex];
            const float dx = std::abs(b.x - a.x);
            const float dy = std::abs(b.y - a.y);
            EXPECT_TRUE(dx < 0.5f || dy < 0.5f)
                << "Non-axis-aligned straight run from (" << a.x << "," << a.y
                << ") to (" << b.x << "," << b.y << ")";
        }
    };

    // 1. Forward 0 waypoints
    const WirePath fwd = wire_geom::computeWirePath(
        {0.0f, 0.0f}, {200.0f, 100.0f}, {1.0f, 0.0f}, {-1.0f, 0.0f}, {}, LinkStyle::RightAngle);
    assertStraightRunsAxisAligned(fwd);
    EXPECT_EQ(fwd.polyline.front(), (Vec2{0.0f, 0.0f}));
    EXPECT_EQ(fwd.polyline.back(), (Vec2{200.0f, 100.0f}));

    // 2. Backward loopback 0 waypoints
    const WirePath loop = wire_geom::computeWirePath(
        {200.0f, 0.0f}, {0.0f, 0.0f}, {1.0f, 0.0f}, {-1.0f, 0.0f}, {}, LinkStyle::RightAngle);
    assertStraightRunsAxisAligned(loop);
    EXPECT_GT(loop.bounds.max.x, 210.0f);
    EXPECT_LT(loop.bounds.min.x, -10.0f);
    EXPECT_LT(loop.bounds.min.y, -20.0f);

    // 3. Single waypoint between start.y and end.y puts vertical spine at wp.x
    const std::vector<Vec2> wpMid{{220.0f, 50.0f}};
    const WirePath oneMid = wire_geom::computeWirePath(
        {0.0f, 0.0f}, {300.0f, 100.0f}, {1.0f, 0.0f}, {-1.0f, 0.0f}, wpMid, LinkStyle::RightAngle);
    assertStraightRunsAxisAligned(oneMid);
    EXPECT_TRUE(wire_geom::hitTestWirePathPoint(oneMid, wpMid[0], 1.5f).hit);

    // 4. Two waypoints framing an obstacle (U-channel)
    const std::vector<Vec2> wpU{{100.0f, 180.0f}, {220.0f, 180.0f}};
    const WirePath uChan = wire_geom::computeWirePath(
        {0.0f, 0.0f}, {300.0f, 0.0f}, {1.0f, 0.0f}, {-1.0f, 0.0f}, wpU, LinkStyle::RightAngle);
    assertStraightRunsAxisAligned(uChan);
    EXPECT_TRUE(wire_geom::hitTestWirePathPoint(uChan, {160.0f, 180.0f}, 1.5f).hit);
    EXPECT_GE(uChan.bounds.max.y, 179.0f);
}

TEST(WireGeometryTest, PointAndRectHitTestingAcrossAllStyles) {
    const Vec2 start{0.0f, 0.0f};
    const Vec2 end{400.0f, 0.0f};
    const std::vector<Vec2> wps{{130.0f, 120.0f}, {270.0f, 120.0f}};

    const LinkStyle styles[] = { LinkStyle::Bezier, LinkStyle::Straight, LinkStyle::RightAngle };
    for (LinkStyle style : styles) {
        const WirePath path = wire_geom::computeWirePath(
            start, end, {1.0f, 0.0f}, {-1.0f, 0.0f}, wps, style);

        // Verify each span hits and reports the exact waypointSpan for insertion
        for (size_t span = 0; span <= wps.size(); ++span) {
            // Find a polyline edge belonging to this span and test its midpoint
            bool foundEdge = false;
            for (size_t e = 0; e < path.edgeWaypointSpan.size(); ++e) {
                if (path.edgeWaypointSpan[e] == span) {
                    const Vec2 mid = (path.polyline[e] + path.polyline[e + 1]) * 0.5f;
                    const auto hit = wire_geom::hitTestWirePathPoint(path, mid, 5.0f);
                    EXPECT_TRUE(hit.hit) << "Failed point hit on span " << span;
                    EXPECT_EQ(hit.waypointSpan, span);
                    EXPECT_LT(hit.distance, 1.0f);
                    foundEdge = true;
                    break;
                }
            }
            EXPECT_TRUE(foundEdge);
        }

        // Far point misses
        EXPECT_FALSE(wire_geom::hitTestWirePathPoint(path, {200.0f, -200.0f}, 6.0f).hit);

        // Rect intersecting middle horizontal run hits when allowIntersect=true, misses when false
        const Rect midRect{180.0f, 100.0f, 220.0f, 145.0f};
        EXPECT_TRUE(wire_geom::hitTestWirePathRect(path, midRect, true));
        EXPECT_FALSE(wire_geom::hitTestWirePathRect(path, midRect, false));

        // Rect enclosing entire bounds hits even when allowIntersect=false
        const Rect enclosing{
            path.bounds.min.x - 5.0f, path.bounds.min.y - 5.0f,
            path.bounds.max.x + 5.0f, path.bounds.max.y + 5.0f
        };
        EXPECT_TRUE(wire_geom::hitTestWirePathRect(path, enclosing, false));

        // Disjoint rect misses
        const Rect disjoint{600.0f, 600.0f, 700.0f, 700.0f};
        EXPECT_FALSE(wire_geom::hitTestWirePathRect(path, disjoint, true));
    }
}

TEST(WireGeometryTest, FlowLabelAnchorZoomLodShortWireAndLabelWaypointAnchor) {
    // 1. Standard 200 px horizontal wire: zoom threshold at 0.45, pin-proximate anchor (~50 px from source pin)
    const WirePath wire200 = wire_geom::computeWirePath(
        {0.0f, 0.0f}, {200.0f, 0.0f}, {1.0f, 0.0f}, {-1.0f, 0.0f}, {}, LinkStyle::Bezier);

    const FlowLabelAnchor atMinZoom = wire_geom::computeFlowLabelAnchor(wire200, {}, 0, 0.45f);
    EXPECT_TRUE(atMinZoom.visible);
    EXPECT_NEAR(atMinZoom.position.x, wire_geom::kLabelPinBaseOffsetPx, 2.0f);
    EXPECT_NEAR(atMinZoom.position.y, 0.0f, 1.0f);

    const FlowLabelAnchor targetSide = wire_geom::computeFlowLabelAnchor(
        wire200, {}, wire_geom::kLabelTargetSideFlag, 1.0f);
    EXPECT_TRUE(targetSide.visible);
    EXPECT_NEAR(targetSide.position.x, 200.0f - wire_geom::kLabelPinBaseOffsetPx, 2.0f);

    const FlowLabelAnchor belowMinZoom = wire_geom::computeFlowLabelAnchor(wire200, {}, 0, 0.44f);
    EXPECT_FALSE(belowMinZoom.visible);

    // 2. Tight 40 px gap shows at 1.0x (40 >= 24 px) and hides at 0.5x (20 < 24 px), centered on short wires
    const WirePath wire40 = wire_geom::computeWirePath(
        {0.0f, 0.0f}, {40.0f, 0.0f}, {1.0f, 0.0f}, {-1.0f, 0.0f}, {}, LinkStyle::Straight);
    const FlowLabelAnchor anchor40 = wire_geom::computeFlowLabelAnchor(wire40, {}, 0, 1.0f);
    EXPECT_TRUE(anchor40.visible);
    EXPECT_NEAR(anchor40.position.x, 20.0f, 1.5f);
    EXPECT_FALSE(wire_geom::computeFlowLabelAnchor(wire40, {}, 0, 0.50f).visible);

    // Ultra-short 20 px wire hides even at 1.0x
    const WirePath wire20 = wire_geom::computeWirePath(
        {0.0f, 0.0f}, {20.0f, 0.0f}, {1.0f, 0.0f}, {-1.0f, 0.0f}, {}, LinkStyle::Straight);
    EXPECT_FALSE(wire_geom::computeFlowLabelAnchor(wire20, {}, 0, 1.0f).visible);

    // 3. Explicit labelWaypointIndex anchors directly on that waypoint without relocating;
    //    nullopt keeps the label floating and nudges clear of existing waypoint handles.
    const std::vector<Vec2> nearPinWp{{50.0f, 0.0f}};
    const WirePath floatingRouted = wire_geom::computeWirePath(
        {0.0f, 0.0f}, {200.0f, 0.0f}, {1.0f, 0.0f}, {-1.0f, 0.0f}, nearPinWp, LinkStyle::Straight);
    const FlowLabelAnchor floatingNudged = wire_geom::computeFlowLabelAnchor(
        floatingRouted, nearPinWp, 0, 1.0f,
        wire_geom::kDefaultMinLabelZoom, wire_geom::kDefaultMinLabelScreenLength, std::nullopt);
    EXPECT_TRUE(floatingNudged.visible);
    EXPECT_FALSE(floatingNudged.anchoredOnWaypoint);
    EXPECT_GE(vecLen(floatingNudged.position - nearPinWp[0]), wire_geom::kWaypointLabelClearance - 0.5f);

    const std::vector<Vec2> twoWps{{120.0f, 0.0f}, {240.0f, 0.0f}};
    const WirePath twoWpPath = wire_geom::computeWirePath(
        {0.0f, 0.0f}, {320.0f, 0.0f}, {1.0f, 0.0f}, {-1.0f, 0.0f}, twoWps, LinkStyle::Straight);
    const FlowLabelAnchor nearSrcFloat = wire_geom::computeFlowLabelAnchor(
        twoWpPath, twoWps, 0, 1.0f,
        wire_geom::kDefaultMinLabelZoom, wire_geom::kDefaultMinLabelScreenLength, std::nullopt);
    EXPECT_TRUE(nearSrcFloat.visible);
    EXPECT_FALSE(nearSrcFloat.anchoredOnWaypoint);
    EXPECT_EQ(nearSrcFloat.waypointSpan, 0u); // Near source pin, before wp0

    const std::vector<Vec2> threeWps{{80.0f, 60.0f}, {160.0f, 120.0f}, {240.0f, 60.0f}};
    const WirePath routed3 = wire_geom::computeWirePath(
        {0.0f, 0.0f}, {320.0f, 0.0f}, {1.0f, 0.0f}, {-1.0f, 0.0f}, threeWps, LinkStyle::RightAngle);
    for (size_t idx = 0; idx < threeWps.size(); ++idx) {
        const FlowLabelAnchor anchored = wire_geom::computeFlowLabelAnchor(
            routed3, threeWps, 0, 1.0f,
            wire_geom::kDefaultMinLabelZoom, wire_geom::kDefaultMinLabelScreenLength, idx);
        EXPECT_TRUE(anchored.visible);
        EXPECT_TRUE(anchored.anchoredOnWaypoint);
        EXPECT_EQ(anchored.position, threeWps[idx]);
    }

    // 4. RightAngle (0 waypoints) keeps flow label close to source node rather than far down the vertical spine
    const WirePath tallOrtho = wire_geom::computeWirePath(
        {0.0f, 0.0f}, {200.0f, 400.0f}, {1.0f, 0.0f}, {-1.0f, 0.0f}, {}, LinkStyle::RightAngle);
    const FlowLabelAnchor orthoAnchor = wire_geom::computeFlowLabelAnchor(tallOrtho, {}, 0, 1.0f);
    EXPECT_TRUE(orthoAnchor.visible);
    EXPECT_NEAR(orthoAnchor.position.x, wire_geom::kLabelPinBaseOffsetPx, 2.0f);
    EXPECT_NEAR(orthoAnchor.position.y, 0.0f, 2.0f);

    // 5. Long feedback-loop Bezier with 2 corner waypoints stays tight (no >100px vertical ballooning)
    const std::vector<Vec2> loopWps{{1020.0f, -100.0f}, {-20.0f, -100.0f}};
    const WirePath loopBezier = wire_geom::computeWirePath(
        {980.0f, 200.0f}, {20.0f, 200.0f}, {1.0f, 0.0f}, {-1.0f, 0.0f}, loopWps, LinkStyle::Bezier, 100.0f);
    EXPECT_GT(loopBezier.bounds.min.y, -155.0f);
    EXPECT_LT(loopBezier.bounds.max.x, 1075.0f);
    EXPECT_GT(loopBezier.bounds.min.x, -75.0f);

    // 6. Wide flow label near a waypoint or steep exit never overlaps endpoint node bounds
    const Rect srcNodeBox{-180.0f, -60.0f, 0.0f, 40.0f};
    const Rect dstNodeBox{320.0f, 80.0f, 500.0f, 180.0f};
    const std::vector<Vec2> nearExitWp{{55.0f, 18.0f}};
    const WirePath wpNearExit = wire_geom::computeWirePath(
        {0.0f, 0.0f}, {320.0f, 120.0f}, {1.0f, 0.0f}, {-1.0f, 0.0f}, nearExitWp, LinkStyle::Bezier);
    const Vec2 wideHalf{38.0f, 8.0f};
    const FlowLabelAnchor clearAnchor = wire_geom::computeFlowLabelAnchor(
        wpNearExit, nearExitWp, 0, 1.0f,
        wire_geom::kDefaultMinLabelZoom, wire_geom::kDefaultMinLabelScreenLength,
        std::nullopt, wideHalf, &srcNodeBox, &dstNodeBox);
    EXPECT_TRUE(clearAnchor.visible);
    const Rect pillRect{
        clearAnchor.position.x - wideHalf.x, clearAnchor.position.y - wideHalf.y,
        clearAnchor.position.x + wideHalf.x, clearAnchor.position.y + wideHalf.y
    };
    EXPECT_FALSE(wire_geom::rectsOverlap(pillRect, srcNodeBox));
    EXPECT_FALSE(wire_geom::rectsOverlap(pillRect, dstNodeBox));
    EXPECT_GE(vecLen(clearAnchor.position - nearExitWp[0]), wire_geom::kWaypointLabelClearance - 0.5f);
}

TEST(WireGeometryTest, LinkStaggerFanOutParallelAndCombined) {
    // 1. Fan-out splitter (1 output port -> 4 dedicated 1:1 consumer inputs):
    //    each branch anchors cleanly near its own target (input) pin!
    std::vector<LinkTopologyEntry> fanout{
        {10, 100, 201, 1, 2, 0.0f, 300.0f, 0, 0},
        {11, 100, 202, 1, 3, 0.0f, 100.0f, 0, 0},
        {12, 100, 203, 1, 4, 0.0f, 200.0f, 0, 0},
        {13, 100, 204, 1, 5, 0.0f, 400.0f, 0, 0},
    };
    const auto fanoutIdx = wire_geom::computeLinkStaggerIndices(fanout);
    ASSERT_EQ(fanoutIdx.size(), 4u);
    const WirePath sampleWire = wire_geom::computeWirePath(
        {0.0f, 0.0f}, {300.0f, 0.0f}, {1.0f, 0.0f}, {-1.0f, 0.0f}, {}, LinkStyle::Bezier);
    for (size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(fanoutIdx[i], wire_geom::kLabelTargetSideFlag);
        const FlowLabelAnchor a = wire_geom::computeFlowLabelAnchor(sampleWire, {}, fanoutIdx[i], 1.0f);
        EXPECT_NEAR(a.position.x, 300.0f - wire_geom::kLabelPinBaseOffsetPx, 2.0f);
    }

    // 2. Parallel multi-wires between same node pair (Node 1 -> Node 2 on 3 distinct ports)
    //    plus an isolated link (Node 3 -> Node 4): parallel labels alternate source/target sides
    std::vector<LinkTopologyEntry> parallel{
        {20, 101, 201, 1, 2, 0.0f, 0.0f, 0, 0},
        {21, 102, 202, 1, 2, 0.0f, 0.0f, 1, 1},
        {22, 103, 203, 1, 2, 0.0f, 0.0f, 2, 2},
        {23, 301, 401, 3, 4, 0.0f, 0.0f, 0, 0},
    };
    const auto parIdx = wire_geom::computeLinkStaggerIndices(parallel);
    ASSERT_EQ(parIdx.size(), 4u);
    std::set<size_t> parSlots{parIdx[0], parIdx[1], parIdx[2]};
    EXPECT_EQ(parSlots.size(), 3u);
    EXPECT_EQ(parIdx[3], 0u); // Isolated wire anchors near source pin

    // Distinct parallel anchors along X
    const float x0 = wire_geom::computeFlowLabelAnchor(sampleWire, {}, parIdx[0], 1.0f).position.x;
    const float x1 = wire_geom::computeFlowLabelAnchor(sampleWire, {}, parIdx[1], 1.0f).position.x;
    const float x2 = wire_geom::computeFlowLabelAnchor(sampleWire, {}, parIdx[2], 1.0f).position.x;
    EXPECT_GT(std::abs(x0 - x1), 30.0f);
    EXPECT_GT(std::abs(x0 - x2), 30.0f);
    EXPECT_GT(std::abs(x1 - x2), 30.0f);

    // 3. Combined: Node 1 port 101 fans out to Node 2 AND Node 3, while Node 1 port 102 also connects to Node 2
    std::vector<LinkTopologyEntry> combined{
        {30, 101, 201, 1, 2, 0.0f, 0.0f, 0, 0},   // in BOTH fanout(101) and parallel(1,2) -> src 0
        {31, 101, 301, 1, 3, 0.0f, 100.0f, 0, 0}, // in fanout(101) only -> target side of Node 3
        {32, 102, 202, 1, 2, 0.0f, 0.0f, 1, 1},   // in parallel(1,2) only -> target 0 of Node 2
    };
    const auto combIdx = wire_geom::computeLinkStaggerIndices(combined);
    ASSERT_EQ(combIdx.size(), 3u);
    EXPECT_NE(combIdx[0], combIdx[1]); // No collision inside fanout(101)
    EXPECT_NE(combIdx[0], combIdx[2]); // No collision inside parallel(1,2)
}

// =============================================================================
// 2. Waypoint Serialization & ProjectIO Round-Trip
// =============================================================================

TEST(WaypointsGraphTest, SerializationRoundTripAndMalformedHandling) {
    const auto pkg = makeSimpleTestPackage();
    FactoryGraph graph(pkg);

    const uint64_t n1 = graph.addNode("Miner", "mine_iron");
    const uint64_t n2 = graph.addNode("Smelter", "smelt_iron");
    const uint64_t n3 = graph.addNode("Press", "press_plate");
    graph.setNodePosition(n1, {0.0f, 0.0f});
    graph.setNodePosition(n2, {300.0f, 0.0f});
    graph.setNodePosition(n3, {600.0f, 0.0f});

    const uint64_t c1 = graph.addConnection(graph.getNode(n1)->output_ports[0], graph.getNode(n2)->input_ports[0]);
    const uint64_t c2 = graph.addConnection(graph.getNode(n2)->output_ports[0], graph.getNode(n3)->input_ports[0]);
    ASSERT_NE(c1, static_cast<uint64_t>(-1));
    ASSERT_NE(c2, static_cast<uint64_t>(-1));

    ASSERT_TRUE(graph.setConnectionWaypoints(c1, {{120.5f, 80.25f}, {210.0f, -40.5f}}));
    ASSERT_TRUE(graph.setConnectionLabelWaypoint(c1, 1u));
    // Leave c2 without waypoints

    // Check serialized JSON omits "waypoints"/"label_waypoint" when empty and writes both when present
    const nlohmann::json j = graph.serialize();
    ASSERT_TRUE(j.contains("connections"));
    ASSERT_EQ(j["connections"].size(), 2u);
    bool sawC1 = false, sawC2 = false;
    for (const auto& cj : j["connections"]) {
        if (cj["id"].get<uint64_t>() == c1) {
            sawC1 = true;
            ASSERT_TRUE(cj.contains("waypoints"));
            ASSERT_EQ(cj["waypoints"].size(), 2u);
            EXPECT_FLOAT_EQ(cj["waypoints"][0][0].get<float>(), 120.5f);
            EXPECT_FLOAT_EQ(cj["waypoints"][0][1].get<float>(), 80.25f);
            EXPECT_FLOAT_EQ(cj["waypoints"][1][0].get<float>(), 210.0f);
            EXPECT_FLOAT_EQ(cj["waypoints"][1][1].get<float>(), -40.5f);
            ASSERT_TRUE(cj.contains("label_waypoint"));
            EXPECT_EQ(cj["label_waypoint"].get<size_t>(), 1u);
        } else if (cj["id"].get<uint64_t>() == c2) {
            sawC2 = true;
            EXPECT_FALSE(cj.contains("waypoints"));
            EXPECT_FALSE(cj.contains("label_waypoint"));
        }
    }
    EXPECT_TRUE(sawC1 && sawC2);

    // Full .fpp v2 file round-trip
    const std::filesystem::path tmpFile =
        std::filesystem::temp_directory_path() / "fp_test_waypoints_roundtrip.fpp";
    ASSERT_TRUE(ProjectIO::saveProject(tmpFile, graph, nullptr));

    FactoryGraph loaded(pkg);
    ASSERT_TRUE(ProjectIO::loadProject(tmpFile, loaded, nullptr));
    std::error_code ec;
    std::filesystem::remove(tmpFile, ec);

    const Connection* lc1 = loaded.getConnection(c1);
    const Connection* lc2 = loaded.getConnection(c2);
    ASSERT_NE(lc1, nullptr);
    ASSERT_NE(lc2, nullptr);
    ASSERT_EQ(lc1->waypoints.size(), 2u);
    EXPECT_EQ(lc1->waypoints[0], (Vec2{120.5f, 80.25f}));
    EXPECT_EQ(lc1->waypoints[1], (Vec2{210.0f, -40.5f}));
    ASSERT_TRUE(lc1->label_waypoint_index.has_value());
    EXPECT_EQ(*lc1->label_waypoint_index, 1u);
    EXPECT_TRUE(lc2->waypoints.empty());
    EXPECT_FALSE(lc2->label_waypoint_index.has_value());

    // Malformed waypoint entries and out-of-range label_waypoint are handled safely
    nlohmann::json corrupted = j;
    for (auto& cj : corrupted["connections"]) {
        if (cj["id"].get<uint64_t>() == c1) {
            cj["waypoints"].push_back("bad");
            cj["waypoints"].push_back(nlohmann::json::array({42.0}));
            cj["label_waypoint"] = 99;
        }
    }
    FactoryGraph loadedCorrupt(pkg);
    ASSERT_TRUE(loadedCorrupt.deserialize(corrupted, pkg));
    ASSERT_NE(loadedCorrupt.getConnection(c1), nullptr);
    EXPECT_EQ(loadedCorrupt.getConnection(c1)->waypoints.size(), 2u);
    EXPECT_FALSE(loadedCorrupt.getConnection(c1)->label_waypoint_index.has_value());
}

// =============================================================================
// 3. Waypoint Undo/Redo, Paste Translation & Multi-Node Co-Translation
// =============================================================================

TEST(WaypointsUndoRedoTest, AddMoveRemoveClearAndLinkDeletionPreservesWaypoints) {
    const auto pkg = makeSimpleTestPackage();
    FactoryGraph graph(pkg);
    UndoRedoManager undo(50);

    const uint64_t n1 = graph.addNode("Miner", "mine_iron");
    const uint64_t n2 = graph.addNode("Smelter", "smelt_iron");
    const uint64_t fp = graph.getNode(n1)->output_ports[0];
    const uint64_t tp = graph.getNode(n2)->input_ports[0];
    const uint64_t cid = graph.addConnection(fp, tp);

    // Add 2 waypoints (second inserted at index 0)
    undo.executeCommand(std::make_unique<AddWaypointCommand>(cid, 0, Vec2{200.0f, 50.0f}), graph);
    undo.executeCommand(std::make_unique<AddWaypointCommand>(cid, 0, Vec2{100.0f, 30.0f}), graph);
    ASSERT_EQ(graph.getConnection(cid)->waypoints.size(), 2u);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[0], (Vec2{100.0f, 30.0f}));
    EXPECT_EQ(graph.getConnection(cid)->waypoints[1], (Vec2{200.0f, 50.0f}));

    // Move waypoint 1
    undo.executeCommand(
        std::make_unique<MoveWaypointCommand>(cid, 1, Vec2{200.0f, 50.0f}, Vec2{240.0f, 90.0f}), graph);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[1], (Vec2{240.0f, 90.0f}));

    // Undo move -> reverts
    undo.undo(graph);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[1], (Vec2{200.0f, 50.0f}));

    // Redo move -> reapplies
    undo.redo(graph);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[1], (Vec2{240.0f, 90.0f}));

    // Remove waypoint 0
    undo.executeCommand(std::make_unique<RemoveWaypointCommand>(cid, 0, Vec2{100.0f, 30.0f}), graph);
    ASSERT_EQ(graph.getConnection(cid)->waypoints.size(), 1u);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[0], (Vec2{240.0f, 90.0f}));

    // Undo remove -> restores at index 0
    undo.undo(graph);
    ASSERT_EQ(graph.getConnection(cid)->waypoints.size(), 2u);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[0], (Vec2{100.0f, 30.0f}));
    EXPECT_EQ(graph.getConnection(cid)->waypoints[1], (Vec2{240.0f, 90.0f}));

    // Clear all waypoints -> undo restores all
    const std::vector<Vec2> beforeClear = graph.getConnection(cid)->waypoints;
    undo.executeCommand(std::make_unique<ClearWaypointsCommand>(cid, beforeClear), graph);
    EXPECT_TRUE(graph.getConnection(cid)->waypoints.empty());
    undo.undo(graph);
    EXPECT_EQ(graph.getConnection(cid)->waypoints, beforeClear);

    // Deleting the connection and undoing preserves all waypoints
    undo.executeCommand(std::make_unique<RemoveConnectionCommand>(fp, tp), graph);
    EXPECT_EQ(graph.getConnection(cid), nullptr);
    undo.undo(graph);
    ASSERT_NE(graph.getConnection(cid), nullptr);
    EXPECT_EQ(graph.getConnection(cid)->waypoints, beforeClear);
}

TEST(WaypointsUndoRedoTest, LabelWaypointStaysPinnedAcrossLeftRightInsertionsAndRemovals) {
    const auto pkg = makeSimpleTestPackage();
    FactoryGraph graph(pkg);
    UndoRedoManager undo(50);

    const uint64_t n1 = graph.addNode("Miner", "mine_iron");
    const uint64_t n2 = graph.addNode("Smelter", "smelt_iron");
    const uint64_t cid = graph.addConnection(graph.getNode(n1)->output_ports[0], graph.getNode(n2)->input_ports[0]);
    ASSERT_NE(cid, static_cast<uint64_t>(-1));

    const Vec2 labelPos{200.0f, 100.0f};
    const Vec2 left1{150.0f, 90.0f};
    const Vec2 left2{100.0f, 80.0f};
    const Vec2 left3{50.0f, 70.0f};
    const Vec2 right1{260.0f, 90.0f};

    // 1. Drag floating label -> inserts waypoint 0 as the label waypoint
    undo.executeCommand(std::make_unique<AddWaypointCommand>(cid, 0, labelPos, /*asLabelWaypoint=*/true), graph);
    ASSERT_TRUE(graph.getConnection(cid)->label_waypoint_index.has_value());
    EXPECT_EQ(*graph.getConnection(cid)->label_waypoint_index, 0u);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[0], labelPos);

    // 2. Insert 3 waypoints on the left of the label: label must stay pinned to labelPos every time
    undo.executeCommand(std::make_unique<AddWaypointCommand>(cid, 0, left1, false), graph);
    ASSERT_TRUE(graph.getConnection(cid)->label_waypoint_index.has_value());
    EXPECT_EQ(*graph.getConnection(cid)->label_waypoint_index, 1u);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[*graph.getConnection(cid)->label_waypoint_index], labelPos);

    undo.executeCommand(std::make_unique<AddWaypointCommand>(cid, 0, left2, false), graph);
    ASSERT_TRUE(graph.getConnection(cid)->label_waypoint_index.has_value());
    EXPECT_EQ(*graph.getConnection(cid)->label_waypoint_index, 2u);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[*graph.getConnection(cid)->label_waypoint_index], labelPos);

    undo.executeCommand(std::make_unique<AddWaypointCommand>(cid, 0, left3, false), graph);
    ASSERT_TRUE(graph.getConnection(cid)->label_waypoint_index.has_value());
    EXPECT_EQ(*graph.getConnection(cid)->label_waypoint_index, 3u);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[*graph.getConnection(cid)->label_waypoint_index], labelPos);

    // 3. Insert waypoint on the right of the label: label stays pinned at index 3
    undo.executeCommand(std::make_unique<AddWaypointCommand>(cid, 4, right1, false), graph);
    ASSERT_TRUE(graph.getConnection(cid)->label_waypoint_index.has_value());
    EXPECT_EQ(*graph.getConnection(cid)->label_waypoint_index, 3u);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[3], labelPos);

    // 4. Undo right + left3 -> index returns cleanly to 2; redo brings it back to 3
    undo.undo(graph);
    EXPECT_EQ(*graph.getConnection(cid)->label_waypoint_index, 3u);
    undo.undo(graph);
    EXPECT_EQ(*graph.getConnection(cid)->label_waypoint_index, 2u);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[2], labelPos);
    undo.redo(graph);
    undo.redo(graph);
    EXPECT_EQ(*graph.getConnection(cid)->label_waypoint_index, 3u);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[3], labelPos);

    // 5. Remove a waypoint on the left (index 1) -> label shifts down to index 2 and stays on labelPos
    undo.executeCommand(std::make_unique<RemoveWaypointCommand>(cid, 1, left2), graph);
    ASSERT_TRUE(graph.getConnection(cid)->label_waypoint_index.has_value());
    EXPECT_EQ(*graph.getConnection(cid)->label_waypoint_index, 2u);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[2], labelPos);
    undo.undo(graph);
    EXPECT_EQ(*graph.getConnection(cid)->label_waypoint_index, 3u);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[3], labelPos);

    // 6. Remove the label waypoint itself -> label becomes unpinned (floating); undo restores pin
    undo.executeCommand(std::make_unique<RemoveWaypointCommand>(cid, 3, labelPos), graph);
    EXPECT_FALSE(graph.getConnection(cid)->label_waypoint_index.has_value());
    EXPECT_EQ(graph.getConnection(cid)->waypoints.size(), 4u);
    undo.undo(graph);
    ASSERT_TRUE(graph.getConnection(cid)->label_waypoint_index.has_value());
    EXPECT_EQ(*graph.getConnection(cid)->label_waypoint_index, 3u);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[3], labelPos);

    // 7. Clear all waypoints -> undo restores both waypoints and label_waypoint_index
    const auto savedWps = graph.getConnection(cid)->waypoints;
    undo.executeCommand(std::make_unique<ClearWaypointsCommand>(cid, savedWps), graph);
    EXPECT_TRUE(graph.getConnection(cid)->waypoints.empty());
    EXPECT_FALSE(graph.getConnection(cid)->label_waypoint_index.has_value());
    undo.undo(graph);
    EXPECT_EQ(graph.getConnection(cid)->waypoints, savedWps);
    ASSERT_TRUE(graph.getConnection(cid)->label_waypoint_index.has_value());
    EXPECT_EQ(*graph.getConnection(cid)->label_waypoint_index, 3u);

    // 8. Adding regular waypoints from scratch never hijacks the floating label;
    //    dragging the floating label later pins it at its exact topological span.
    ASSERT_TRUE(graph.clearConnectionWaypoints(cid));
    undo.executeCommand(std::make_unique<AddWaypointCommand>(cid, 0, left1, false), graph);
    EXPECT_FALSE(graph.getConnection(cid)->label_waypoint_index.has_value());
    undo.executeCommand(std::make_unique<AddWaypointCommand>(cid, 1, right1, false), graph);
    EXPECT_FALSE(graph.getConnection(cid)->label_waypoint_index.has_value());
    undo.executeCommand(std::make_unique<AddWaypointCommand>(cid, 1, labelPos, /*asLabelWaypoint=*/true), graph);
    ASSERT_TRUE(graph.getConnection(cid)->label_waypoint_index.has_value());
    EXPECT_EQ(*graph.getConnection(cid)->label_waypoint_index, 1u);
    EXPECT_EQ(graph.getConnection(cid)->waypoints[1], labelPos);
    undo.undo(graph);
    EXPECT_FALSE(graph.getConnection(cid)->label_waypoint_index.has_value());
    EXPECT_EQ(graph.getConnection(cid)->waypoints.size(), 2u);
}

TEST(WaypointsUndoRedoTest, PasteTranslatesInternalWaypointsOnly) {
    const auto pkg = makeSimpleTestPackage();
    FactoryGraph graph(pkg);
    UndoRedoManager undo(50);

    const uint64_t n1 = graph.addNode("Miner", "mine_iron");
    const uint64_t n2 = graph.addNode("Smelter", "smelt_iron");
    const uint64_t n3 = graph.addNode("Press", "press_plate");
    graph.setNodePosition(n1, {0.0f, 0.0f});
    graph.setNodePosition(n2, {200.0f, 0.0f});
    graph.setNodePosition(n3, {400.0f, 0.0f});

    const uint64_t cExt = graph.addConnection(graph.getNode(n1)->output_ports[0], graph.getNode(n2)->input_ports[0]);
    const uint64_t cInt = graph.addConnection(graph.getNode(n2)->output_ports[0], graph.getNode(n3)->input_ports[0]);
    ASSERT_TRUE(graph.setConnectionWaypoints(cExt, {{100.0f, 40.0f}}));
    ASSERT_TRUE(graph.setConnectionWaypoints(cInt, {{300.0f, 80.0f}, {350.0f, -20.0f}}));
    ASSERT_TRUE(graph.setConnectionLabelWaypoint(cInt, 1u));

    // Build CopyBuffer containing {n2, n3} (so cInt is internal and cExt is external)
    CopyBuffer buf;
    buf.gameId = pkg.game.id;
    buf.gameName = pkg.game.name;
    for (uint64_t nid : {n2, n3}) {
        const Node* n = graph.getNode(nid);
        buf.nodes[nid] = *n;
        for (uint64_t pid : n->input_ports) {
            buf.ports[pid] = *graph.getPort(pid);
            for (Connection* c : graph.getConnectionsForPort(pid)) buf.connections.insert(*c);
        }
        for (uint64_t pid : n->output_ports) {
            buf.ports[pid] = *graph.getPort(pid);
            for (Connection* c : graph.getConnectionsForPort(pid)) buf.connections.insert(*c);
        }
    }

    // Center of {n2(200,0), n3(400,0)} is (300, 0). Paste at anchor (300, 200) -> offset = (0, +200)
    auto pasteCmd = std::make_unique<PasteCommand>(buf, /*map_external_connections=*/true, Vec2{300.0f, 200.0f});
    const PasteCommand* rawPaste = pasteCmd.get();
    undo.executeCommand(std::move(pasteCmd), graph);

    ASSERT_EQ(rawPaste->getPastedNodes().size(), 2u);
    const uint64_t origN1Out = graph.getNode(n1)->output_ports[0];

    bool foundInternalPasted = false;
    bool foundExternalPasted = false;
    for (const auto& c : graph.getConnections()) {
        if (c.id == cExt || c.id == cInt) continue;
        if (c.from_port == origN1Out) {
            foundExternalPasted = true;
            EXPECT_TRUE(c.waypoints.empty());
        } else {
            foundInternalPasted = true;
            ASSERT_EQ(c.waypoints.size(), 2u);
            EXPECT_EQ(c.waypoints[0], (Vec2{300.0f, 280.0f}));
            EXPECT_EQ(c.waypoints[1], (Vec2{350.0f, 180.0f}));
            ASSERT_TRUE(c.label_waypoint_index.has_value());
            EXPECT_EQ(*c.label_waypoint_index, 1u);
        }
    }
    EXPECT_TRUE(foundInternalPasted);
    EXPECT_TRUE(foundExternalPasted);

    // Undo and Redo preserve translated internal waypoints
    undo.undo(graph);
    EXPECT_EQ(graph.getNodes().size(), 3u);
    EXPECT_EQ(graph.getConnections().size(), 2u);

    undo.redo(graph);
    EXPECT_EQ(graph.getNodes().size(), 5u);
    bool foundAfterRedo = false;
    for (const auto& c : graph.getConnections()) {
        if (c.id != cExt && c.id != cInt && c.from_port != origN1Out) {
            foundAfterRedo = true;
            ASSERT_EQ(c.waypoints.size(), 2u);
            EXPECT_EQ(c.waypoints[0], (Vec2{300.0f, 280.0f}));
            EXPECT_EQ(c.waypoints[1], (Vec2{350.0f, 180.0f}));
            ASSERT_TRUE(c.label_waypoint_index.has_value());
            EXPECT_EQ(*c.label_waypoint_index, 1u);
        }
    }
    EXPECT_TRUE(foundAfterRedo);
}

TEST(WaypointsUndoRedoTest, CoTranslationWhenDraggingBothEndpointsOnly) {
    const auto pkg = makeSimpleTestPackage();
    FactoryGraph graph(pkg);
    UndoRedoManager undo(50);

    const uint64_t n1 = graph.addNode("Miner", "mine_iron");
    const uint64_t n2 = graph.addNode("Smelter", "smelt_iron");
    const uint64_t n3 = graph.addNode("Press", "press_plate");
    graph.setNodePosition(n1, {0.0f, 0.0f});
    graph.setNodePosition(n2, {200.0f, 0.0f});
    graph.setNodePosition(n3, {400.0f, 0.0f});

    const uint64_t c12 = graph.addConnection(graph.getNode(n1)->output_ports[0], graph.getNode(n2)->input_ports[0]);
    const uint64_t c23 = graph.addConnection(graph.getNode(n2)->output_ports[0], graph.getNode(n3)->input_ports[0]);
    const std::vector<Vec2> origC12Wps{{80.0f, 60.0f}, {140.0f, -30.0f}};
    const std::vector<Vec2> origC23Wps{{300.0f, 90.0f}};
    ASSERT_TRUE(graph.setConnectionWaypoints(c12, origC12Wps));
    ASSERT_TRUE(graph.setConnectionWaypoints(c23, origC23Wps));

    const Vec2 delta{40.0f, -25.0f};
    std::vector<NodeMoveSpec> moves{
        {n1, {0.0f, 0.0f}, {40.0f, -25.0f}},
        {n2, {200.0f, 0.0f}, {240.0f, -25.0f}},
    };

    // Simulate live drag having already updated graph positions & c12 waypoints before commit
    graph.setNodePosition(n1, moves[0].newPosition);
    graph.setNodePosition(n2, moves[1].newPosition);
    graph.setConnectionWaypoints(c12, {origC12Wps[0] + delta, origC12Wps[1] + delta});
    std::unordered_map<uint64_t, std::vector<Vec2>> initialOverride{{c12, origC12Wps}};

    auto cmd = buildMoveNodesWithWaypointsCommand(graph, moves, &initialOverride);
    ASSERT_NE(cmd, nullptr);
    undo.executeCommand(std::move(cmd), graph);

    EXPECT_EQ(graph.getNodePosition(n1), (Vec2{40.0f, -25.0f}));
    EXPECT_EQ(graph.getNodePosition(n2), (Vec2{240.0f, -25.0f}));
    EXPECT_EQ(graph.getNodePosition(n3), (Vec2{400.0f, 0.0f}));
    ASSERT_EQ(graph.getConnection(c12)->waypoints.size(), 2u);
    EXPECT_EQ(graph.getConnection(c12)->waypoints[0], (Vec2{120.0f, 35.0f}));
    EXPECT_EQ(graph.getConnection(c12)->waypoints[1], (Vec2{180.0f, -55.0f}));
    // c23 only had ONE endpoint moved -> waypoints untouched
    EXPECT_EQ(graph.getConnection(c23)->waypoints, origC23Wps);

    // Undo restores both nodes and co-translated waypoints cleanly
    undo.undo(graph);
    EXPECT_EQ(graph.getNodePosition(n1), (Vec2{0.0f, 0.0f}));
    EXPECT_EQ(graph.getNodePosition(n2), (Vec2{200.0f, 0.0f}));
    EXPECT_EQ(graph.getConnection(c12)->waypoints, origC12Wps);
    EXPECT_EQ(graph.getConnection(c23)->waypoints, origC23Wps);

    // Redo reapplies both nodes and co-translated waypoints
    undo.redo(graph);
    EXPECT_EQ(graph.getNodePosition(n1), (Vec2{40.0f, -25.0f}));
    EXPECT_EQ(graph.getNodePosition(n2), (Vec2{240.0f, -25.0f}));
    EXPECT_EQ(graph.getConnection(c12)->waypoints[0], (Vec2{120.0f, 35.0f}));
    EXPECT_EQ(graph.getConnection(c12)->waypoints[1], (Vec2{180.0f, -55.0f}));
    EXPECT_EQ(graph.getConnection(c23)->waypoints, origC23Wps);
}

// =============================================================================
// 4. LinkStyle Settings Conversion & Persistence
// =============================================================================

TEST(LinkStyleSettingsTest, StringConversionAndSettingsManagerRoundTrip) {
    EXPECT_STREQ(linkStyleToString(LinkStyle::Bezier), "bezier");
    EXPECT_STREQ(linkStyleToString(LinkStyle::Straight), "straight");
    EXPECT_STREQ(linkStyleToString(LinkStyle::RightAngle), "right_angle");
    EXPECT_STREQ(linkStyleShortLabel(LinkStyle::RightAngle), "Ortho");

    EXPECT_EQ(linkStyleFromString("bezier"), LinkStyle::Bezier);
    EXPECT_EQ(linkStyleFromString("straight"), LinkStyle::Straight);
    EXPECT_EQ(linkStyleFromString("right_angle"), LinkStyle::RightAngle);
    EXPECT_EQ(linkStyleFromString("Ortho"), LinkStyle::RightAngle);
    EXPECT_EQ(linkStyleFromString("unknown"), LinkStyle::Bezier);

    const AppSettings original = SettingsManager::instance().getSettings();
    for (LinkStyle style : {LinkStyle::Straight, LinkStyle::RightAngle, LinkStyle::Bezier}) {
        AppSettings updated = original;
        updated.linkStyle = style;
        SettingsManager::instance().setSettings(updated);
        SettingsManager::instance().save();

        AppSettings reset = original;
        reset.linkStyle = (style == LinkStyle::Bezier) ? LinkStyle::Straight : LinkStyle::Bezier;
        SettingsManager::instance().setSettings(reset);
        SettingsManager::instance().load();

        EXPECT_EQ(SettingsManager::instance().getSettings().linkStyle, style);
    }

    SettingsManager::instance().setSettings(original);
    SettingsManager::instance().save();
}
