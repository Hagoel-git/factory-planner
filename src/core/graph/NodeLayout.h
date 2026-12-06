#ifndef NODELAYOUT_H
#define NODELAYOUT_H

#include <cstdint>
#include <string_view>
#include <vector>

#include "core/data/GameDataV4.h"
#include "core/data/NodeEvaluator.h"
#include "core/graph/GraphMath.h"
#include "core/graph/Node.h"
#include "core/graph/Port.h"

enum class NodeDensity {
    Minimal,
    Default,
    Detailed
};

struct NodeLayoutMetrics {
    static constexpr float kLayoutEm = 16.0f;
    static constexpr float kOutsideLabelGutter = 72.0f;
    static constexpr float kPaddingX = 6.0f;
    static constexpr float kPaddingY = 6.0f;
    static constexpr float kHeaderHeight = 1.5f * kLayoutEm;         // 24
    static constexpr float kHeaderGap = 6.0f;
    static constexpr float kPinRowHeight = 1.5f * kLayoutEm;         // 24
    static constexpr float kPinRowSpacing = 2.0f;
    static constexpr float kPinSocketRadius = 4.0f;
    static constexpr float kPinAccentWidth = 2.0f;
    static constexpr float kPinAccentHeight = 20.0f;
    static constexpr float kPinIconInnerSize = 18.0f;
    static constexpr float kPinIconFramePad = 1.5f;
    static constexpr float kPinIconOuterSize = kPinIconInnerSize + 2.0f * kPinIconFramePad; // 21
    static constexpr float kPinGlyphSize = 0.85f * kLayoutEm;        // 13.6
    static constexpr float kPinColWidthCompact = 3.0f * kLayoutEm;   // 48
    static constexpr float kPinColWidthDetailed = 9.25f * kLayoutEm; // 148
    static constexpr float kMachineIconSize = 2.0f * kLayoutEm;      // 32
    static constexpr float kMachineCountHeight = 1.25f * kLayoutEm;  // 20
    static constexpr float kMachineSubtitleHeight = 1.0f * kLayoutEm;// 16
    static constexpr float kMiddleMinWidth = 5.25f * kLayoutEm;      // 84
    static constexpr float kMiddleBodyWidth = 9.25f * kLayoutEm;     // 148
    static constexpr float kMinHeaderWidth = 8.25f * kLayoutEm;      // 132
    static constexpr float kColumnGap = 6.0f;
    static constexpr float kBodyRowHeight = 1.25f * kLayoutEm;       // 20
    static constexpr float kBodyRowSpacing = 3.0f;

    // Compact virtual ResourceSource / ResourceSink terminal cards (ADD-10)
    static constexpr float kTerminalHeight = 2.0f * kLayoutEm;       // 32
    static constexpr float kTerminalWidthCompact = 5.0f * kLayoutEm; // 80 (Minimal)
    static constexpr float kTerminalWidthDefault = 10.25f * kLayoutEm; // 164 (Default / Detailed)
};

// Local coordinates of every visual element inside a single pin row (relative to node origin).
struct PinRowGeometry {
    Rect rowRect;
    Vec2 socketCenter{0.0f, 0.0f};
    Rect accentRect;
    Rect iconFrameRect;
    Rect iconInnerRect;
    Vec2 glyphCenter{0.0f, 0.0f};
    Rect labelRect;  // Resource name rect (Detailed recipe card or Default/Detailed terminal card)
    Rect hitRect;    // Interactive pin hit-test rect (includes outer socket)
};

struct NodeLayout {
    Vec2 size{0.0f, 0.0f};
    Rect headerRect;
    Rect leftColumnRect;
    Rect middleColumnRect;
    Rect rightColumnRect;
    Rect machineIconRect;
    Rect machineCountRect;
    Rect machineSubtitleRect;
    std::vector<Rect> inputPinRects;
    std::vector<Rect> outputPinRects;
    std::vector<Rect> bodyRowRects;

    // Virtual terminal geometry (populated when isTerminal == true)
    bool isTerminal = false;
    bool isTerminalSource = false;
    Rect terminalDirGlyphRect;
    Rect terminalLabelRect;

