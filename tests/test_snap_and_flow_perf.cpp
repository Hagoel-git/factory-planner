#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <vector>

#include "app/Application.h"
#include "core/graph/GridSnap.h"
#include "core/graph/WireGeometry.h"
#include "services/SettingsManager.h"

// =============================================================================
// 1. Grid Snapping Math & Clamping (REV-7, REM-8)
// =============================================================================

TEST(GridSnapTest, ScalarAndPointSnappingRoundingAndClamping) {
    // Grid snap size clamping [4, 128] and non-finite fallback
    EXPECT_FLOAT_EQ(grid_snap::clampGridSnapSize(16.0f), 16.0f);
    EXPECT_FLOAT_EQ(grid_snap::clampGridSnapSize(4.0f), 4.0f);
    EXPECT_FLOAT_EQ(grid_snap::clampGridSnapSize(128.0f), 128.0f);
    EXPECT_FLOAT_EQ(grid_snap::clampGridSnapSize(1.0f), 4.0f);
    EXPECT_FLOAT_EQ(grid_snap::clampGridSnapSize(-50.0f), 4.0f);
    EXPECT_FLOAT_EQ(grid_snap::clampGridSnapSize(512.0f), 128.0f);
    EXPECT_FLOAT_EQ(grid_snap::clampGridSnapSize(std::numeric_limits<float>::quiet_NaN()), 16.0f);
    EXPECT_FLOAT_EQ(grid_snap::clampGridSnapSize(std::numeric_limits<float>::infinity()), 16.0f);

    // Visual grid step aligns with snap points while avoiding ultra-dense lines
    EXPECT_FLOAT_EQ(grid_snap::computeVisualGridStep(4.0f), 32.0f);
    EXPECT_FLOAT_EQ(grid_snap::computeVisualGridStep(8.0f), 32.0f);
    EXPECT_FLOAT_EQ(grid_snap::computeVisualGridStep(16.0f), 32.0f);
    EXPECT_FLOAT_EQ(grid_snap::computeVisualGridStep(24.0f), 24.0f);
    EXPECT_FLOAT_EQ(grid_snap::computeVisualGridStep(32.0f), 32.0f);
    EXPECT_FLOAT_EQ(grid_snap::computeVisualGridStep(64.0f), 64.0f);
    EXPECT_FLOAT_EQ(grid_snap::computeVisualGridStep(128.0f), 128.0f);

    // Symmetric nearest-grid rounding across positive and negative coordinates (no fmod dead zone)
    EXPECT_FLOAT_EQ(grid_snap::snapScalarToGrid(0.0f, 16.0f), 0.0f);
    EXPECT_FLOAT_EQ(grid_snap::snapScalarToGrid(7.9f, 16.0f), 0.0f);
    EXPECT_FLOAT_EQ(grid_snap::snapScalarToGrid(8.1f, 16.0f), 16.0f);
    EXPECT_FLOAT_EQ(grid_snap::snapScalarToGrid(15.9f, 16.0f), 16.0f);
    EXPECT_FLOAT_EQ(grid_snap::snapScalarToGrid(25.0f, 16.0f), 32.0f);
    EXPECT_FLOAT_EQ(grid_snap::snapScalarToGrid(-1.0f, 16.0f), 0.0f);
    EXPECT_FALSE(std::signbit(grid_snap::snapScalarToGrid(-1.0f, 16.0f)));
    EXPECT_FLOAT_EQ(grid_snap::snapScalarToGrid(-9.0f, 16.0f), -16.0f);
    EXPECT_FLOAT_EQ(grid_snap::snapScalarToGrid(-31.0f, 16.0f), -32.0f);

    const Vec2 snapped = grid_snap::snapPointToGrid(Vec2{37.5f, -50.0f}, 32.0f);
    EXPECT_FLOAT_EQ(snapped.x, 32.0f);
    EXPECT_FLOAT_EQ(snapped.y, -64.0f);

    // Invalid grid sizes return input unchanged
    EXPECT_FLOAT_EQ(grid_snap::snapScalarToGrid(13.5f, 0.0f), 13.5f);
    EXPECT_FLOAT_EQ(grid_snap::snapScalarToGrid(13.5f, -16.0f), 13.5f);

    // Effective snap truth table
    EXPECT_FALSE(grid_snap::shouldSnapToGrid(false, SnapModifierMode::TapToggle, false));
    EXPECT_FALSE(grid_snap::shouldSnapToGrid(false, SnapModifierMode::TapToggle, true));
    EXPECT_TRUE(grid_snap::shouldSnapToGrid(true, SnapModifierMode::TapToggle, false));
    EXPECT_TRUE(grid_snap::shouldSnapToGrid(true, SnapModifierMode::TapToggle, true));

    EXPECT_FALSE(grid_snap::shouldSnapToGrid(false, SnapModifierMode::HoldInvert, false));
    EXPECT_TRUE(grid_snap::shouldSnapToGrid(false, SnapModifierMode::HoldInvert, true));
    EXPECT_TRUE(grid_snap::shouldSnapToGrid(true, SnapModifierMode::HoldInvert, false));
    EXPECT_FALSE(grid_snap::shouldSnapToGrid(true, SnapModifierMode::HoldInvert, true));
}

