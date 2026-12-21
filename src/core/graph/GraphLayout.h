#ifndef GRAPHLAYOUT_H
#define GRAPHLAYOUT_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "core/graph/GraphMath.h"
#include "core/graph/NodeLayout.h"
#include "core/graph/Subgraph.h"
#include "core/graph/WireGeometry.h"

class FactoryGraph;
class FactorySolver;

enum class AutoLayoutSpacing : uint8_t {
    Compact,
    Standard,
    Spacious
};

inline const char* autoLayoutSpacingToString(AutoLayoutSpacing spacing) {
    switch (spacing) {
        case AutoLayoutSpacing::Compact:  return "compact";
        case AutoLayoutSpacing::Spacious: return "spacious";
        case AutoLayoutSpacing::Standard:
        default:                          return "standard";
    }
}

inline const char* autoLayoutSpacingDisplayLabel(AutoLayoutSpacing spacing) {
    switch (spacing) {
        case AutoLayoutSpacing::Compact:  return "Compact";
        case AutoLayoutSpacing::Spacious: return "Spacious";
        case AutoLayoutSpacing::Standard:
        default:                          return "Standard";
    }
}

inline AutoLayoutSpacing autoLayoutSpacingFromString(std::string_view s) {
    if (s == "compact" || s == "Compact") return AutoLayoutSpacing::Compact;
    if (s == "spacious" || s == "Spacious") return AutoLayoutSpacing::Spacious;
    return AutoLayoutSpacing::Standard;
}

enum class LayoutItemKind : uint8_t {
    RealNode,       // Direct Node on activeSubgraphId (Recipe or ResourceSource/ResourceSink)
    SubgraphCard,   // Direct child Subgraph card on activeSubgraphId
    BoundaryPortal  // Incoming or outgoing Boundary Portal card (activeSubgraphId != 0)
};

struct LayoutItemKey {
    LayoutItemKind kind = LayoutItemKind::RealNode;
    uint64_t id = 0; // Node::id, Subgraph::id, or peer_port_id

    bool operator==(const LayoutItemKey&) const = default;
    bool operator<(const LayoutItemKey& other) const {
        if (kind != other.kind) {
            return static_cast<uint8_t>(kind) < static_cast<uint8_t>(other.kind);
        }
        return id < other.id;
    }
};

namespace std {

template <>
struct hash<LayoutItemKey> {
    std::size_t operator()(const LayoutItemKey& k) const noexcept {
        std::size_t seed = std::hash<uint8_t>{}(static_cast<uint8_t>(k.kind));
        seed ^= std::hash<uint64_t>{}(k.id) + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
        return seed;
    }
};

} // namespace std

struct LayoutEdgeKey {
    bool is_crossing = false;
    uint64_t connection_id = 0;           // Valid when !is_crossing
    CrossingWaypointKey crossing_key{};   // Valid when is_crossing

    bool operator==(const LayoutEdgeKey& other) const {
        if (is_crossing != other.is_crossing) return false;
        return is_crossing ? (crossing_key == other.crossing_key) : (connection_id == other.connection_id);
    }
};

struct LayoutNode {
    uint32_t index = 0;
    LayoutItemKey key{};
    Vec2 initial_pos{0.0f, 0.0f};
    Vec2 size{0.0f, 0.0f};
    bool is_movable = true;               // false for unselected anchors in Selection mode
    bool pin_to_left_border = false;      // true for incoming BoundaryPortals
    bool pin_to_right_border = false;     // true for outgoing BoundaryPortals
    bool is_source_affinity = false;      // ResourceSource / incoming portal / raw source
    bool is_sink_affinity = false;        // ResourceSink / outgoing portal / sink
    bool has_left_outside_label = false;  // Reserves kOutsideLabelGutter on left
    bool has_right_outside_label = false; // Reserves kOutsideLabelGutter on right
    bool is_constrained_source = false;   // Source node with an explicit user constraint (or incoming portal)
    bool has_constrained_unwired_input = false; // Node with an explicitly constrained unwired input pin
};

