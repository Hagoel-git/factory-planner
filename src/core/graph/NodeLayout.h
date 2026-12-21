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
#include "core/graph/SubgraphView.h"

enum class NodeDensity {
    Minimal,
    Default,
    Detailed
};

// Zoom-adaptive canvas rendering LOD thresholds (in ViewScale units: 1.0 = 100%, 0.10 = 10%).
struct CanvasLodThresholds {
    static constexpr float kOutsidePinLabelMinZoom = 0.45f; // Hide floating outside pin rate pills below 45%
    static constexpr float kBodyParamWidgetMinZoom = 0.35f; // Skip interactive ImGui body param widgets below 35%
    static constexpr float kSilhouetteMinZoom = 0.22f;      // Render lightweight silhouette cards below 22%
    static constexpr float kSilhouetteIconMinZoom = 0.12f;  // Skip centered silhouette icons below 12%
};

struct NodeLayoutMetrics {
    static constexpr float kLayoutEm = 16.0f;
    static constexpr float kOutsideLabelGutter = 72.0f;
    static constexpr float kPaddingX = 6.0f;
    static constexpr float kPaddingY = 5.0f;
    static constexpr float kHeaderHeight = 20.0f;
    static constexpr float kHeaderGap = 5.0f;
    static constexpr float kPinRowHeight = 28.0f;
    static constexpr float kPinRowSpacing = 3.0f;
    static constexpr float kPinSocketRadius = 4.5f;
    static constexpr float kPinAccentWidth = 2.0f;
    static constexpr float kPinAccentHeight = 22.0f;
    static constexpr float kPinIconInnerSize = 22.0f;
    static constexpr float kPinIconFramePad = 1.5f;
    static constexpr float kPinIconOuterSize = kPinIconInnerSize + 2.0f * kPinIconFramePad; // 25
    static constexpr float kPinGlyphSize = 12.5f;
    static constexpr float kPinColWidthCompact = 38.0f;      // Tight icon-only column (no pin constraints on side)
    static constexpr float kPinColWidthCompactGlyph = 52.0f; // Expanded only when side has >=1 constraint glyph
    static constexpr float kPinColWidthDetailed = 144.0f;
    static constexpr float kMachineIconSize = 44.0f;         // Uniform across all nodes & densities (2:1 vs resource icons)
    static constexpr float kMachineCountHeight = 20.0f;
    static constexpr float kMachineSubtitleHeight = 15.0f;
    static constexpr float kMiddleMinWidth = 92.0f;
    static constexpr float kMinFooterWidth = 176.0f;         // Full-width bottom band for body params / metrics / setup
    static constexpr float kMinHeaderWidth = 168.0f;
    static constexpr float kColumnGap = 4.0f;
    static constexpr float kBodyRowHeight = 20.0f;
    static constexpr float kBodyRowSpacing = 2.0f;
    static constexpr float kFooterPaddingY = 4.0f;

    // Compact virtual ResourceSource / ResourceSink terminal cards (ADD-10)
    static constexpr float kTerminalHeight = 36.0f;
    static constexpr float kTerminalWidthCompact = 74.0f;   // Minimal (unconstrained)
    static constexpr float kTerminalWidthDefault = 164.0f;  // Default / Detailed (unconstrained)

    // Subgraph Card metrics (Subgraphs spec §4.2)
    static constexpr float kSubgraphMinimalIconSize = 34.0f;
    static constexpr float kSubgraphMetricLineHeight = 15.0f;
    static constexpr size_t kSubgraphDefaultMaxMetrics = 2u;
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
    Rect footerRect;         // Full-width bottom band for node_view.rows (empty when no body rows)
    Rect machineIconRect;
    Rect machineCountRect;
    Rect machineSubtitleRect;
    std::vector<Rect> inputPinRects;
    std::vector<Rect> outputPinRects;
    std::vector<Rect> bodyRowRects;
    std::vector<Rect> middleMetricRects; // Compact primary metrics inside Subgraph Card middle column (Default density)

    // Subgraph / virtual terminal / portal geometry
    bool isSubgraphCard = false;
    bool isTerminal = false;
    bool isPortal = false;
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
// `hasInputGlyph` / `hasOutputGlyph` reserve horizontal space for pin constraint glyphs only on sides
// that actually carry a constraint or formula error, avoiding empty gaps on unconstrained pin columns.
NodeLayout computeNodeLayout(const Node& node,
                             const gamedata::GamePackage& pkg,
                             NodeDensity density = NodeDensity::Default,
                             const gamedata::NodeEval* eval = nullptr,
                             const gamedata::EvaluatedNodeView* precomputedNodeView = nullptr,
                             bool hasInputGlyph = false,
                             bool hasOutputGlyph = false);

// Pure headless deterministic Subgraph Card layout (Subgraphs spec §4.2).
// Always displays the header bar across Minimal/Default/Detailed densities and shares
// edge-flush pin columns so computePinRowGeometry() works identically on proxy pins.
NodeLayout computeSubgraphCardLayout(const SubgraphCardView& card,
                                     NodeDensity density = NodeDensity::Default);

// Pure headless deterministic Boundary Portal Card layout (Subgraphs spec §4.3).
// Matches kTerminalHeight (30 px) so portals align natively alongside virtual terminals.
NodeLayout computePortalCardLayout(const BoundaryPortalView& portal,
                                   NodeDensity density = NodeDensity::Default);

// Pure headless per-pin sub-element geometry (socket center, 2px accent strip, 1.5px framed icon,
// vector constraint glyph center, detailed label rect, and pin hit rect) in node-local canvas units.
PinRowGeometry computePinRowGeometry(const Rect& rowRect,
                                     bool isInput,
                                     float cardWidth,
                                     bool showLabel,
                                     bool hasGlyphSpace = true);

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
    TerminalSource,   // Exposed internal ResourceSource stub pin (teal/cyan source accent)
    TerminalSink,     // Exposed internal ResourceSink stub pin (sink accent)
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

// Resolves colorblind-safe socket shape, edge accent, constraint glyph, and outside-pill
// visibility for a Subgraph Card ProxyPinView (Subgraphs spec §4.2).
PinVisualState resolveProxyPinVisualState(const ProxyPinView& pin);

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