// =============================================================================
// 2. Pure Alt Modifier State Machine: TapToggle vs HoldInvert (REV-7, §7.4)
// =============================================================================

TEST(GridSnapTest, AltStateMachine_TapToggleCleanTapAndChordRejection) {
    grid_snap::SnapModifierState state;
    bool snap = false;

    auto step = [&](bool altDown, bool anyMouse = false, bool anyKey = false,
                    bool eligible = true, bool altPressed = false) {
        grid_snap::SnapModifierInput in;
        in.mode = SnapModifierMode::TapToggle;
        in.eligible = eligible;
        in.altDown = altDown;
        in.altPressedThisFrame = altPressed;
        in.anyMouseDown = anyMouse;
        in.anyOtherKeyDown = anyKey;
        const auto res = grid_snap::updateSnapModifierState(state, in, snap);
        if (res.toggledSnap) {
            snap = !snap;
        }
        return res;
    };

    // 1. Clean multi-frame Alt tap toggles snap OFF -> ON -> OFF
    EXPECT_FALSE(step(false).toggledSnap);
    EXPECT_FALSE(step(true, false, false, true, true).toggledSnap);
    EXPECT_FALSE(step(true).toggledSnap);
    auto r1 = step(false);
    EXPECT_TRUE(r1.toggledSnap);
    EXPECT_TRUE(r1.effectiveSnap);
    EXPECT_TRUE(snap);

    EXPECT_FALSE(step(true, false, false, true, true).toggledSnap);
    auto r2 = step(false);
    EXPECT_TRUE(r2.toggledSnap);
    EXPECT_FALSE(r2.effectiveSnap);
    EXPECT_FALSE(snap);

    // 2. Clean single-frame tap (altPressedThisFrame while !altDown) toggles cleanly
    auto rSingle = step(false, false, false, true, true);
    EXPECT_TRUE(rSingle.toggledSnap);
    EXPECT_TRUE(snap);

    // 3. Alt+Click (link delete) MUST NOT toggle snap
    EXPECT_FALSE(step(true, false, false, true, true).toggledSnap);
    EXPECT_FALSE(step(true, /*anyMouse=*/true).toggledSnap);
    EXPECT_FALSE(step(true, false).toggledSnap);
    EXPECT_FALSE(step(false).toggledSnap);
    EXPECT_TRUE(snap); // unchanged

    // 4. Alt+Drag (link marquee) MUST NOT toggle snap
    EXPECT_FALSE(step(true, false, false, true, true).toggledSnap);
    for (int i = 0; i < 6; ++i) {
        EXPECT_FALSE(step(true, /*anyMouse=*/true).toggledSnap);
    }
    EXPECT_FALSE(step(false, /*anyMouse=*/true).toggledSnap); // mouse released on same frame as Alt
    EXPECT_TRUE(snap);

    // 5. Mouse button already down when Alt pressed (tapping Alt mid-drag) MUST NOT toggle snap
    EXPECT_FALSE(step(false, /*anyMouse=*/true).toggledSnap);
    EXPECT_FALSE(step(true, /*anyMouse=*/true, false, true, true).toggledSnap);
    EXPECT_FALSE(step(false, /*anyMouse=*/false).toggledSnap);
    EXPECT_TRUE(snap);

    // 6. Chorded keyboard key (e.g., Alt+F, Ctrl+Alt) MUST NOT toggle snap
    EXPECT_FALSE(step(true, false, false, true, true).toggledSnap);
    EXPECT_FALSE(step(true, false, /*anyKey=*/true).toggledSnap);
    EXPECT_FALSE(step(false, false, false).toggledSnap);
    EXPECT_TRUE(snap);

    // 7. Focus loss / popup opening while Alt held (e.g. Alt+Tab) MUST NOT toggle snap
    EXPECT_FALSE(step(true, false, false, true, true).toggledSnap);
    EXPECT_FALSE(step(true, false, false, /*eligible=*/false).toggledSnap);
    EXPECT_FALSE(step(false, false, false, /*eligible=*/true).toggledSnap);
    EXPECT_TRUE(snap);

    // 8. Alt already held when returning focus to canvas MUST NOT toggle snap on release
    EXPECT_FALSE(step(true, false, false, /*eligible=*/false, true).toggledSnap);
    EXPECT_FALSE(step(true, false, false, /*eligible=*/true).toggledSnap);
    EXPECT_FALSE(step(false, false, false, /*eligible=*/true).toggledSnap);
    EXPECT_TRUE(snap);
}

