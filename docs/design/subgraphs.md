# Subgraphs Design Specification

**Status:** Approved design specification (aligned via design interview, ready for implementation).  
**Roadmap:** Post-Step 6 dedicated milestone (`ADD-9` / `D-UI-12` in `docs/design/ui-decisions.md`), preceding Step 7 (Auto-Layout & Generate).  
**Inputs:** `docs/ROADMAP.md`, `docs/solver.md`, `docs/design/ui-decisions.md` (`D-UI-12`, `ADD-9`, `REV-3`, `REV-5`, `ADD-6`, `ADD-7`, `ADD-8`, `ADD-10`).

This document specifies **Solver-Transparent Subgraphs** for Factory Planner: data structures, solver invariance rules, headless boundary/portal projection, card visuals, cross-boundary wiring, per-canvas crossing waypoints, navigation & history, workbench panel integration, `.fpp` v2 persistence, test matrix, and the sequential implementation split.

---

## 0. Locked Design Decisions

| # | Topic | Decision |
|---|---|---|
| **S1** | Core model & instancing | Strictly **solver-transparent, unique containers** over the single flat `FactoryGraph` (`Node::subgraph_id`, `Subgraph::parent_id`, `0 = Root`). Connections stay real `Port → Port` edges; copying a subgraph duplicates its contents with fresh IDs; grouping/ungrouping never alters LP results. |
| **S2** | Proxy pins on Subgraph Cards | Derived from **crossing wires + active unwired internal recipe ports**, grouped by `(resource, direction)` (`Input` / `Output`), with a per-subgraph `"Hide unwired pins"` toggle (`false` by default). |
| **S3** | Parallel crossing wires | Parallel crossing connections between the same visual pin pair on a canvas bundle into **one aggregate visual link** showing the summed rate; hover tooltip and Link Context Menu list the individual underlying wires (with per-wire disconnect). |
| **S4** | Inside-subgraph boundary view | External crossings render inside a subgraph as **draggable canvas-space Portal Cards** — one compact card per crossing external peer port (matching `ResourceSource`/`ResourceSink` aesthetics, auto-placed near connected inner nodes, movable with saved per-subgraph positions, supporting native wire dragging/deletion and double-click/`E` jump to peer). |
| **S5** | Parent-canvas wiring | **Smart parent-canvas wiring:** dragging a wire to/from a proxy pin — or dropping onto a **Subgraph Card body** (to reach internally-wired or hidden ports) — auto-connects on 1 matching inner port, or opens a compact **Port Chooser** popup on multiple matches. Deleting a bundled link removes all its underlying crossing wires in one undoable `CompositeCommand`. |
| **S6** | Crossing-wire waypoints | **Full per-canvas waypoints & draggable flow labels** on crossing/bundled links. Same-subgraph wires keep using `Connection::waypoints`; crossing visual links store their own per-canvas `{waypoints, label_waypoint_index}` keyed canonically by canvas scope + visual endpoints. |
| **S7** | Subgraph Card visuals | Customizable container card with user-overridable **accent color** and **icon** (auto-inferred from primary output resource → dominant machine → built-in subgraph glyph), density-aware summary (`Minimal` / `Default` / `Detailed`), and rolled-up worst-child health badge/border (`Error > Bottleneck > Warning > Muted`). |
| **S8** | Proxy pin constraints | **Smart pass-through:** double-clicking or right-clicking a **1:1** proxy pin opens the standard Pin Constraint Popover directly editing that real inner `Port` (with constraint glyphs shown on the proxy pin); a **1:N** proxy pin opens a compact list of its underlying inner ports with inline edit + jump buttons. |
| **S9** | Subgraph Mute (`M`) | **Inherited `Subgraph::muted` flag:** effective mute = `node.muted \|\| anyAncestorSubgraphMuted` (`FactoryGraph::isNodeEffectivelyMuted`). Preserves individual inner `node.muted` states across subgraph mute/unmute cycles. Ungrouping a muted subgraph bakes `muted = true` onto its direct children so solved flows never jump. |
| **S10** | Reparenting & moving | Context menu **`"Move to Subgraph..."` / `"Move to Parent"`** reusing wire-preserving `SetSubgraphMembershipCommand`, alongside standard Cut/Copy/Paste/`Ctrl+Shift+V`. No accidental canvas drop-into when rearranging cards near each other. |
| **S11** | Deletion & empty subgraphs | Pressing **`Delete`** on a selected Subgraph Card immediately deletes the subgraph and all descendant nodes, nested subgraphs, and wires as one undoable command (`Ctrl+Shift+G` is for Ungroup). Empty subgraphs stay alive and are never auto-deleted. |
| **S12** | `Ctrl+G` naming | **Silent creation** with a smart auto-name (primary output resource name, falling back to `"Subgraph N"`) — no automatic modal or text-input focus. Rename anytime via Inspector, context menu, or `F2`. |
| **S13** | Breadcrumbs & navigation | **Bottom Status Bar only** for the clickable breadcrumb path (`Root › Petrochem › Polyethylene`, plus muted indicator when inside a parent-muted subgraph; zero extra chrome inside the canvas tab). **Left-hand `E` / `Q`:** hover or select card + **`E`** (or `Enter` / `Double-click`) to step in; **`Q`** (or `Backspace` / `Alt+Up`) to step out to parent; **`Mouse4`/`Alt+Left`** and **`Mouse5`/`Alt+Right`** for browser-style per-tab Back/Forward history. |
| **S14** | Cross-scope Undo/Redo | **Silent in-place:** Undo/Redo stays in the current canvas without jumping scope (only stepping out to the nearest surviving ancestor if the currently viewed subgraph itself was deleted by the undo/redo). Explicit jumps (Explorer, Problems, `Go to Cause`, Portal jump) switch scope and focus the target. |
| **S15** | Inspector bulk edit | Selecting a Subgraph Card includes a collapsible **`"Inner Nodes Bulk Edit (N)"`** section reusing `BulkEdit` (allowing e.g. one-click tier upgrades across an entire collapsed subgraph), and multi-selecting Subgraph Cards (or mixed cards + nodes) expands them recursively into `BulkEdit`. |
| **S16** | `.fpp` persistence & startup | **Additive `.fpp` v2** (no version bump; existing v2 projects remain 100% loadable). Saves `subgraphs[]` (including per-subgraph cameras and portal positions), `nodes[].subgraph_id`, `crossing_waypoints[]`, `next_subgraph_id`, and `active_subgraph_id`. Reopening a `.fpp` project restores `active_subgraph_id` (falling back to `Root`). |

### Explicit Non-Goals
- **Instanced / linked subgraph templates** ("edit once, update all copies") — out of scope (`D-UI-12`, `S1`).
- **Subgraph-level LP constraints or scaling multipliers** — constraints live strictly on real internal `Port`s and `Node`s (`S1`, `S8`).
- **Live zoomed-out mini-schematic previews** drawn inside collapsed Subgraph Cards (`S7`).
- **Canvas drag-and-drop swallowing** of nodes onto Subgraph Cards (`S10`).
- **Explorer drag-and-drop reparenting** (may be considered later; not part of this milestone, `S10`).

---

## 1. Core Data Model (`src/core/graph/`)

### 1.1 `src/core/graph/Subgraph.h`

All core subgraph types are headless (zero ImGui or OpenGL dependencies, matching `Node.h`, `Port.h`, and `Connection.h`).

```cpp
#ifndef SUBGRAPH_H
#define SUBGRAPH_H

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/graph/GraphMath.h"

static constexpr uint64_t kRootSubgraphId = 0;

struct SubgraphCamera {
    Vec2 scroll{0.0f, 0.0f};
    float zoom = 1.0f;
    bool initialized = false; // false -> first entry runs fitView()
};

enum class SubgraphIconKind {
    Auto,     // Auto-infer: primary output resource -> dominant machine -> default glyph
    Resource, // Explicit Resource ID override
    Machine   // Explicit Machine ID override
};

struct SubgraphIconSpec {
    SubgraphIconKind kind = SubgraphIconKind::Auto;
    std::string id; // Empty when kind == Auto

    bool operator==(const SubgraphIconSpec&) const = default;
};

struct Subgraph {
    uint64_t id = 0;                  // Always >= 1 (0 is reserved for Root)
    std::string name;
    uint64_t parent_id = kRootSubgraphId; // 0 = Root canvas

    Vec2 position{0.0f, 0.0f};        // Card position in parent canvas coordinates
    Vec2 size{0.0f, 0.0f};            // Derived layout cache (never serialized)

    bool muted = false;               // Inherited mute flag (S9)
    bool hide_unwired_pins = false;   // Hide unwired internal recipe ports on card (S2)

    std::string accent_color;         // Preset key or "#RRGGBB"; empty = theme default (S7)
    SubgraphIconSpec icon;            // Auto or explicit Resource/Machine icon (S7)

    SubgraphCamera camera;            // Saved viewport scroll/zoom when inside this subgraph

    // Saved canvas positions of Boundary Portal Cards inside this subgraph,
    // keyed by external peer Port ID (S4).
    std::unordered_map<uint64_t, Vec2> portal_positions;
};

// Canonical endpoint key for per-canvas crossing/bundled link waypoints (S6).
enum class VisualEndpointKind : uint8_t {
    RealPort,          // Direct node's Port on this canvas (id = port_id)
    SubgraphProxyPin,  // Direct child Subgraph Card's proxy pin (id = child_subgraph_id, resource_key, is_output)
    BoundaryPortal     // Boundary Portal Card on this canvas (id = external_peer_port_id, is_output = !peerIsInput)
};

struct VisualEndpointKey {
    VisualEndpointKind kind = VisualEndpointKind::RealPort;
    uint64_t id = 0;           // port_id, child_subgraph_id, or external_peer_port_id
    std::string resource_key;  // Populated for SubgraphProxyPin; empty otherwise
    bool is_output = false;    // Visual pin direction on this canvas

    bool operator==(const VisualEndpointKey&) const = default;
};

struct CrossingWaypointKey {
    uint64_t canvas_subgraph_id = kRootSubgraphId;
    VisualEndpointKey from; // Always visual output endpoint
    VisualEndpointKey to;   // Always visual input endpoint

    bool operator==(const CrossingWaypointKey&) const = default;
};

struct CrossingWaypointData {
    std::vector<Vec2> waypoints;
    std::optional<size_t> label_waypoint_index;
};
```

