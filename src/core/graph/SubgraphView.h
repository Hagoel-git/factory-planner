#ifndef SUBGRAPHVIEW_H
#define SUBGRAPHVIEW_H

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "core/data/GameDataV4.h"
#include "core/graph/Connection.h"
#include "core/graph/GraphMath.h"
#include "core/graph/Port.h"
#include "core/graph/Subgraph.h"

class FactoryGraph;
class FactorySolver;

// ============================================================================
// Headless Subgraph Canvas Projection (Subgraphs Spec §3.2, §3.3)
// ============================================================================

struct ProxyPinView {
    uint64_t subgraph_id = 0;        // Direct child subgraph owning this proxy pin
    std::string resource_key;
    bool is_output = false;          // false = left input pin, true = right output pin

    double wired_rate = 0.0;         // Sum of active crossing wire rates touching this pin
    double unwired_rate = 0.0;       // Sum of active unwired inner port rates
    double stub_rate = 0.0;          // Sum of active exposed internal virtual terminal rates
    double excess_rate = 0.0;        // Sum of excess_rate across underlying output ports

    bool has_crossing_wires = false; // >= 1 crossing connection (any WireState)
    bool has_ok_crossing_wire = false;
    bool has_unwired_ports = false;  // >= 1 active unwired inner recipe port
    bool has_stub_terminals = false; // >= 1 exposed (non-local_only, internally connected) virtual terminal

    // Rolled-up constraint / diagnostic state across underlying_port_ids
    bool has_constraint = false;
    ConstraintMode single_user_mode = ConstraintMode::AUTO;
    ConstraintMode single_resolved_mode = ConstraintMode::AUTO;
    bool is_bottlenecked = false;
    bool is_active_cap = false;
    bool has_formula_error = false;
    double min_goal_saturation = -1.0; // Lowest saturation among bottlenecked underlying goals

    // Deterministic sorted IDs of all real internal ports represented by this proxy pin
    // (includes both wired crossing ports and active unwired recipe ports).
    std::vector<uint64_t> underlying_port_ids;
    std::vector<uint64_t> unwired_port_ids;
    std::vector<uint64_t> stub_terminal_ids;
    std::vector<uint64_t> crossing_connection_ids;
};

enum class SubgraphHealth : uint8_t {
    Ok,
    Muted,
    Warning,
    Bottleneck,
    Error
};

struct SubgraphCardView {
    uint64_t subgraph_id = 0;
    size_t total_recipe_nodes = 0;       // Recursive count (excluding virtual terminals)
    size_t total_virtual_terminals = 0;  // Recursive count
    size_t direct_child_subgraphs = 0;
    size_t total_nested_subgraphs = 0;   // Recursive count (strict descendants)
    double total_machines = 0.0;         // Sum of active non-muted recipe machine_count

    bool is_effectively_muted = false;   // subgraph.muted || ancestor muted
    bool all_descendants_muted = false;  // Non-empty and every descendant node effectively muted
    SubgraphHealth health = SubgraphHealth::Ok;

    // Auto-resolved or user-overridden card icon
    SubgraphIconKind resolved_icon_kind = SubgraphIconKind::Auto;
    std::string resolved_icon_id;

    // Aggregated pack totals metrics (display: totals) for Default/Detailed card body
    std::vector<gamedata::MetricTotal> summary_metrics;

    // Deterministically ordered proxy pins (natural sort by resource display name)
    std::vector<ProxyPinView> input_pins;
    std::vector<ProxyPinView> output_pins;
};

struct BoundaryPortalView {
    uint64_t peer_port_id = 0;
    uint64_t peer_node_id = 0;
    uint64_t peer_subgraph_id = kRootSubgraphId;
    std::string resource_key;
    bool is_incoming = true;          // true = left portal (peer outputs into activeSubgraph); false = right portal
    std::string peer_label;           // e.g. "Miner A" or "Smelting / Miner A" (relative to LCA)
    double total_rate = 0.0;          // Sum of OK crossing connection rates from/to this portal
    WireState aggregate_state = WireState::OK;
    bool peer_muted = false;

    Vec2 position{0.0f, 0.0f};        // Saved portal_positions[peer_port_id] or deterministic auto-position
    bool has_saved_position = false;

    std::vector<uint64_t> connection_ids; // Crossing connections between peer_port_id and activeSubgraph subtree
};

struct VisualLinkView {
    CrossingWaypointKey key;          // Canonical per-canvas key (used for waypoints & stable LinkId)
    std::string resource_key;
    double total_rate = 0.0;          // Sum of rates of OK connections in connection_ids
    WireState aggregate_state = WireState::OK; // OK if any OK, else INVALID if any INVALID, else INACTIVE
    bool is_bundled() const { return connection_ids.size() > 1; }

    std::vector<uint64_t> connection_ids; // Underlying real Connection IDs (sorted ascending)
};

struct SubgraphCanvasView {
    uint64_t active_subgraph_id = kRootSubgraphId;
    std::vector<uint64_t> direct_node_ids;        // Nodes with node.subgraph_id == active_subgraph_id
    std::vector<SubgraphCardView> subgraph_cards; // Direct child subgraphs
    std::vector<BoundaryPortalView> portals;      // Empty at Root (id == 0)
    std::vector<uint64_t> direct_connection_ids;  // Connections with both endpoints in direct_node_ids
    std::vector<VisualLinkView> visual_links;     // All crossing/bundled links visible on this canvas
};