TEST(GridSnapTest, AltStateMachine_HoldInvertNeverTogglesPersistentSetting) {
    grid_snap::SnapModifierState state;

    auto stepHold = [&](bool snapToGrid, bool altDown) {
        grid_snap::SnapModifierInput in;
        in.mode = SnapModifierMode::HoldInvert;
        in.eligible = true;
        in.altDown = altDown;
        return grid_snap::updateSnapModifierState(state, in, snapToGrid);
    };

    // Snap OFF + Alt held -> temporarily ON, never toggles persistent setting
    auto r0 = stepHold(false, false);
    EXPECT_FALSE(r0.toggledSnap);
    EXPECT_FALSE(r0.effectiveSnap);

    auto r1 = stepHold(false, true);
    EXPECT_FALSE(r1.toggledSnap);
    EXPECT_TRUE(r1.effectiveSnap);

    auto r2 = stepHold(false, false);
    EXPECT_FALSE(r2.toggledSnap);
    EXPECT_FALSE(r2.effectiveSnap);

    // Snap ON + Alt held -> temporarily OFF, never toggles persistent setting
    auto r3 = stepHold(true, false);
    EXPECT_FALSE(r3.toggledSnap);
    EXPECT_TRUE(r3.effectiveSnap);

    auto r4 = stepHold(true, true);
    EXPECT_FALSE(r4.toggledSnap);
    EXPECT_FALSE(r4.effectiveSnap);

    auto r5 = stepHold(true, false);
    EXPECT_FALSE(r5.toggledSnap);
    EXPECT_TRUE(r5.effectiveSnap);
}