struct LayoutEdge {
    uint32_t index = 0;
    LayoutEdgeKey key{};
    uint32_t from_node = 0;
    uint32_t to_node = 0;
    float from_pin_local_y = 0.0f;        // Exact socketCenter.y relative to from_node top
    float to_pin_local_y = 0.0f;          // Exact socketCenter.y relative to to_node top
    uint32_t from_pin_order = 0;          // 0-based visual pin row index on from_node
    uint32_t to_pin_order = 0;            // 0-based visual pin row index on to_node
    uint32_t from_pin_count = 1;
    uint32_t to_pin_count = 1;
    double solved_flow = 0.0;             // Canonical items/s (0 when unsolved)
    bool is_active_wire = true;           // WireState::OK
    bool had_existing_waypoints = false;  // Used to clear stale waypoints on selection-boundary edges
};

struct AutoLayoutOptions {
    NodeDensity density = NodeDensity::Default;
    LinkStyle link_style = LinkStyle::Bezier;
    bool snap_to_grid = false;
    float grid_snap_size = 16.0f;

    float base_layer_gap = 96.0f;         // Min horizontal gap between adjacent layers
    float node_gap_y = 36.0f;             // Min vertical gap between real nodes in a layer
    float dummy_height = 18.0f;           // Corridor height reserved for a long-edge dummy
    float node_to_dummy_gap_y = 20.0f;    // Vertical clearance between node and routing lane
    float dummy_gap_y = 14.0f;            // Vertical spacing between adjacent parallel lanes
    float track_spacing_x = 14.0f;        // Horizontal channel spacing between vertical risers
    float component_gap_y = 68.0f;        // Vertical gap between disconnected components
    float max_channel_extra_x = 340.0f;   // Cap so tall/dense columns open cleanly without excessive stretch
    bool preserve_centroid = true;        // Keep layout centered on pre-layout bbox centroid
};

inline void applyAutoLayoutSpacingPreset(AutoLayoutOptions& options, AutoLayoutSpacing spacing) {
    switch (spacing) {
        case AutoLayoutSpacing::Compact:
            options.base_layer_gap = 68.0f;
            options.node_gap_y = 24.0f;
            options.component_gap_y = 52.0f;
            break;
        case AutoLayoutSpacing::Spacious:
            options.base_layer_gap = 132.0f;
            options.node_gap_y = 52.0f;
            options.component_gap_y = 92.0f;
            break;
        case AutoLayoutSpacing::Standard:
        default:
            options.base_layer_gap = 96.0f;
            options.node_gap_y = 36.0f;
            options.component_gap_y = 68.0f;
            break;
    }
}

struct AutoLayoutResult {
    std::vector<std::pair<LayoutItemKey, Vec2>> item_positions;
    std::vector<std::pair<LayoutEdgeKey, std::vector<Vec2>>> edge_waypoints;
    Rect bounding_box{};
    size_t reversed_edge_count = 0;
    size_t final_crossing_count = 0;
    size_t layer_count = 0;
};

// Pure headless Sugiyama-style auto-layout over the active canvas (Root or nested Subgraph).
// If `selectedItems.size() >= 2`, runs in Selection Mode (only selected items move; unselected
// neighbors act as directional/Y anchors and collision obstacles). Otherwise lays out the entire
// active canvas.
AutoLayoutResult computeCanvasAutoLayout(
    const FactoryGraph& graph,
    const FactorySolver* solver,
    uint64_t activeSubgraphId,
    std::span<const LayoutItemKey> selectedItems = {},
    const AutoLayoutOptions& options = {});

// Convenience wrapper for Root-level flat graphs (used by Generate on synthesized preview graphs,
// anchored at (0, 0) unless options.preserve_centroid is set to true).
AutoLayoutResult computeGraphAutoLayout(
    const FactoryGraph& graph,
    const FactorySolver* solver,
    const AutoLayoutOptions& options = {});

// Low-level abstract layout entry point over pre-projected LayoutNodes and LayoutEdges.
AutoLayoutResult computeAbstractAutoLayout(
    const std::vector<LayoutNode>& nodes,
    const std::vector<LayoutEdge>& edges,
    const AutoLayoutOptions& options = {});

#endif // GRAPHLAYOUT_H