*(Provide standard `std::hash<VisualEndpointKey>` and `std::hash<CrossingWaypointKey>` specializations in `Subgraph.h`.)*

### 1.2 `Node` Addition (`src/core/graph/Node.h`)

Add one field to `struct Node`:

```cpp
uint64_t subgraph_id = kRootSubgraphId; // 0 = Root canvas
```

- `Node::position` is always expressed in the canvas coordinate frame of `node.subgraph_id`.
- `Connection::waypoints` continues to store waypoints for **same-subgraph** connections (`fromNode.subgraph_id == toNode.subgraph_id`), expressed in that subgraph's canvas coordinate frame.

### 1.3 `FactoryGraph` Ownership & API (`src/core/graph/FactoryGraph.h/.cpp`)

`FactoryGraph` owns all `Subgraph` instances and crossing waypoints alongside nodes, ports, and connections:

- **Private storage:**
  - `std::vector<Subgraph> m_subgraphs;`
  - `std::unordered_map<uint64_t, size_t> m_subgraphIdToIndex;` ($O(1)$ lookup, swap-and-pop removal matching `m_nodes`)
  - `uint64_t m_nextSubgraphId = 1;` *(starts at `1` so `0` is always `kRootSubgraphId`)*
  - `std::unordered_map<CrossingWaypointKey, CrossingWaypointData> m_crossingWaypoints;`
  - `uint64_t m_activeSubgraphId = kRootSubgraphId;` *(persisted metadata for `.fpp` save/load; kept valid if the active subgraph is removed)*
- **Core subgraph CRUD:**
  - `uint64_t addSubgraph(std::string name, uint64_t parent_id = kRootSubgraphId, const Vec2& pos = {0, 0}, std::optional<uint64_t> preassigned_id = std::nullopt);`
  - `void restoreSubgraph(const Subgraph& subgraph);` *(advances `m_nextSubgraphId = std::max(m_nextSubgraphId, subgraph.id + 1)`)*
  - `bool removeSubgraph(uint64_t subgraph_id);` *(removes only the container record; callers reparent or delete children explicitly)*
  - `Subgraph* getSubgraph(uint64_t id);` / `const Subgraph* getSubgraph(uint64_t id) const;`
  - `const std::vector<Subgraph>& getSubgraphs() const;`
- **Property & layout mutations:**
  - `bool setNodeSubgraph(uint64_t node_id, uint64_t target_subgraph_id);` *(bumps `m_topologyGen`)*
  - `bool setSubgraphParent(uint64_t subgraph_id, uint64_t new_parent_id);` *(rejects cycles: fails if `new_parent_id == subgraph_id` or `isSubgraphDescendantOf(new_parent_id, subgraph_id)`; bumps `m_topologyGen`)*
  - `bool setSubgraphPosition(uint64_t subgraph_id, const Vec2& pos);` *(bumps `m_geometryGen`)*
  - `bool setSubgraphName(uint64_t subgraph_id, std::string name);` *(bumps `m_topologyGen`)*
  - `bool setSubgraphMuted(uint64_t subgraph_id, bool muted);` *(updates wire states & bumps `m_topologyGen`)*
  - `bool setSubgraphAccentColor(uint64_t subgraph_id, std::string color);` *(bumps `m_geometryGen`)*
  - `bool setSubgraphIcon(uint64_t subgraph_id, SubgraphIconSpec icon);` *(bumps `m_geometryGen`)*
  - `bool setSubgraphHideUnwiredPins(uint64_t subgraph_id, bool hide);` *(bumps `m_topologyGen`)*
  - `bool setSubgraphCamera(uint64_t subgraph_id, const SubgraphCamera& cam);` *(non-topology view state; does not bump `m_topologyGen`)*
  - `bool setSubgraphPortalPosition(uint64_t subgraph_id, uint64_t peer_port_id, const Vec2& pos);` *(bumps `m_geometryGen`)*
  - `bool eraseSubgraphPortalPosition(uint64_t subgraph_id, uint64_t peer_port_id);`
  - `const CrossingWaypointData* getCrossingWaypoints(const CrossingWaypointKey& key) const;`
  - `void setCrossingWaypoints(const CrossingWaypointKey& key, CrossingWaypointData data);` *(empty waypoints erases the entry; bumps `m_geometryGen`)*
  - `bool clearCrossingWaypoints(const CrossingWaypointKey& key);`
  - `void pruneOrphanedRoutingData();` *(removes `portal_positions` entries whose `peer_port_id` no longer crosses into that subgraph, and `m_crossingWaypoints` whose endpoints no longer exist on that canvas)*
- **Hierarchy & mute queries (all safe against malformed cycles via depth guard):**
  - `bool isSubgraphEffectivelyMuted(uint64_t subgraph_id) const;` *(walks `id → parent_id` up to `0`)*
  - `bool isNodeEffectivelyMuted(uint64_t node_id) const;` *(`node.muted || isSubgraphEffectivelyMuted(node.subgraph_id)`)*
  - `std::optional<uint64_t> getEffectiveMutingAncestor(uint64_t subgraph_id) const;` *(returns the nearest muted ancestor subgraph ID for status-bar/Inspector display)*
  - `bool isSubgraphDescendantOf(uint64_t candidate_id, uint64_t ancestor_id) const;` *(true if `candidate_id == ancestor_id` or `ancestor_id` is on its parent chain)*
  - `bool isNodeInSubgraphSubtree(uint64_t node_id, uint64_t subgraph_id) const;` *(true for all nodes when `subgraph_id == 0`)*
  - `std::vector<uint64_t> getSubgraphPath(uint64_t subgraph_id) const;` *(returns `[0, ..., subgraph_id]` ordered root-to-leaf)*
  - `std::string formatSubgraphPath(uint64_t subgraph_id, std::string_view sep = " / ") const;` *(empty string for Root; e.g. `"Petrochem / Polyethylene"`)*
  - `std::vector<uint64_t> collectSubgraphDescendantNodes(uint64_t subgraph_id) const;` *(deterministic sorted by `node.id`)*
  - `std::vector<uint64_t> collectSubgraphDescendantSubgraphs(uint64_t subgraph_id) const;` *(strict descendants, top-down order)*
  - `std::vector<uint64_t> getDirectChildNodes(uint64_t subgraph_id) const;`
  - `std::vector<uint64_t> getDirectChildSubgraphs(uint64_t subgraph_id) const;`

### 1.4 Structural Invariants
1. **Acyclic forest rooted at `0`:** Every `Subgraph` has `id >= 1`, unique across `m_subgraphs`, and its `parent_id` chain terminates at `0` in strictly fewer than `m_subgraphs.size() + 1` steps.
2. **Valid node membership:** Every `Node::subgraph_id` is either `0` or an existing `Subgraph::id`.
3. **Flat connections unaffected:** `Connection` references only real `Port::id`s; `addConnection` / `isValidConnection` never restrict connections based on `subgraph_id`.
4. **Empty subgraphs persist:** Removing the last node or child subgraph from a subgraph never auto-deletes the container (`S11`).
5. **Generation propagation:** Any mutation that changes membership, subgraph existence, subgraph name/mute/`hide_unwired_pins` increments `m_topologyGen`; any mutation that changes card position, portal position, or crossing waypoints increments `m_geometryGen`.

---

## 2. Solver Integration & Invariants (`FactorySolver` & `docs/solver.md`)

Subgraphs remain strictly transparent to the LP formulation (`S1`), with one small, clean extension for inherited subgraph muting (`S9`):

1. **`FactorySolver::isNodeActiveInSolver(const FactoryGraph& graph, const Node& node)` (`src/core/graph/FactorySolver.cpp:90`):**
   - Change `if (node.is_unresolved || node.muted) return false;` → `if (node.is_unresolved || graph.isNodeEffectivelyMuted(node.id)) return false;`.
   - Zero other changes inside `FactorySolver` (variables, components, `AUTO` resolution, stages 1–4, metrics, bottleneck attribution are completely untouched).
2. **`FactoryGraph::updateWireStates()` (`src/core/graph/FactoryGraph.cpp:737`):**
   - Change `if (fromNode->muted || toNode->muted || ...)` → `if (isNodeEffectivelyMuted(fromNode->id) || isNodeEffectivelyMuted(toNode->id) || ...)`.
3. **Other read sites switching from `node.muted` to `graph.isNodeEffectivelyMuted(node.id)`:**
   - `ScopedTotals.cpp` (`collectScopedActiveNodes`, `computeGroupBreakdownTooltip`)
   - `GraphDiagnostics.cpp` (`collectProblems`, `filterExplorerNodes` — explorer also marks `entry.muted = isNodeEffectivelyMuted`)
   - `FactoryNodeEditor.cpp` node card rendering alpha/border/status badge (while the single-node Inspector checkbox continues binding to `node.muted` directly and displays a `"Muted by parent '<Name>'"` note when an ancestor subgraph is muted).
   - `BulkEdit.cpp` (`any_unmuted`/`all_muted` checks on selected nodes).