// Pure headless multi-level canvas projection for `activeSubgraphId`.
// `solver` may be nullptr when solving has not yet run (bottlenecks/metrics default to empty).
SubgraphCanvasView buildSubgraphCanvasView(
    const FactoryGraph& graph,
    const FactorySolver* solver,
    uint64_t activeSubgraphId,
    float portalWidthHint = 136.0f);

// ============================================================================
// Stable Session Handle Interner for Proxy Pins & Visual Links (§3.1)
// ============================================================================

struct ProxyPinHandleKey {
    uint64_t subgraph_id = 0;
    bool is_output = false;
    std::string resource_key;

    bool operator==(const ProxyPinHandleKey&) const = default;
};

namespace std {

template <>
struct hash<ProxyPinHandleKey> {
    std::size_t operator()(const ProxyPinHandleKey& k) const noexcept {
        auto combine = [](std::size_t& seed, std::size_t h) noexcept {
            seed ^= h + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
        };
        std::size_t seed = std::hash<uint64_t>{}(k.subgraph_id);
        combine(seed, std::hash<bool>{}(k.is_output));
        combine(seed, std::hash<std::string>{}(k.resource_key));
        return seed;
    }
};

} // namespace std

class SubgraphHandleTable {
public:
    uint64_t internProxyPin(const ProxyPinHandleKey& key);
    const ProxyPinHandleKey* findProxyPin(uint64_t internedId) const;

    uint64_t internVisualLink(const CrossingWaypointKey& key);
    const CrossingWaypointKey* findVisualLink(uint64_t internedId) const;

    void clear();

private:
    uint64_t m_nextProxyPinId = 1;
    uint64_t m_nextVisualLinkId = 1;
    std::unordered_map<ProxyPinHandleKey, uint64_t> m_proxyKeyToId;
    std::unordered_map<uint64_t, ProxyPinHandleKey> m_proxyIdToKey;
    std::unordered_map<CrossingWaypointKey, uint64_t> m_visualLinkKeyToId;
    std::unordered_map<uint64_t, CrossingWaypointKey> m_visualLinkIdToKey;
};

// ============================================================================
// Cross-Boundary Wiring & Smart Naming Helpers (§5.1, §5.2, §6.1)
// ============================================================================

struct CompatibleInnerPort {
    uint64_t port_id = 0;
    uint64_t node_id = 0;
    std::string node_name;
    std::string relative_path; // Path from target subgraph root to node's parent subgraph (empty if direct child)
    bool is_unwired = false;
    bool is_virtual_stub = false; // True when representing a replaceable internal ResourceSource/ResourceSink
    size_t stub_peer_count = 0;   // Number of internal connections that will be rewired on stub replacement
    double current_rate = 0.0;
    bool already_connected_to_exclude = false;
};

// Collects all active, non-unresolved, non-effectively-muted inner ports in `subgraphId`'s subtree
// matching `(resourceKey, wantInput)`. Sorted unwired-first, then natural-sorted by relative path + node name.
std::vector<CompatibleInnerPort> collectCompatibleInnerPorts(
    const FactoryGraph& graph,
    uint64_t subgraphId,
    std::string_view resourceKey,
    bool wantInput,
    uint64_t excludePortId = static_cast<uint64_t>(-1));

// Fast card-body compatible-pin check for drag-dimming (§5.1).
bool subgraphHasCompatibleInnerPort(
    const FactoryGraph& graph,
    uint64_t subgraphId,
    std::string_view resourceKey,
    bool wantInput,
    uint64_t excludeNodeId = static_cast<uint64_t>(-1));

// Proposes a smart default name for a newly grouped subgraph (§6.1):
// primary output resource display name, falling back to "Subgraph N".
std::string proposeSubgraphName(
    const FactoryGraph& graph,
    uint64_t parentSubgraphId,
    std::span<const uint64_t> nodeIds,
    std::span<const uint64_t> childSubgraphIds = {});

// ============================================================================
// Per-Tab Navigation History & Silent Undo Ancestor Fallback (§6.5, §7.1)
// ============================================================================

struct SubgraphNavHistory {
    static constexpr size_t kMaxEntries = 64;
    std::vector<uint64_t> entries{kRootSubgraphId};
    size_t cursor = 0;

    void push(uint64_t subgraphId);
    bool canGoBack(const FactoryGraph& g) const;
    bool canGoForward(const FactoryGraph& g) const;
    std::optional<uint64_t> goBack(const FactoryGraph& g);
    std::optional<uint64_t> goForward(const FactoryGraph& g);
    void reset(uint64_t initialId = kRootSubgraphId);
};

// Given a saved root-to-active breadcrumb chain `[0, ..., active]`, walks backward and returns
// the nearest surviving subgraph ID (guaranteed to fall back to `kRootSubgraphId`).
uint64_t resolveSurvivingSubgraphAncestor(
    const FactoryGraph& graph,
    std::span<const uint64_t> ancestorChain);

// Pure headless layout helper for Bottom Status Bar breadcrumb middle-ancestor collapsing (§7.3).
struct BreadcrumbLayout {
    std::vector<size_t> leading_indices;   // {0..N-1} when uncollapsed, {0} when collapsed
    std::vector<size_t> collapsed_indices; // Hidden middle ancestor indices (empty when uncollapsed)
    std::vector<size_t> trailing_indices;  // Kept trailing indices after ellipsis (empty when uncollapsed)

    bool is_collapsed() const { return !collapsed_indices.empty(); }
};

BreadcrumbLayout computeBreadcrumbLayout(
    std::span<const float> segmentWidths,
    float separatorWidth,
    float ellipsisWidth,
    float maxTotalWidth);

#endif // SUBGRAPHVIEW_H
