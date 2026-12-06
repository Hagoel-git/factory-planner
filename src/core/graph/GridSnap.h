#ifndef GRIDSNAP_H
#define GRIDSNAP_H

#include <algorithm>
#include <cmath>

#include "core/graph/GraphMath.h"

enum class SnapModifierMode {
    TapToggle,
    HoldInvert
};

namespace grid_snap {

inline constexpr float kMinGridSnapSize = 4.0f;
inline constexpr float kMaxGridSnapSize = 128.0f;
inline constexpr float kDefaultGridSnapSize = 16.0f;
inline constexpr float kMinVisualGridStep = 24.0f;

inline float clampGridSnapSize(float size) {
    if (!std::isfinite(size)) {
        return kDefaultGridSnapSize;
    }
    return std::clamp(size, kMinGridSnapSize, kMaxGridSnapSize);
}

// Visual grid spacing stays aligned with snap points while avoiding ultra-dense lines at small snap sizes.
inline float computeVisualGridStep(float gridSnapSize) {
    float step = clampGridSnapSize(gridSnapSize);
    while (step < kMinVisualGridStep) {
        step *= 2.0f;
    }
    return step;
}

inline constexpr bool shouldSnapToGrid(bool snapToGrid, SnapModifierMode mode, bool altDown) {
    if (mode == SnapModifierMode::HoldInvert) {
        return snapToGrid != altDown;
    }
    return snapToGrid;
}

inline float snapScalarToGrid(float value, float gridSize) {
    if (!std::isfinite(value) || !std::isfinite(gridSize) || gridSize <= 0.0f) {
        return value;
    }
    const float snapped = std::round(value / gridSize) * gridSize;
    return (snapped == 0.0f) ? 0.0f : snapped; // Avoid -0.0f
}

inline Vec2 snapPointToGrid(Vec2 point, float gridSize) {
    return Vec2{
        snapScalarToGrid(point.x, gridSize),
        snapScalarToGrid(point.y, gridSize)
    };
}

struct SnapModifierState {
    bool prevAltDown = false;
    bool trackingTap = false;
    bool tapTainted = false;

    void reset() {
        prevAltDown = false;
        trackingTap = false;
        tapTainted = false;
    }
};

struct SnapModifierInput {
    SnapModifierMode mode = SnapModifierMode::TapToggle;
    bool eligible = true;            // Canvas focused, not typing text, no popup/modal, app focused
    bool altDown = false;            // Alt currently held
    bool altPressedThisFrame = false;// Optional: detects single-frame press+release taps
    bool anyMouseDown = false;       // Any mouse button down, clicked, or released this frame
    bool anyOtherKeyDown = false;    // Any non-Alt key/modifier down/pressed/released, or wheel moved
};

struct SnapModifierResult {
    bool toggledSnap = false;        // True on the exact frame a clean Alt tap completes (TapToggle mode)
    bool effectiveSnap = false;      // Effective snap state for this frame after applying mode/toggle
};

// Pure state machine for Alt snap modifier handling (REV-7, §7.4).
// - In TapToggle mode: toggles persistent snapToGrid ONLY when Alt is pressed and released cleanly
//   with no mouse buttons, wheel scrolls, other keys, or focus loss during the press.
// - In HoldInvert mode: never toggles persistent snapToGrid; temporarily inverts snap while Alt is held.
inline SnapModifierResult updateSnapModifierState(
    SnapModifierState& state,
    const SnapModifierInput& input,
    bool currentSnapToGrid) {
    SnapModifierResult result;

    if (input.mode != SnapModifierMode::TapToggle) {
        state.trackingTap = false;
        state.tapTainted = false;
        state.prevAltDown = input.altDown;
        result.toggledSnap = false;
        result.effectiveSnap = shouldSnapToGrid(currentSnapToGrid, input.mode, input.altDown);
        return result;
    }

    const bool hasChord = input.anyMouseDown || input.anyOtherKeyDown;

    if (input.altDown && !state.prevAltDown) {
        // Rising edge of Alt
        if (input.eligible && !hasChord) {
            state.trackingTap = true;
            state.tapTainted = false;
        } else {
            state.trackingTap = false;
            state.tapTainted = true;
        }
    } else if (input.altDown && state.prevAltDown) {
        // Alt held across frames
        if (state.trackingTap && (!input.eligible || hasChord)) {
            state.tapTainted = true;
        }
    } else if (!input.altDown && state.prevAltDown) {
        // Falling edge of Alt
        if (state.trackingTap && !state.tapTainted && input.eligible && !hasChord) {
            result.toggledSnap = true;
        }
        state.trackingTap = false;
        state.tapTainted = false;
    } else {
        // !input.altDown && !state.prevAltDown: handle ultra-short single-frame tap
        if (input.altPressedThisFrame && input.eligible && !hasChord) {
            result.toggledSnap = true;
        }
        state.trackingTap = false;
        state.tapTainted = false;
    }

    state.prevAltDown = input.altDown;
    const bool updatedSnap = result.toggledSnap ? !currentSnapToGrid : currentSnapToGrid;
    result.effectiveSnap = updatedSnap;
    return result;
}

} // namespace grid_snap

#endif // GRIDSNAP_H