TEST(GridSnapTest, SettingsManagerDefaultsClampingAndRoundTrip) {
    // Fresh AppSettings defaults (REV-7: snapping OFF by default, 16px, TapToggle)
    const AppSettings defaults;
    EXPECT_FALSE(defaults.snapToGrid);
    EXPECT_FLOAT_EQ(defaults.gridSnapSize, 16.0f);
    EXPECT_EQ(defaults.snapModifierMode, SnapModifierMode::TapToggle);

    // String conversions
    EXPECT_STREQ(snapModifierModeToString(SnapModifierMode::TapToggle), "tap_toggle");
    EXPECT_STREQ(snapModifierModeToString(SnapModifierMode::HoldInvert), "hold_invert");
    EXPECT_EQ(snapModifierModeFromString("tap_toggle"), SnapModifierMode::TapToggle);
    EXPECT_EQ(snapModifierModeFromString("hold_invert"), SnapModifierMode::HoldInvert);
    EXPECT_EQ(snapModifierModeFromString("Hold to Invert"), SnapModifierMode::HoldInvert);
    EXPECT_EQ(snapModifierModeFromString("unknown"), SnapModifierMode::TapToggle);

    // Round-trip through SettingsManager (restoring previous state afterward)
    const AppSettings savedOriginal = SettingsManager::instance().getSettings();

    AppSettings custom = savedOriginal;
    custom.snapToGrid = true;
    custom.gridSnapSize = 256.0f; // should clamp to 128
    custom.snapModifierMode = SnapModifierMode::HoldInvert;
    SettingsManager::instance().setSettings(custom);
    EXPECT_FLOAT_EQ(SettingsManager::instance().getSettings().gridSnapSize, 128.0f);

    custom.gridSnapSize = 24.0f;
    SettingsManager::instance().setSettings(custom);
    SettingsManager::instance().save();

    // Mutate in-memory then reload from disk
    AppSettings resetMem = savedOriginal;
    resetMem.snapToGrid = false;
    resetMem.gridSnapSize = 8.0f;
    resetMem.snapModifierMode = SnapModifierMode::TapToggle;
    SettingsManager::instance().setSettings(resetMem);
    SettingsManager::instance().load();

    const AppSettings& reloaded = SettingsManager::instance().getSettings();
    EXPECT_TRUE(reloaded.snapToGrid);
    EXPECT_FLOAT_EQ(reloaded.gridSnapSize, 24.0f);
    EXPECT_EQ(reloaded.snapModifierMode, SnapModifierMode::HoldInvert);

    SettingsManager::instance().setSettings(savedOriginal);
    SettingsManager::instance().save();
}

// =============================================================================
// 3. Link AABB Culling with Endpoints & Waypoints (REV-8)
// =============================================================================

TEST(LinkCullingTest, ConnectionAABBWithAndWithoutWaypoints) {
    const Rect viewRect(0.0f, 0.0f, 1000.0f, 800.0f);

    // 1. Both endpoints inside view -> visible
    const Rect fromIn(100.0f, 100.0f, 100.0f, 180.0f);
    const Rect toIn(400.0f, 200.0f, 400.0f, 280.0f);
    EXPECT_TRUE(wire_geom::isConnectionVisibleInRect(fromIn, toIn, {}, viewRect, 0.0f));

    // 2. Both endpoints far off-screen left (no waypoints) -> culled even with default padding
    const Rect fromOff(-2000.0f, -1000.0f, -2000.0f, -900.0f);
    const Rect toOff(-1500.0f, -1000.0f, -1500.0f, -900.0f);
    EXPECT_FALSE(wire_geom::isConnectionVisibleInRect(fromOff, toOff, {}, viewRect));

    // 3. Off-screen endpoints with a waypoint bowing into the viewport -> MUST be visible!
    const std::vector<Vec2> bowingWaypoints{{500.0f, 400.0f}};
    const Rect expandedBounds = wire_geom::computeConnectionAABB(fromOff, toOff, bowingWaypoints, 0.0f);
    EXPECT_FLOAT_EQ(expandedBounds.min.x, -2000.0f);
    EXPECT_FLOAT_EQ(expandedBounds.min.y, -1000.0f);
    EXPECT_FLOAT_EQ(expandedBounds.max.x, 500.0f);
    EXPECT_FLOAT_EQ(expandedBounds.max.y, 400.0f);
    EXPECT_TRUE(wire_geom::isConnectionVisibleInRect(fromOff, toOff, bowingWaypoints, viewRect, 0.0f));

    // Moving the waypoint outside the viewport culls the connection again
    const std::vector<Vec2> offscreenWaypoints{{-1200.0f, -500.0f}};
    EXPECT_FALSE(wire_geom::isConnectionVisibleInRect(fromOff, toOff, offscreenWaypoints, viewRect));

    // 4. Right-Angle L-bend corner safety: endpoints at (-200, -200) and (2000, 2000)
    //    with viewport centered on top-right corner (900..1100, -250..-150) — straight diagonal
    //    misses this viewport, but the AABB covers the orthogonal wire corner cleanly.
    const Rect orthoFrom(-200.0f, -200.0f, -200.0f, -120.0f);
    const Rect orthoTo(2000.0f, 2000.0f, 2000.0f, 2080.0f);
    const Rect cornerView(900.0f, -250.0f, 1100.0f, -150.0f);
    EXPECT_TRUE(wire_geom::isConnectionVisibleInRect(orthoFrom, orthoTo, {}, cornerView, 0.0f));

    // 5. Curve/stub padding margin retains near-edge links within kDefaultLinkCullPadding
    const Rect nearEdgeFrom(-80.0f, 200.0f, -80.0f, 260.0f);
    const Rect nearEdgeTo(-300.0f, 200.0f, -300.0f, 260.0f);
    EXPECT_FALSE(wire_geom::isConnectionVisibleInRect(nearEdgeFrom, nearEdgeTo, {}, viewRect, 0.0f));
    EXPECT_TRUE(wire_geom::isConnectionVisibleInRect(nearEdgeFrom, nearEdgeTo, {}, viewRect, wire_geom::kDefaultLinkCullPadding));

    // 6. Non-finite endpoints return false; non-finite waypoints are ignored safely
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const Rect badFrom(nanVal, 0.0f, nanVal, 10.0f);
    EXPECT_FALSE(wire_geom::isConnectionVisibleInRect(badFrom, toIn, {}, viewRect));
    const std::vector<Vec2> mixedWps{{nanVal, nanVal}, {500.0f, 400.0f}};
    EXPECT_TRUE(wire_geom::isConnectionVisibleInRect(fromOff, toOff, mixedWps, viewRect, 0.0f));
}