### Mandatory Solver Invariants (Guarded by Automated Tests + Documented in `docs/solver.md`)
- **INV-SOLVE-1 (Grouping Invariance):** Solving graph $G$ before and after grouping any subset of nodes/subgraphs into an unmuted subgraph (including multi-level nesting) produces identical `rate`, `excess_rate`, `machine_count`, `crafts`, per-node metrics, and project totals.
- **INV-SOLVE-2 (Ungrouping Invariance):** Ungrouping any subgraph $S$ (when $S$ is muted, baking `muted = true` onto every direct child node and direct child subgraph of $S$) produces identical solver output before and after ungrouping.
- **INV-SOLVE-3 (Inherited Mute Equivalence):** Solving graph $G$ with subgraph $S$ muted (`S.muted == true`) produces identical results on all outside nodes/wires to solving a copy of $G$ with all descendant nodes of $S$ (and their wires) deleted.
- **INV-SOLVE-4 (Inner Mute Preservation):** Given node $n \in S$ with `n.muted == true` and sibling $m \in S$ with `m.muted == false`, muting $S$ and later unmuting $S$ leaves `n.muted == true` (still inactive) and `m.muted == false` (active again).

---

## 3. Pure Headless Canvas Projection & Handle Spaces

### 3.1 Non-Overlapping Handle Ranges (`src/common/IdUtils.h`)

To keep `imgui-node-editor` handles collision-free and stable across frames, solves, and edits, `IdUtils.h` reserves 8 disjoint `0x10000000`-sized ranges (268M handles per kind; safe on 64-bit platforms, using `uint64_t` → `uintptr_t` consistently):

| Handle Kind | Offset | Underlying Key | Stability |
|---|---|---|---|
| Real Node | `NODE_ID_OFFSET = 0x10000000u` | `Node::id` | Persistent |
| Real Pin | `PIN_ID_OFFSET = 0x20000000u` | `Port::id` | Persistent |
| Real Same-Subgraph Link | `LINK_ID_OFFSET = 0x30000000u` | `Connection::id` | Persistent |
| **Subgraph Card Node** | `SUBGRAPH_NODE_ID_OFFSET = 0x40000000u` | `Subgraph::id` | Persistent |
| **Subgraph Proxy Pin** | `SUBGRAPH_PIN_ID_OFFSET = 0x50000000u` | Interned handle for `(child_subgraph_id, is_output, resource_key)` | Stable per editor session |
| **Boundary Portal Node** | `PORTAL_NODE_ID_OFFSET = 0x60000000u` | External peer `Port::id` | Persistent (1 portal per external `Port::id` in a given canvas) |
| **Boundary Portal Pin** | `PORTAL_PIN_ID_OFFSET = 0x70000000u` | External peer `Port::id` | Persistent (1 pin per portal) |
| **Crossing / Bundled Visual Link** | `VISUAL_LINK_ID_OFFSET = 0x80000000u` | Interned handle for `CrossingWaypointKey` | Stable per editor session |

`IdUtils` provides `classifyNodeId(ed::NodeId)` (`RealNode`, `SubgraphCard`, `BoundaryPortal`, `Unknown`), `classifyPinId(ed::PinId)` (`RealPin`, `ProxyPin`, `PortalPin`, `Unknown`), and `classifyLinkId(ed::LinkId)` (`RealLink`, `VisualLink`, `Unknown`), along with exact `to*` / `from*` converters.

> **Why `peer_port_id` uniquely identifies a Portal Card & Pin:** A real `Port` is strictly either an Output port (so wires from it can only *enter* `activeSubgraphId` → incoming left portal) or an Input port (so wires to it can only *leave* `activeSubgraphId` → outgoing right portal). Thus each crossing external `Port::id` produces at most one Portal Card with one Portal Pin on any given canvas.

### 3.2 Headless Canvas View Engine (`src/core/graph/SubgraphView.{h,cpp}`)

A pure headless module computes the exact rendered items for any `activeSubgraphId` without touching ImGui or `imgui-node-editor`. `FactoryNodeEditor` caches this `SubgraphCanvasView` and rebuilds it **only** when `(topologyGen, geometryGen_for_portal_autolayout, solveGen, activeSubgraphId)` changes.

```cpp
struct ProxyPinView {
    uint64_t subgraph_id = 0;        // Direct child subgraph owning this proxy pin
    std::string resource_key;
    bool is_output = false;          // false = left input pin, true = right output pin

    double wired_rate = 0.0;         // Sum of active crossing wire rates touching this pin
    double unwired_rate = 0.0;       // Sum of active unwired inner port rates
    double excess_rate = 0.0;        // Sum of excess_rate across underlying output ports

    bool has_crossing_wires = false; // >= 1 crossing connection (any WireState)
    bool has_ok_crossing_wire = false;
    bool has_unwired_ports = false;  // >= 1 active unwired inner recipe port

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
    std::vector<uint64_t> crossing_connection_ids;
};

enum class SubgraphHealth {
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
    size_t total_nested_subgraphs = 0;   // Recursive count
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
```

### 3.3 Exact Multi-Level Projection Algorithm (`buildSubgraphCanvasView`)

Given `active = activeSubgraphId`:

1. **Ancestor lookup table ($O(|S|)$):** Precompute for every `Subgraph` $s$ its `direct_child_under_active`:
   - If `s == active` → `InActiveSelf`.
   - Else walk `cur = s` upward while `cur != 0`:
     - If `parent(cur) == active` → `UnderChildSubgraph(cur)` (this is the exact direct child Subgraph Card visible on `active`'s canvas!).
     - If `cur == active` → impossible (caught above).
   - If the walk reaches `0` without passing `active` → `External`.
   - For any `Node` $n$: project via `n.subgraph_id`:
     - `n.subgraph_id == active` → `DirectNode(n.id)`.
     - `UnderChildSubgraph(c)` → `ChildSubgraph(c)`.
     - `External` → `External`.

2. **Connection projection ($O(|E|)$):** For each `Connection c = (from_port → to_port)`:
   - Look up `fromProj` and `toProj` from endpoint nodes.
   - Skip if `(External, External)` or `(ChildSubgraph(X), ChildSubgraph(X))`.
   - If `(DirectNode, DirectNode)` → push `c.id` into `direct_connection_ids`.
   - Otherwise, map each side to a `VisualEndpointKey`:
     - `DirectNode` → `{RealPort, port.id, "", isOutput}`
     - `ChildSubgraph(X)` → `{SubgraphProxyPin, X, port.resource_key, isOutput}` (and record `c.id` + `port.id` on `X`'s `(isOutput, resource_key)` proxy pin bucket)
     - `External` → `{BoundaryPortal, port.id, "", !peerIsInput}` (and record `c.id` on `portals[port.id]`)
   - Group all non-direct visible connections by `CrossingWaypointKey{active, fromEndpoint, toEndpoint}` into `visual_links`.
   - Aggregate `total_rate` (sum over `WireState::OK` connections) and `aggregate_state` (`OK` > `INVALID` > `INACTIVE`).

3. **Unwired internal ports on `ChildSubgraph(X)` ($O(|V| + |P|)$):**
   - For each node $n$ projected to `ChildSubgraph(X)`:
     - Skip virtual terminals (`n.isVirtualTerminal()`): internal `ResourceSource`/`ResourceSink` nodes represent local sub-factory terminals and cannot accept external upstream/downstream wires (`ADD-10`), so they never sprout unwired proxy pins (if wired across the boundary, Step 2 already handles that wire!).
     - If `X.hide_unwired_pins` is `false` and `!n.is_unresolved`:
       - For each active port `p` on $n$ (`p.active && !p.resource_key.empty()`):
         - Check whether `p` has **any** `WireState::OK` connection (or, when $n$ is effectively muted, any connection at all whose endpoints have matching resources — preventing a muted subgraph from suddenly sprouting unwired pins for its internally-wired ports!).
         - If unwired, add `p.id` to `X`'s `(isOutput, p.resource_key)` proxy pin bucket as an unwired contributor (adding `p.rate` to `unwired_rate`).
   - **Important muted-card stability rule:** When `X.muted == true`, internal wires become `WireState::INACTIVE`, NOT unwired. Checking "has any connection attached to `p`" for unwired classification guarantees that muting a subgraph card keeps its exact same set of proxy pins (simply dimmed to muted styling) rather than mutating its pin list!

4. **Subgraph Card summary & health rollup:**
   - Walk each node $n$ belonging to `ChildSubgraph(X)`:
     - Count `total_recipe_nodes`, `total_virtual_terminals`, sum `machine_count` (for non-effectively-muted resolved recipe nodes).
     - Aggregate pack metrics using `NodeEvaluator::aggregateMetricTotals()` over active descendant node metrics, filtered to `MetricDisplayLocation::Totals`.
     - Compute worst health across non-effectively-muted descendants (`Error` for unresolved/blocked/eval error/formula error/invalid wire → `Bottleneck` for any bottlenecked port/machine goal → `Warning` for eval warning); if `X` itself is effectively muted or all descendants are effectively muted, mark `Muted` (errors on non-muted nodes still override).
     - Auto-icon resolution when `X.icon.kind == Auto`:
       1. Primary output resource: highest `wired_rate + unwired_rate` among `X.output_pins` (tie-break: first output pin alphabetically), yielding `{Resource, res_key}`.
       2. Else dominant machine: recipe machine key with highest summed `machine_count` inside `X` (tie-break: most recipe nodes, then alphabetical), yielding `{Machine, machine_key}`.
       3. Else `{Auto, ""}` → built-in vector subgraph glyph.

5. **Boundary Portal auto-placement ($O(|P_{\text{portal}}|)$):**
   - For each `BoundaryPortalView` on `active`:
     - If `activeSg.portal_positions.contains(peer_port_id)` → use saved position (`has_saved_position = true`).
     - Otherwise compute deterministic fallback position:
       - Collect canvas bounding boxes of all direct nodes and child subgraph cards connected to this portal on `active`.
       - Incoming portal (`is_incoming == true`): `x = minConnectedLeftX - kPortalAutoMarginX` (`220.0f`), `y = avgConnectedCenterY - kTerminalHeight * 0.5f`.
       - Outgoing portal (`is_incoming == false`): `x = maxConnectedRightX + kPortalAutoMarginX - portalWidth`, `y = avgConnectedCenterY - kTerminalHeight * 0.5f`.
       - Sort auto-placed incoming portals by `(y, peer_port_id)` and resolve vertical overlap with minimum stride `kTerminalHeight + 10.0f` (`40.0f`); repeat independently for auto-placed outgoing portals.
     - Peer label formatting: compute lowest common ancestor `lca` of `active` and `peer_subgraph_id`; show relative path from `lca` to `peer_node.name` (e.g. `"Miner A"` if in parent/same branch, `"Smelting / Miner A"` if inside a sibling subgraph).

---

## 4. Subgraph Card & Portal Card Visual Design (`NodeLayout.h`, `Theme.h`, `VectorIcons.h`)

### 4.1 Theme Tokens (`src/editor/Theme.h/.cpp`)

Add subgraph and portal tokens to `ThemePalette` (tuned for both VS Code Dark+ and Light+):
- `subgraphBg`, `subgraphHeaderBg`, `subgraphBorder`, `subgraphStackedBorder` (subtle offset shadow/double-frame cue distinguishing containers from leaf recipe cards)
- `portalBg`, `portalBorder`, `portalIncomingAccent`, `portalOutgoingAccent`
- Curated **8-color Accent Palette** (`kSubgraphAccentPresets[]`): Default (Theme Accent), Blue, Teal, Green, Amber, Orange, Rose, Purple — stored as short preset keys (`"blue"`, `"teal"`, …) or custom `"#RRGGBB"` hex so switching Dark+ ↔ Light+ adapts luminance automatically!

### 4.2 Deterministic Subgraph Card Layout (`computeSubgraphCardLayout` in `NodeLayout.h/.cpp`)

Matches the 3-column + optional header/footer architecture of `computeNodeLayout()`, strictly in DPI-independent canvas units:

- **Visual container cue:** Soft 2 px stacked-card offset edge along the bottom/right (or crisp left/top 3 px colored accent bar in the header) + small vector folder/layers badge in the header corner so Subgraph Cards are recognizable even at `< 0.35` zoom!
- **Header (always shown on Subgraph Cards, even in `Minimal` density, since the subgraph's name is its identity):**
  - `[Accent tint bar] [Subgraph Icon (18px)] [Subgraph Name] [Optional Health Dot / MUTED pill]`
- **3-Column Body:**
  - **Left column:** Input `ProxyPinView` rows (reusing `computePinRowGeometry()` — opaque-safe 1.5 px framed resource icons, outer sockets, 2 px status accent strips, vector `T`/`L`/`P`/`!` glyphs, and Detailed resource names!).
    - Socket shapes for proxy pins:
      - Wired only → `FilledCircle`
      - Unwired only → `HollowDiamond` (input) / `HollowCircle` (output), with outside floating rate pill on canvas overlay channel!
      - Mixed (both wired crossing AND unwired inner port of same resource) → `FilledCircle` socket + outside floating pill `+<unwired_rate>` in rose (input) / emerald (output) so remaining unwired flow stays visible!
      - Wired output with `excess_rate > 1e-4` → `DoubleRingCircle` + amber outside `+<excess_rate>` pill!
  - **Middle column:**
    - `Minimal`: Compact member & machine badge (`12n · 48m`, or `(Empty)` if 0 nodes) + 28 px subgraph icon if no pins or wide enough.
    - `Default`: Subgraph icon (`32 px`, matching recipe machine icon scale!) + bold tabular total machine count (`48.0` or `(Empty)`) + subtle `12 nodes` (+ `· 2 sub` when nested) subtitle + top 1–2 primary `totals` metrics (e.g. `1.24 MW`).
    - `Detailed`: Same middle column + full-width footer listing all `totals`-display metrics (matching `node_view` footer band styling).
  - **Right column:** Output `ProxyPinView` rows.
- **Zoom LOD parity (`REV-5` / `REV-8`):**
  - `< 0.45`: hide outside floating proxy pin rate pills (hover shows full tooltip).
  - `< 0.15`: simplified silhouette (accent fill + icon + name/count + border).

### 4.3 Boundary Portal Card Layout (`computePortalCardLayout`)

Reuses `NodeLayoutMetrics::kTerminalHeight` (`30.0f`) so Portal Cards feel native alongside `ResourceSource` / `ResourceSink` terminals (`ADD-10`), while staying visually distinct:
- Distinct **dashed border** + portal arrow glyph (`→[` incoming / `]→` outgoing) in `portalIncomingAccent` / `portalOutgoingAccent`.
- Layout: `[Portal Glyph] [Resource Icon] [Peer Label (truncated)]` with a single outer socket (`out` right for incoming left portals; `in` left for outgoing right portals).
- Hover tooltip: full peer path (`Root › Smelting › Miner A`), resource name, total crossing rate, wire count, and hint `"Double-click or press E to jump to peer"`.

---

## 5. Cross-Boundary Wiring, Port Chooser & Proxy Pin Popovers

### 5.1 Compatible-Pin & Card-Body Dimming (`ADD-6` Extension)

When `ed::GetActiveCreatePin()` is active (dragging a wire from `dragPin` of resource `R`, direction `dragIsInput`):
- **On visible `SubgraphCard`s:**
  - Every `ProxyPinView` matching `(R, opposite direction)` renders at `100%` alpha with the glowing compatible ring.
  - Incompatible proxy pins dim to `0.25` alpha.
  - **Card-body compatibility check:** If the subgraph contains **any** active non-effectively-muted inner port matching `(R, opposite direction)` (including already internally-wired ports or hidden unwired ports!), the Subgraph Card itself stays at `100%` alpha with a subtle `pinCompatGlow` border highlight — signaling that you can drop the wire directly onto the card body (`S5`)!
  - Subgraph Cards with zero compatible inner ports dim to `0.55` alpha (matching regular nodes).
- **On visible `BoundaryPortal`s:**
  - Portal pin matching `(R, opposite direction)` stays `100%` + glow (valid if `isValidConnection(from, to)` holds); otherwise dims to `0.25` / `0.55`.

### 5.2 Complete Wiring Interaction Matrix (`QueryNewLink` & `QueryNewNode`)

Let `collectCompatibleInnerPorts(graph, subgraph_id, resource_key, wantInput, excludePortId)` return all active, non-unresolved, non-effectively-muted ports in `subgraph_id`'s subtree matching `(resource_key, wantInput)` (sorted: unwired ports first, then by relative path + node name).

| Drag Source | Drop Target | Behavior |
|---|---|---|
| `RealPin` | `ProxyPin` (compatible resource & opposite dir) | Filter `compatible` inner ports of that child subgraph. If 1 match → `AddConnectionCommand` immediately (if not duplicate). If >1 → open **Port Chooser Popup** (`S5`). |
| `RealPin` | **Subgraph Card Body** (releasing wire over card rect when not snapped to a pin) | Same as above using `collectCompatibleInnerPorts` for `(dragRes, !dragIsInput)`! If 0 matches → reject with brief visual feedback. If 1 → connect immediately. If >1 → open **Port Chooser Popup**. |
| `ProxyPin` | `RealPin` | Symmetric to `RealPin → ProxyPin`. |
| `ProxyPin A` | `ProxyPin B` (two sibling Subgraph Cards) | Collect compatible ports in `A` (`listA`) and `B` (`listB`). If `|listA| == 1 && |listB| == 1` → connect immediately. Otherwise open **Two-Step / Dual Port Chooser Popup** (pick source in `A`, pick target in `B`). |
| `PortalPin` (`peer_port_id`) | `RealPin` (`inner_port_id`) | 100% unambiguous: `AddConnectionCommand(peer_port_id, inner_port_id)` (ordered out → in). |
| `PortalPin` (`peer_port_id`) | `ProxyPin` / `Subgraph Card Body` | Same as `RealPin → ProxyPin` using `peer_port_id` as the real endpoint! |
| `ProxyPin` | **Empty Canvas** (normal drag) | Opens Recipe Picker filtered for `(resource_key, !isOutput)`. On recipe pick: places new node in current canvas, then connects to the proxy pin's inner port (auto if 1, Port Chooser if >1 — combined into one atomic undoable command). |
| `ProxyPin` | **Empty Canvas** (`Shift+Drag`, `ADD-10`) | Creates `ResourceSource` (from input proxy pin) or `ResourceSink` (from output proxy pin) on current canvas and connects to the inner port (auto if 1, Port Chooser if >1) + opens its rate popover. |

> **Library hook for Card-Body Wire Drops:** `imgui-node-editor`'s `QueryNewNode(&pinId)` fires whenever a wire drag is released without snapping to a pin. In `FactoryNodeEditor::handleUserInteractions()`, before treating `QueryNewNode` as an empty-canvas drop, hit-test the canvas release position against visible `SubgraphCard` bounding rects (quadtree lookup). If the release lands inside a `SubgraphCard`, route to the Card-Body drop handler above instead of opening the Recipe Picker! Zero `imgui-node-editor` core changes needed for card-body drops (plus while dragging, hovering a compatible `SubgraphCard` draws a crisp `"+ Connect into <Subgraph Name>"` cursor hint!).

### 5.3 Port Chooser Popup (`##SubgraphPortChooser`)

Compact keyboard-navigable popup opened at cursor when >1 compatible inner ports exist:
- Header: `"Connect <Resource> into <Subgraph Name>"` (or `"from <Subgraph Name>"`).
- Optional search filter box (shown automatically if > 8 candidate ports).
- Rows sorted **unwired first**, then natural-sorted by relative path:
  - `[Machine/Terminal Icon] [RelPath / Node Name]   [Unwired badge OR current rate]`
  - Already-connected port to the same drag source is shown disabled with `(Connected)` tag.
- Footer quick-action when ≥ 2 unwired candidate ports exist: **`"Connect All Unwired (K)"`** (executes a single `CompositeCommand` of `AddConnectionCommand`s).
- Keyboard: `Up`/`Down`/`Enter`/`Esc`.

### 5.4 Proxy Pin Constraint Popover (`S8`)

Triggered by **double-clicking** or **right-clicking** a `ProxyPin` on a Subgraph Card:
- **1:1 Proxy Pin (`underlying_port_ids.size() == 1`):**
  - Opens the **exact existing `openPinConstraintPopover(realPortId, screenPos)`** directly targeting that real `Port`! All existing `MathInput`, `Auto`/`Limit`/`Target`/`Push`, bottleneck attribution, and `"Clear Constraint"` controls work identically, plus a subtle header line showing the inner node name (`"In: Polyethylene / Cracker"`) and a `"Go to Node"` button.
- **1:N Proxy Pin (`underlying_port_ids.size() > 1`):**
  - Opens a compact multi-port popover listing each `port_id` in `underlying_port_ids`:
    - `[Node Name (RelPath)] [Rate] [Inline MathInput constraint + Mode badge] [Jump button]`
    - Editing any row commits a standard `SetPortConstraintCommand(port_id, ...)` immediately on `Enter` / focus loss.
  - Also includes `"Disconnect Crossing Wires (N)"` when crossing wires exist on this proxy pin.

### 5.5 Link Context Menu & Deletion on Bundled / Crossing Links

- **`Delete` or `Alt+Click` on a `VisualLink`:**
  - Deletes every `conn_id` in `visualLink.connection_ids` (single `RemoveConnectionCommand` if size == 1, single `CompositeCommand("Disconnect N crossing wires")` if size > 1) plus clears the visual link's `CrossingWaypointKey` entry (restored on undo!).
- **Right-click Link Context Menu on a `VisualLink`:**
  - Waypoint actions: `"Add Waypoint Here"`, `"Clear All Waypoints"` (identical UX to `ADD-7`, operating on `m_crossingWaypoints[key]`).
  - If `connection_ids.size() == 1`: `"Delete Link"`.
  - If `connection_ids.size() > 1`: `"Delete All N Links"` + a collapsible/inline list of individual underlying wires (`"<FromNode> → <ToNode> (<rate>)"`) with a per-wire disconnect button and `"Jump to <Peer>"` action!
- **Deleting a Boundary Portal Card (`Delete`):**
  - Removes all crossing connections in `portal.connection_ids` + the saved portal position in one undoable `CompositeCommand("Disconnect Portal: <Peer>")`.

---

## 6. Creation, Membership, Deletion, Copy/Paste & Undo/Redo

### 6.1 Smart Auto-Naming on `Ctrl+G` (`S12`)

When creating a subgraph via `Ctrl+G`:
1. Inspect all nodes in the grouped subtree: find net outputs leaving the grouped set (crossing wires out + active unwired recipe outputs).
2. If there is a unique highest-rate output resource (`rate > 1e-9`) or a single output resource across the set, propose its resource display name (e.g., `"Polyethylene"`).
3. Otherwise fall back to `"Subgraph 1"`, `"Subgraph 2"`, … (smallest positive integer not used among siblings in `parent_id`).
4. Creation executes silently — no modal or automatic text-input focus (`S12`). User can rename anytime via `F2` (focuses inline rename in Inspector or quick rename popover), Inspector Name field, or Subgraph Card Context Menu → `"Rename..."`.

### 6.2 Coordinate & Waypoint Re-Basing Rules

- **Group (`Ctrl+G`) of selected `nodeIds` + `childSubgraphIds` inside `parent_id`:**
  1. Compute axis-aligned bounding box `B` of all selected nodes and selected child Subgraph Cards in `parent_id`'s canvas coordinates (using current `position` and layout `size`).
  2. Center `C = (B.min + B.max) * 0.5`.
  3. Place the new `Subgraph` card at `newSg.position = C - newCardSize * 0.5` (snapped if grid snap active).
  4. Move every selected node `n` into `newSg.id` with `n.position -= C`, and every selected child subgraph `s` into `newSg.id` with `s.parent_id = newSg.id`, `s.position -= C`.
  5. For every internal `Connection` whose both endpoints moved together into `newSg.id` (from `parent_id`): translate `conn.waypoints` by `-C`!
  6. For every `CrossingWaypointData` on `parent_id` whose both endpoints were direct children moved together into `newSg.id`: migrate its entry into `newSg.id` with waypoints translated by `-C`.
  7. Any previously same-subgraph connection that *now crosses* `newSg`'s boundary clears its flat `Connection::waypoints` (snapshotted inside `GroupSubgraphCommand` so `Ctrl+Z` restores them verbatim!).
  8. Select the new Subgraph Card on `parent_id`'s canvas.

- **Ungroup (`Ctrl+Shift+G`) of selected `Subgraph S` (with `parent = S.parent_id`):**
  1. Compute bounding-box center `C_inner` of all direct child nodes and direct child subgraphs of `S` (or `(0, 0)` if `S` is empty).
  2. Target center in `parent`: `C_target = S.position + S.size * 0.5`. Delta `D = C_target - C_inner`.
  3. Move every direct child node `n` to `n.subgraph_id = parent`, `n.position += D`.
  4. Move every direct child subgraph `c` to `c.parent_id = parent`, `c.position += D`.
  5. **Mute bake (`S9`, `INV-SOLVE-2`):** If `S.muted == true`, set `muted = true` on every direct child node and direct child subgraph of `S` (recording previous mute flags for exact undo!).
  6. Translate `Connection::waypoints` by `+D` for all connections whose both endpoints were direct children of `S`, and migrate internal `CrossingWaypointData` on canvas `S` (between direct children of `S`) to canvas `parent` translated by `+D`.
  7. Remove `S` (and any crossing waypoints referencing `S` on `parent` or portals inside `S`, all snapshotted for exact undo).
  8. Select all newly ungrouped direct children on `parent`'s canvas so the user can immediately drag the cluster as a unit if it overlaps neighbors.

- **Move to Subgraph / Move to Parent (`SetSubgraphMembershipCommand`, `S10`):**
  - **Context Menu:** Right-clicking selected node(s) and/or Subgraph Card(s) shows:
    - `"Move to Parent (<ParentName>)"` (shown whenever `activeSubgraphId != Root`)
    - `"Move to Subgraph ▸"` submenu listing valid target subgraphs (indented tree; excluding `activeSubgraphId`, any selected subgraph itself, and any descendant of a selected subgraph to prevent cycles!).
  - Places moved items cleanly without overlapping existing items in the target subgraph (to the right of target's existing bounding box + `60 px`, or centered at `(0, 0)` if target is empty), translating relative positions & internal waypoints together as a group while preserving 100% of connections!
  - Note on muted target/source: moving a node preserves its own `node.muted` flag (inheriting the new parent's mute state automatically via `isNodeEffectivelyMuted`).

### 6.3 Undo/Redo Commands (`src/services/UndoRedoSystem.{h,cpp}`)

All subgraph operations are full symmetric `Command`s with headless undo/redo tests:

| Command | `CommandFlags` `{solve, rebuild}` | Snapshot / Exact Undo |
|---|---|---|
| `CreateSubgraphCommand` | `{false, true}` | Stores created `Subgraph`; undo removes it; redo restores exact ID |
| `GroupSubgraphCommand` | `{false, true}` | Stores new `Subgraph`, moved nodes/subgraphs old positions, affected `Connection` old waypoints, migrated `CrossingWaypointData` |
| `UngroupSubgraphCommand` | `{false, true}` | Stores removed `Subgraph` (incl. camera, portals, muted), direct children old positions & old `muted` flags, migrated/removed waypoints |
| `SetSubgraphMembershipCommand` | `{true, true}` | *(solve=true in case source/target mute differs)* Stores each moved item's `(oldParent, oldPos)` and `(newParent, newPos)` plus affected waypoints |
| `DeleteSubgraphCommand` | `{true, true}` | Snapshots full deleted subtree (`std::vector<Subgraph>`, `std::vector<Node>`, `std::vector<Port>`, `std::vector<Connection>`, removed `CrossingWaypointData`) in exact restoration order |
| `MoveSubgraphCommand` | `{false, true}` | `(subgraphId, oldPos, newPos)` — also integrated into `buildMoveNodesWithWaypointsCommand()` so dragging a multi-selection of nodes + Subgraph Cards + Portals co-translates both `Connection::waypoints` and `CrossingWaypointData` in one `CompositeCommand`! |
| `MovePortalCommand` | `{false, true}` | `(subgraphId, peerPortId, oldSavedPosOptional, newPos)` |
| `RenameSubgraphCommand` | `{false, false}` | `(subgraphId, oldName, newName)` |
| `SetSubgraphStyleCommand` | `{false, true}` | Accent color, `SubgraphIconSpec`, and/or `hide_unwired_pins` (`needsRebuild=true` when `hide_unwired_pins` changes card size) |
| `ToggleSubgraphMutedCommand` | `{true, false}` | `(subgraphId, oldMuted, newMuted)` — `M` on mixed node + subgraph selection builds one `CompositeCommand` |
| `SetCrossingWaypointsCommand` | `{false, false}` | `(CrossingWaypointKey, oldDataOptional, newDataOptional)` — covers add/move/remove/clear crossing waypoints |

### 6.4 Recursive Copy / Cut / Paste / Duplicate (`CopyBuffer.h`, `PasteCommand`)

Extend `CopyBuffer` to hold subgraph hierarchy cleanly:
- `std::unordered_map<uint64_t, Subgraph> subgraphs;` *(copied subgraph records, including nested descendants, styles, `hide_unwired_pins`, `muted`, and `portal_positions`)*
- `std::unordered_set<uint64_t> rootCopiedSubgraphIds;` *(top-level selected Subgraph Cards being copied)*
- `std::unordered_set<uint64_t> rootCopiedNodeIds;` *(top-level selected direct Nodes being copied)*
- `std::vector<std::pair<CrossingWaypointKey, CrossingWaypointData>> crossingWaypoints;` *(internal crossing waypoints inside copied subgraphs or between copied top-level items)*
- On **`copy()`**:
  - For each selected direct node: copy node, ports, touching connections (as today), mark in `rootCopiedNodeIds`.
  - For each selected Subgraph Card `S`: recursively collect `S`, all descendant subgraphs, all descendant nodes, their ports, all touching connections, and all internal `CrossingWaypointData` whose canvas & endpoints lie within the copied set!
- On **`cut()`**:
  - Calls `copy()`, then executes one `CompositeCommand("Cut Selection")` containing `RemoveNodeCommand` for `rootCopiedNodeIds` and `DeleteSubgraphCommand` for `rootCopiedSubgraphIds`.
- On **`paste(targetSubgraphId, mapExternalConnections)`**:
  - Computes centroid of top-level copied items (`rootCopiedNodeIds` + `rootCopiedSubgraphIds`) and translates ONLY top-level items by `pasteAnchor - centroid` into `targetSubgraphId` (inner nodes inside copied subgraphs keep their exact relative coordinates inside their copied subgraph!).
  - Allocates fresh IDs for every copied subgraph, node, port, and connection via `oldToNewSubgraphMap`, `oldToNewNodeMap`, `oldToNewPortMap`.
  - Remaps `Subgraph::parent_id`, `Node::subgraph_id`, `Subgraph::portal_positions` keys (for internal portals or mapped external portals), and `CrossingWaypointKey` IDs!
  - Preserves `Ctrl+Shift+V` (`mapExternalConnections == true`) for same-project pasting.
  - Selects the newly pasted top-level nodes and Subgraph Cards on `targetSubgraphId`.

### 6.5 Silent Cross-Scope Undo/Redo Safety (`S14`)

- Executing `undo()` or `redo()` **never** changes `m_activeSubgraphId` automatically, *except* when the currently viewed `m_activeSubgraphId` no longer exists in `m_graph` (e.g., undoing `GroupSubgraphCommand` / `CreateSubgraphCommand` or redoing `UngroupSubgraphCommand` / `DeleteSubgraphCommand` while inside that subgraph).
- To handle that cleanly, `FactoryNodeEditor` maintains `m_activeSubgraphAncestorFallback` (the breadcrumb chain `[0, ..., active]`). After any undo/redo, if `m_activeSubgraphId != 0 && !m_graph->getSubgraph(m_activeSubgraphId)`, walk backward along the fallback chain to the nearest surviving ancestor (guaranteed to reach `0 = Root`), call `ed::ResetTransientState()`, and restore that ancestor's saved camera.

---

## 7. Navigation, History Stack, Breadcrumbs & Shortcuts

### 7.1 Navigation State & Back/Forward History (`S13`)

Owned per `FactoryNodeEditor`:
- `uint64_t m_activeSubgraphId = kRootSubgraphId;`
- `SubgraphCamera m_rootCamera;` *(synced with `.fpp` top-level `"camera"`)*
- `SubgraphNavHistory`:
  ```cpp
  struct SubgraphNavHistory {
      static constexpr size_t kMaxEntries = 64;
      std::vector<uint64_t> entries{kRootSubgraphId};
      size_t cursor = 0;

      void push(uint64_t subgraphId);           // No-op if == entries[cursor]; truncates forward entries; caps size
      bool canGoBack(const FactoryGraph& g) const;
      bool canGoForward(const FactoryGraph& g) const;
      std::optional<uint64_t> goBack(const FactoryGraph& g);    // Skips deleted subgraphs
      std::optional<uint64_t> goForward(const FactoryGraph& g); // Skips deleted subgraphs
      void reset(uint64_t initialId = kRootSubgraphId);
  };
  ```

### 7.2 Scope Transition Protocol (`enterSubgraph(targetId, recordHistory = true)`)

Every scope switch (step in, step out, breadcrumb click, history back/forward, portal jump, Explorer/Problems jump) goes through one deterministic method:
1. If `targetId == m_activeSubgraphId` → no-op.
2. Validate `targetId == 0 || m_graph->getSubgraph(targetId) != nullptr`.
3. `commitPendingEdits()` (commits any active inline math / param edit before switching!).
4. Save current camera via `ed::GetViewState(&scroll, &zoom)` into `m_rootCamera` (if leaving `0`) or `m_graph->setSubgraphCamera(m_activeSubgraphId, ...)`.
5. Update `m_activeSubgraphId = targetId` and `m_graph->setActiveSubgraphId(targetId)`.
6. If `recordHistory`, call `m_navHistory.push(targetId)`.
7. Clear editor selection (`m_selectedNodeIds`, `m_selectedSubgraphIds`, `m_selectedPortalIds`, `m_selectedLinkIds`), cancel any pending popups/inline edits, and call **`ed::ResetTransientState()`** (zero leaked hover, drag, marquee, or flow animations across canvases!).
8. Mark `m_quadtreeNeedsRebuild = true`, `m_connectionBoundsDirty = true`, invalidate `SubgraphCanvasView` cache and `TotalsScope::Subgraph` cache (`++m_scopeGen`).
9. Restore target camera: if target's `SubgraphCamera::initialized` is true → `ed::SetViewState(scroll, zoom)`; else defer `fitView(/*force=*/true)` on next draw (and mark `initialized = true`).

### 7.3 Bottom Status Bar Breadcrumb (`S13`)

Rendered in the existing Status Bar breadcrumb slot (`src/app/Application.cpp:745-754`) — **zero extra chrome inside the canvas tab**:
- Displays clickable path segments separated by subtle chevron glyphs: `Root › Petrochem › Polyethylene`.
- Clicking any ancestor segment calls `activeEd->enterSubgraph(segId)`.
- Current (rightmost) segment renders in `pal.textPrimary` (bold/active); ancestors render in `pal.textMuted` with hover highlight.
- If the path exceeds max pixel width (deep nesting on narrow windows), collapses middle ancestors into a clickable `…` dropdown menu (`Root › … › Cracker › Polyethylene`).
- When the current subgraph is effectively muted (either `sg.muted` or a muted ancestor), shows a compact subtle `[MUTED]` pill next to the breadcrumb with tooltip `"Muted by '<Ancestor Name>' (press M on card to unmute)"`.

### 7.4 Unified Subgraph Shortcuts (Added to `Help → Keyboard Shortcuts`, `Ctrl+/`)

All canvas shortcuts require `canvasFocused && !io.WantTextInput && !isRecipePickerOpen() && !anyModalOpen`:

| Action | Shortcut / Mouse Trigger | Notes |
|---|---|---|
| **Group Selection** | `Ctrl+G` | Groups selected nodes & child subgraphs silently with smart auto-name (`S12`) |
| **Ungroup Subgraph** | `Ctrl+Shift+G` | Dissolves selected Subgraph Card(s) one level into parent canvas |
| **Step In** | Hover Subgraph Card + **`E`**, or select single Subgraph Card + **`E` / `Enter`**, or **Double-click** Subgraph Card | `!io.KeyCtrl && !io.KeyAlt`; hover takes priority over selection (`S13`) |
| **Jump to External Peer** | Hover Boundary Portal Card + **`E`**, or **Double-click** Portal Card | Jumps to peer node's subgraph, focuses & selects peer node, pushes to history |
| **Step Out (Up to Parent)** | **`Q`**, **`Backspace`**, **`Alt+Up`**, or click parent in Status Bar breadcrumb | `!io.KeyCtrl` so `Ctrl+Q` stays Quit; `Alt+Up` ignored by `Alt`-tap grid snap |
| **Navigate Back** | **`Mouse4`** (`ImGuiMouseButton(3)`) or **`Alt+Left`** | Walks `SubgraphNavHistory` backward (works anywhere in active project window when `!WantTextInput`) |
| **Navigate Forward** | **`Mouse5`** (`ImGuiMouseButton(4)`) or **`Alt+Right`** | Walks `SubgraphNavHistory` forward |
| **Rename Subgraph** | **`F2`** (with single Subgraph Card selected) | Focuses Inspector Name input (or opens inline rename popup if Inspector is hidden) |
| **Mute / Unmute Subgraph** | **`M`** (with Subgraph Card(s) selected) | Toggles `Subgraph::muted` (`S9`); works seamlessly on mixed node + subgraph selections |
| **Delete Subgraph** | **`Delete`** (with Subgraph Card(s) selected) | Immediately deletes subgraph + entire subtree & wires (undoable, `S11`) |

---

## 8. Workbench Panel Integration

### 8.1 Inspector (`drawInspectorPanel`)

- **Single Subgraph Card selected:**
  1. **Header:** Subgraph icon + editable `Name` text input (commits `RenameSubgraphCommand` on `Enter` / deactivate) + Mute button (`M`) + `Step Into (E)` & `Ungroup (Ctrl+Shift+G)` action buttons.
  2. **Appearance & Boundary Options (collapsible, default closed or compact row):**
     - **Accent Color:** 8 theme-safe preset swatch buttons + Reset (`Default`).
     - **Icon:** `Auto` button + clipped Resource/Machine icon picker override (`SubgraphIconSpec`).
     - **Checkbox:** `"Hide unwired pins"` (`Subgraph::hide_unwired_pins`, `S2`).
  3. **Summary:** Recursive counts (`N nodes · M subgraphs · X machines`), health summary, and `totals`-display pack metrics.
  4. **Boundary Ports (collapsible, default open):**
     - Lists all `input_pins` and `output_pins` of the selected Subgraph Card; each row expands or lists its `underlying_port_ids` with inline `MathInput` constraint editing (`SetPortConstraintCommand`), mode selector, rate/excess badge, and `"Go to Node"` jump button.
  5. **Inner Nodes Bulk Edit (`N`) (collapsible, default closed, `S15`):**
     - Collects all recursive descendant `Recipe` nodes (`collectSubgraphDescendantNodes`), computes `computeSharedInspectorData(graph, descendantIds)` (generation-cached!), and renders the exact existing `BulkEdit` UI (common machine change, shared parameter edits, mute controls) so upgrading e.g. an entire collapsed GTNH sub-factory from `HV` → `EV` takes one click and one undo entry!
- **Multi-selection including Subgraph Card(s) (multiple cards or mixed cards + nodes):**
  - Shows selection summary (`"2 subgraphs, 3 nodes selected (31 total nodes)"`), quick `Mute All / Unmute All`, `Group (Ctrl+G)`, and expands all selected Subgraph Cards recursively into `BulkEdit` (`S15`)!
- **Single Boundary Portal Card selected:**
  - Shows external peer node name, full subgraph path, resource icon/rate, list of crossing wires inside this subgraph, and a prominent `"Go to Peer Node (E)"` button.
- **Single Inner Node inside a parent-muted subgraph:**
  - Shows a subtle info banner `"Effectively muted by parent subgraph '<Name>'"` with a clickable `"Go to '<Name>'"` link while keeping the node's own `Muted (M)` checkbox editable (`S9`).

### 8.2 Totals & Balance + Pack Custom Panels (`ScopedTotals.h/.cpp`, `REV-3`)

- **Enable the `Subgraph` button** in `drawTotalsScopeBar()`:
  - When `m_activeSubgraphId == kRootSubgraphId`: either show `"Subgraph"` disabled with tooltip `"Step into a subgraph to view subgraph totals"` (or alias `Project` clearly).
  - When `m_activeSubgraphId != kRootSubgraphId`: enabled and labeled `"Subgraph"` (with tooltip showing current subgraph name); calls `computeScopedTotals(..., TotalsScope::Subgraph, ..., collectSubgraphDescendantNodes(m_activeSubgraphId))`.
  - Note: `computeResourceBalance()` in `ScopedTotals.cpp:398-520` **already** classifies crossing wires into/out of `scopedNodeIdSet` as Net Inputs and Net Outputs!
- **Selection scope (`TotalsScope::Selection`):**
  - Expand `m_selectedNodeIds` + recursive `collectSubgraphDescendantNodes(sgId)` for every `sgId` in `m_selectedSubgraphIds` (deduplicated) before passing to `computeScopedTotals()`.
  - `CachedScopedPanel` adds `uint64_t activeSubgraphId` to its cache key so switching subgraphs invalidates `TotalsScope::Subgraph` cleanly in $O(1)$.
- Clicking a resource row in `Resource I/O Balance` / `Group Breakdown` selects matching nodes if they live in the active subgraph, or jumps to the first contributing node's subgraph on double-click!

### 8.3 Graph Explorer (`GraphDiagnostics.h`, `drawGraphExplorerPanel`)

- Replace the flat `Root (N)` list with a **collapsible recursive hierarchy tree** (`Root (total) > Petrochem (12) > Polyethylene (5) > [nodes...]`), generation-cached on `(topologyGen, solveGen, query)`.
- Each subgraph tree node displays:
  - Accent color dot / subgraph icon, name, recursive node count, rolled-up health status dot, and subtle highlight if it is the currently active scope (`m_activeSubgraphId`).
  - **Single-click** subgraph row: if it's visible on the current canvas, focus/select its card; otherwise navigate to its parent and focus its card.
  - **Double-click** subgraph row: `enterSubgraph(sgId)` directly!
  - **Click** any node row: if `node.subgraph_id != m_activeSubgraphId`, call `enterSubgraph(node.subgraph_id)` first, then `focusNode(node.id, /*zoomToFit=*/doubleClicked)`.
- **Search filter (`Ctrl+F`):** Matches multi-token query against subgraph names, node names, recipe/machine names, and port resources. When a query is active, branches containing matches auto-expand and empty non-matching branches hide; pressing `Enter` jumps straight to the first matched node or subgraph!

### 8.4 Problems & Bottleneck Attribution (`GraphDiagnostics.h/.cpp`)

- Add `uint64_t subgraph_id = kRootSubgraphId;` and `std::string subgraph_path;` to `GraphProblem`.
- Rows whose target lives inside a subgraph display a muted path prefix (e.g. `Petrochem / Cracker`).
- Clicking any Problem row or **`Go to Cause`** calls `focusNode(nodeId)` / `focusConnection(connId)`, which automatically checks `targetNode.subgraph_id != m_activeSubgraphId` → `enterSubgraph(targetNode.subgraph_id)` before centering the camera and selecting the target!

---

## 9. `.fpp` v2 Additive JSON Schema & Load Validation (`S16`)

`ProjectIO::kFormatVersion` remains **`2`**. All new fields are optional so existing v2 files load with zero warnings and existing golden tests pass untouched.

### 9.1 JSON Layout

Top-level `.fpp` object (in `ProjectIo.cpp`):
- Existing `"format_version": 2`, `"camera": {"scroll": [x, y], "zoom": z}` (Root camera), `"graph_data": {...}`, `"timestamp"`.
- New optional field in `"graph_data"` (keeps `FactoryGraph::serialize()` self-contained for headless round-trip tests!):

```json
{
  "format_version": 2,
  "camera": { "scroll": [0.0, 0.0], "zoom": 1.0 },
  "graph_data": {
    "game": { "id": "...", "name": "...", "data_version": "..." },
    "rate_unit": "m",
    "display_precision": "auto",
    "active_subgraph_id": 2,
    "next_subgraph_id": 3,
    "subgraphs": [
      {
        "id": 1,
        "name": "Petrochem",
        "parent_id": 0,
        "pos": [420.0, 180.0],
        "muted": false,
        "hide_unwired_pins": false,
        "accent_color": "teal",
        "icon": { "kind": "resource", "id": "polyethylene" },
        "camera": { "scroll": [-120.0, -40.0], "zoom": 0.9 },
        "portal_positions": {
          "42": [-260.0, 12.0]
        }
      }
    ],
    "nodes": [
      {
        "id": 7,
        "subgraph_id": 1,
        "name": "Chemical Reactor",
        "recipe": "...",
        "machine": "...",
        "pos": [0.0, 0.0],
        "ports": { "in:0": 14, "out:0": 15 },
        "port_constraints": {}
      }
    ],
    "connections": [ ... ],
    "crossing_waypoints": [
      {
        "canvas": 0,
        "from": { "kind": "port", "id": 42 },
        "to": { "kind": "proxy", "id": 1, "resource": "crude_oil", "output": false },
        "waypoints": [[210.0, 90.0]],
        "label_waypoint": 0
      }
    ],
    "preferred_machines": [ ... ],
    "next_node_id": 10,
    "next_port_id": 24,
    "next_connection_id": 12
  }
}
```

Serialization cleanliness rules (omitting defaults so root-only projects have minimal diff):
- Omit `"subgraphs"`, `"crossing_waypoints"`, `"next_subgraph_id"`, `"active_subgraph_id"` when `m_subgraphs.empty()`.
- Omit `"subgraph_id"` on `nodes[]` entries when `node.subgraph_id == 0`.
- Omit `"muted"`, `"hide_unwired_pins"`, `"accent_color"`, `"icon"`, `"camera"`, `"portal_positions"` on a `subgraphs[]` entry when at their default/empty values.
- For `ProjectIO::saveProject`: before calling `factoryGraph.serialize()`, `FactoryNodeEditor::save()` syncs the active canvas's live `ed::GetViewState` into either `m_rootCamera` (saved as top-level `"camera"`) or `m_graph->setSubgraphCamera(m_activeSubgraphId, ...)`, ensuring the top-level `"camera"` always saves **Root's** camera even when saving from inside a subgraph!

### 9.2 Defensive Deserialization & Load Recovery

1. **Subgraph ID validation:** Reject/skip entries with missing or `0` ID or duplicate IDs (emit `m_loadWarnings` entry). Advance `m_nextSubgraphId = std::max(m_nextSubgraphId, sg.id + 1)`.
2. **Orphan `parent_id`:** If `sg.parent_id != 0` does not exist in loaded subgraphs, re-parent to `0` (`Root`) and append a load warning.
3. **Cycle detection in `parent_id`:** Run 3-color DFS across loaded subgraphs. If a cycle is detected, break the cycle edge by re-parenting the offending subgraph to `0` (`Root`) and append a clear load warning.
4. **Orphan `node.subgraph_id`:** If a node references a non-existent `subgraph_id`, assign `node.subgraph_id = 0` (`Root`) and append a load warning.
5. **Non-finite coordinates:** Sanitize non-finite `pos`, `camera.scroll`/`zoom`, `portal_positions`, and `crossing_waypoints` to safe defaults (matching existing node/waypoint load behavior).
6. **Dangling `active_subgraph_id`:** If not `0` and not found in loaded subgraphs, reset to `0` (`Root`).
7. **Post-load pruning:** Call `pruneOrphanedRoutingData()` after all nodes, subgraphs, and connections are deserialized.

---

## 10. Performance, Culling & Caching

- **Cached `SubgraphCanvasView`:** Rebuilt only when `(m_graph->getTopologyGen(), m_graph->getGeometryGen(), m_solveGen, m_activeSubgraphId)` changes — zero graph scans per frame while panning/zooming.
- **Spatial Quadtree (`m_nodeQuadtree`):** Indexes all 3 visible canvas box types (`DirectNode`, `SubgraphCard`, `BoundaryPortal`) using tagged `ed::NodeId` handles (or `(CanvasNodeKind, id)`), keeping viewport culling $O(\log V + K_{\text{vis}})$ even in 1,000-node subgraphs!
- **Link AABB Culling & `showFlow` LOD (`REV-8`):** `m_cachedConnectionBounds` includes both `direct_connection_ids` and `visual_links`, so `showFlow` (`Z`) works identically across Subgraph Cards and Boundary Portals with full zoom LOD and viewport culling.
- **ScopedTotals / Explorer / BulkEdit caches:** Keyed on `(topologyGen, solveGen, globalsRevision, selectionGen, activeSubgraphId)` — zero per-frame recomputation.

---

## 11. Test Plan & Verification Matrix

Following `AGENTS.md` Hard Rule 3 and Definition of Done, every core invariant and workflow gets automated headless tests (zero GLFW window required for core tests, plus UI/lifecycle coverage in `test_application.cpp`):

| Suite | File | Coverage |
|---|---|---|
| **Core Model & Hierarchy** | `tests/test_subgraphs.cpp` *(new)* | CRUD, nested parent chains, cycle rejection (`setSubgraphParent` & load recovery), orphan healing, empty subgraph survival, `isNodeEffectivelyMuted`, `formatSubgraphPath`, `collectSubgraphDescendantNodes` |
| **Solver Invariance & Mute** | `tests/test_factory_solver.cpp` | `INV-SOLVE-1` (grouping invariance across simple, cyclic, multi-goal, byproduct, and nested graphs), `INV-SOLVE-2` (ungrouping muted & unmuted subgraphs), `INV-SOLVE-3` (subgraph mute == subtree deletion), `INV-SOLVE-4` (inner mute preservation across subgraph mute/unmute) |
| **Boundary Projection & Portals** | `tests/test_subgraphs.cpp` | Proxy pin derivation (crossing + unwired + `hide_unwired_pins`), muted card pin stability, parallel link bundling & rate summation, multi-level nesting (`Root > A > B` crossings and sibling `A ↔ B` crossings), virtual terminal non-leakage on unwired proxy pins, deterministic portal auto-placement & de-overlap, peer relative label formatting |
| **Card Layout & Dimming** | `tests/test_subgraphs.cpp` | `computeSubgraphCardLayout` across `Minimal`/`Default`/`Detailed`, `computePortalCardLayout`, auto-icon priority, rolled-up health priority, card-body compatible-pin detection |
| **Undo/Redo & Clipboard** | `tests/test_undo_redo_system.cpp` | Symmetry & exact ID/position/waypoint/mute restoration for `CreateSubgraph`, `GroupSubgraph`, `UngroupSubgraph` (incl. mute bake), `SetSubgraphMembership`, `DeleteSubgraph`, `MoveSubgraph` + waypoint co-translation, `MovePortal`, `RenameSubgraph`, `SetSubgraphStyle`, `ToggleSubgraphMuted`, `SetCrossingWaypoints`, recursive `PasteCommand` (with and without `mapExternalConnections`) |
| **Persistence & Goldens** | `tests/test_golden.cpp` | `.fpp` v2 round-trip with nested subgraphs, cameras, portal positions, crossing waypoints, accent color, icon spec, `hide_unwired_pins`, `muted`, `active_subgraph_id`; backward-compatibility load of existing v2 fixtures without subgraphs; corrupted cycle/orphan recovery |
| **Navigation History** | `tests/test_subgraphs.cpp` | `SubgraphNavHistory` push/back/forward, forward truncation, skipping deleted subgraphs, silent undo/redo ancestor fallback when active subgraph disappears |
| **Workbench Integration** | `tests/test_subgraphs.cpp`, `tests/test_application.cpp` | `TotalsScope::Subgraph` & recursive `Selection` expansion (`ScopedTotals`), `BulkEdit` expansion over subgraph descendants, hierarchical `GraphExplorer` filtering, `Problems` subgraph path prefix, Status Bar breadcrumb + `E`/`Q`/`Mouse4`/`Mouse5` navigation smoke tests |

---

## 12. Sequential Implementation Split (Tasks S.1 – S.6)

Following Roadmap Decision **D1** (strictly sequential, each task builds cleanly with zero warnings, passes 100% `ctest`, and keeps the app usable):

```mermaid
flowchart TD
    S1["S.1 Core Subgraph Model, Inherited Mute, Solver Invariance & .fpp v2 Persistence"]
    S2["S.2 Headless SubgraphView Projection, IdUtils Handles, Card/Portal Layout & Undo Commands"]
    S3["S.3 Canvas Rendering (Subgraph Cards, Boundary Portals, Bundled Links, Crossing Waypoints)"]
    S4["S.4 Parent-Canvas Wiring (Port Chooser, Card-Body Drops, Proxy Pin Popovers, Group/Ungroup/Move/Delete)"]
    S5["S.5 Navigation (E/Q, Mouse4/5 History, Status Bar Breadcrumbs, Cameras, Silent Cross-Scope Undo)"]
    S6["S.6 Workbench Integration (Inspector + Inner BulkEdit, Subgraph Totals, Explorer Tree, Problems, Clipboard, Shortcuts & Docs)"]

    S1 --> S2 --> S3 --> S4 --> S5 --> S6
```

| Task | Scope & Deliverables | Recommended Model |
|---|---|---|
| **S.1 — Core Model, Solver & `.fpp` v2** | `Subgraph.h`, `Node::subgraph_id`, `FactoryGraph` subgraph CRUD + hierarchy/mute helpers + crossing waypoints + `pruneOrphanedRoutingData()`, `isNodeEffectivelyMuted` in `FactorySolver` / `updateWireStates` / `ScopedTotals` / `GraphDiagnostics`, `.fpp` v2 serialize/deserialize with cycle/orphan recovery, `docs/solver.md` update, solver invariance + mute + golden round-trip tests. | **Orchestrator (Neon)** |
| **S.2 — Headless Projection, Handles & Commands** | `IdUtils.h` disjoint handle ranges + classifiers, `SubgraphView.{h,cpp}` (`buildSubgraphCanvasView`, proxy pin derivation, link bundling, portal auto-placement, health/icon rollup), `computeSubgraphCardLayout` / `computePortalCardLayout`, `SubgraphNavHistory`, and all headless subgraph Undo/Redo commands + recursive `CopyBuffer`/`PasteCommand` + full unit tests. | **Orchestrator (Neon)** |
| **S.3 — Canvas Rendering & Crossing Waypoints** | Theme tokens & 8-color accent palette (`Theme.*`), rendering Subgraph Cards (`Minimal`/`Default`/`Detailed` + zoom LOD + outside pills), Boundary Portal Cards, bundled/crossing visual links (with flow labels, `showFlow` LOD, AABB culling, quadtree indexing), and full interactive per-canvas crossing waypoint editing + co-translation on multi-drag. | **Orchestrator (Neon)** |
| **S.4 — Cross-Boundary Wiring & Graph Actions** | Extended `ADD-6` compatible-pin & card-body dimming, `RealPin`/`ProxyPin`/`CardBody`/`PortalPin` wiring + empty-canvas Recipe Picker & `Shift+Drag`, Port Chooser Popup, Proxy Pin 1:1 & 1:N Constraint Popovers, Bundled Link Context Menu (per-wire disconnect), `Ctrl+G` (smart auto-name), `Ctrl+Shift+G` (Ungroup), `"New Subgraph"`, `"Move to Subgraph..."` / `"Move to Parent"`, `Delete`, and `M` (Mute). | **Orchestrator (Neon)** |
| **S.5 — Navigation, History & Breadcrumbs** | `enterSubgraph()` lifecycle (`ResetTransientState()`, per-subgraph camera save/restore, first-entry auto-fit), `E`/`Q`/`Enter`/`Backspace`/`Alt+Up` + `Mouse4`/`Mouse5` (`Alt+Left`/`Alt+Right`) Back/Forward history, portal double-click/`E` jump, Bottom Status Bar clickable breadcrumb + muted pill, silent cross-scope undo/redo with ancestor fallback, and `ProjectIO` active-subgraph + Root camera sync. | **Orchestrator (Neon)** |
| **S.6 — Workbench Panels, Polish & Docs** | Subgraph Card Inspector (metadata, color/icon pickers, Boundary Ports table, collapsible `Inner Nodes Bulk Edit (N)` + multi-select expansion), `TotalsScope::Subgraph` + recursive `Selection` totals, collapsible hierarchical Graph Explorer with cross-scope search/jump, Problems subgraph prefixes + `Go to Cause` cross-scope jump, `F2` rename, `Help → Keyboard Shortcuts` update, `docs/CHANGELOG.md` entry, and final end-to-end verification. | **Orchestrator (Neon)** |