    float outsideLabelGutter = NodeLayoutMetrics::kOutsideLabelGutter;
    bool showHeader = false;
    bool showBodyExtras = false;
    bool showResourceNames = false;
    bool showMachineSubtitle = false;
};

// Pure headless deterministic node layout (D-UI-14, REV-5, ADD-10).
// Computes card dimensions and every zone/pin-row rectangle strictly in DPI-independent canvas units.
NodeLayout computeNodeLayout(const Node& node,
                             const gamedata::GamePackage& pkg,
                             NodeDensity density = NodeDensity::Default,
                             const gamedata::NodeEval* eval = nullptr,
                             const gamedata::EvaluatedNodeView* precomputedNodeView = nullptr);

// Pure headless per-pin sub-element geometry (socket center, 2px accent strip, 1.5px framed icon,
// vector constraint glyph center, detailed label rect, and pin hit rect) in node-local canvas units.
PinRowGeometry computePinRowGeometry(const Rect& rowRect,
                                     bool isInput,
                                     float cardWidth,
                                     bool showLabel);

// ============================================================================
// Pure Headless Pin Visual State & Compatible-Pin Dimming (REV-5, ADD-6, §7.4)
// ============================================================================

enum class PinSocketShape {
    HollowDiamond,    // Unconnected input (Raw Import)
    HollowCircle,     // Unconnected output (Final Product)
    DoubleRingCircle, // Wired output with unconsumed excess (excess_rate > 1e-4)
    FilledCircle      // Normal wired pin
};

enum class PinStatusAccent {
    None,             // Normal wired pin (neutral frame; optional resource_kind tint on socket)
    UnconnectedInput, // Soft red/rose (#E05A5A dark / #D13438 light)
    UnconnectedOutput,// Emerald green (#3FB950 dark / #107C10 light)
    Excess,           // Amber (#E5A93C dark / #C87A00 light)
    Bottlenecked,     // Crimson/orange (#F97316 / #EF4444)
    InvalidFormula    // Error red (#F14C4C / #D13438)
};

enum class ConstraintGlyphKind {
    None,
    Target,           // Bullseye / crosshair circle
    Limit,            // Horizontal top bar with upward arrow (cap)
    Push,             // Double forward chevron (>>)
    Error             // Invalid formula exclamation
};

struct PinVisualState {
    PinSocketShape socket_shape = PinSocketShape::FilledCircle;
    PinStatusAccent accent = PinStatusAccent::None;
    ConstraintGlyphKind constraint_glyph = ConstraintGlyphKind::None;
    bool is_bottlenecked = false;
    bool is_active_cap = false;      // Binding cap limiting at least one bottlenecked goal
    bool has_excess = false;
    bool is_unconnected = false;
    bool has_formula_error = false;
    bool show_outside_label = false; // Unconnected pin, wired excess output, or bottlenecked wired goal
    double saturation = -1.0;        // [0, 1] for active goals; -1 otherwise
};

PinVisualState resolvePinVisualState(
    bool isInput,
    bool isConnected,
    double userConstraint,
    ConstraintMode userMode,
    ConstraintMode resolvedMode,
    double excessRate,
    double goalSaturation,
    bool isBottlenecked,
    bool isBindingCap,
    bool hasFormulaError);

enum class PinDragHighlight {
    Neutral,      // No active wire drag
    SourcePin,    // The pin currently being dragged from (100% alpha)
    Compatible,   // Valid target pin on another node (100% alpha + highlight ring)
    Incompatible  // Incompatible resource, same direction, inactive, or same node (dimmed 0.25 alpha)
};

PinDragHighlight evaluatePinDragHighlight(
    uint64_t dragPinId,
    uint64_t dragNodeId,
    bool dragIsInput,
    std::string_view dragResourceKey,
    uint64_t candidatePinId,
    uint64_t candidateNodeId,
    bool candidateIsInput,
    std::string_view candidateResourceKey,
    bool candidateActive);

#endif // NODELAYOUT_H