// =============================================================================
// 4. Zoom-Adaptive Flow Animation LOD (REV-8, §5.2)
// =============================================================================

TEST(FlowLodTest, ZoomAdaptiveLodTiersAndMarkerSpacing) {
    // < 0.15: skip completely
    {
        const auto lod = wire_geom::computeFlowLodParams(0.10f, 30.0f);
        EXPECT_EQ(lod.mode, wire_geom::FlowLodMode::Skip);
        EXPECT_EQ(lod.markerSegments, 0);
    }
    {
        const auto lod = wire_geom::computeFlowLodParams(0.149f, 30.0f);
        EXPECT_EQ(lod.mode, wire_geom::FlowLodMode::Skip);
    }
    {
        const auto lod = wire_geom::computeFlowLodParams(std::numeric_limits<float>::quiet_NaN(), 30.0f);
        EXPECT_EQ(lod.mode, wire_geom::FlowLodMode::Skip);
    }

    // [0.15, 0.35): wire glow only, zero markers
    {
        const auto lod = wire_geom::computeFlowLodParams(0.15f, 30.0f);
        EXPECT_EQ(lod.mode, wire_geom::FlowLodMode::WireOnly);
        EXPECT_EQ(lod.markerSegments, 0);
    }
    {
        const auto lod = wire_geom::computeFlowLodParams(0.30f, 30.0f);
        EXPECT_EQ(lod.mode, wire_geom::FlowLodMode::WireOnly);
        EXPECT_EQ(lod.markerSegments, 0);
    }

    // [0.35, 0.75): low-poly 6-segment markers with screen-bounded spacing max(base, 24 / zoom)
    {
        const auto lod = wire_geom::computeFlowLodParams(0.40f, 30.0f);
        EXPECT_EQ(lod.mode, wire_geom::FlowLodMode::LowPolyMarkers);
        EXPECT_EQ(lod.markerSegments, 6);
        EXPECT_NEAR(lod.effectiveMarkerDistance, 60.0f, 1e-4f); // 24 / 0.40 = 60 > 30
        EXPECT_GE(lod.effectiveMarkerDistance * 0.40f, 23.99f);
    }
    {
        const auto lod = wire_geom::computeFlowLodParams(0.74f, 30.0f);
        EXPECT_EQ(lod.mode, wire_geom::FlowLodMode::LowPolyMarkers);
        EXPECT_EQ(lod.markerSegments, 6);
        EXPECT_NEAR(lod.effectiveMarkerDistance, 24.0f / 0.74f, 1e-4f);
    }

    // >= 0.75: full 12-segment markers with spacing max(base, 24 / zoom)
    {
        const auto lod = wire_geom::computeFlowLodParams(0.75f, 30.0f);
        EXPECT_EQ(lod.mode, wire_geom::FlowLodMode::FullMarkers);
        EXPECT_EQ(lod.markerSegments, 12);
        EXPECT_NEAR(lod.effectiveMarkerDistance, 32.0f, 1e-4f); // 24 / 0.75 = 32 > 30
    }
    {
        const auto lod = wire_geom::computeFlowLodParams(1.0f, 30.0f);
        EXPECT_EQ(lod.mode, wire_geom::FlowLodMode::FullMarkers);
        EXPECT_EQ(lod.markerSegments, 12);
        EXPECT_FLOAT_EQ(lod.effectiveMarkerDistance, 30.0f); // max(30, 24) = 30
    }
    {
        const auto lod = wire_geom::computeFlowLodParams(2.0f, 30.0f);
        EXPECT_EQ(lod.mode, wire_geom::FlowLodMode::FullMarkers);
        EXPECT_EQ(lod.markerSegments, 12);
        EXPECT_FLOAT_EQ(lod.effectiveMarkerDistance, 30.0f);
    }
}

// =============================================================================
// 5. Low-Zoom Wire Tessellation LOD & Status Bar Zoom Percentage Formatting
// =============================================================================

TEST(WireDrawLodTest, ZoomAdaptiveTessellationThresholds) {
    // >= 0.20 (and non-finite/non-positive): full adaptive Bezier & full polyline
    for (float z : {0.20f, 0.35f, 1.0f, 4.0f, 0.0f, -1.0f, std::numeric_limits<float>::quiet_NaN()}) {
        const auto lod = wire_geom::computeWireDrawLodParams(z);
        EXPECT_FALSE(lod.simplified) << "zoom=" << z;
        EXPECT_EQ(lod.bezierSegments, 0) << "zoom=" << z;
        EXPECT_FLOAT_EQ(lod.polylineMinCanvasStep, 0.0f) << "zoom=" << z;
    }

    // [0.08, 0.20): 5-segment cubic Bezier spans & 2px-screen decimated polylines
    for (float z : {0.19f, 0.15f, 0.10f, 0.08f}) {
        const auto lod = wire_geom::computeWireDrawLodParams(z);
        EXPECT_TRUE(lod.simplified) << "zoom=" << z;
        EXPECT_EQ(lod.bezierSegments, 5) << "zoom=" << z;
        EXPECT_NEAR(lod.polylineMinCanvasStep, 2.0f / z, 1e-4f) << "zoom=" << z;
    }

    // < 0.08: 3-segment cubic Bezier spans & 2px-screen decimated polylines
    for (float z : {0.079f, 0.05f, 0.04f}) {
        const auto lod = wire_geom::computeWireDrawLodParams(z);
        EXPECT_TRUE(lod.simplified) << "zoom=" << z;
        EXPECT_EQ(lod.bezierSegments, 3) << "zoom=" << z;
        EXPECT_NEAR(lod.polylineMinCanvasStep, 2.0f / z, 1e-4f) << "zoom=" << z;
    }
}

TEST(StatusBarZoomFormatTest, FormatsVisualZoomPercentageAccurately) {
    EXPECT_EQ(Application::formatZoomPercentage(1.0f), "100%");
    EXPECT_EQ(Application::formatZoomPercentage(2.0f), "200%");
    EXPECT_EQ(Application::formatZoomPercentage(8.0f), "800%");
    EXPECT_EQ(Application::formatZoomPercentage(0.50f), "50%");
    EXPECT_EQ(Application::formatZoomPercentage(0.10f), "10%");
    EXPECT_EQ(Application::formatZoomPercentage(0.05f), "5%");
    EXPECT_EQ(Application::formatZoomPercentage(0.04f), "4%");
    EXPECT_EQ(Application::formatZoomPercentage(0.002f), "1%");
    EXPECT_EQ(Application::formatZoomPercentage(0.0f), "100%");
    EXPECT_EQ(Application::formatZoomPercentage(-2.0f), "100%");
    EXPECT_EQ(Application::formatZoomPercentage(std::numeric_limits<float>::quiet_NaN()), "100%");
}
