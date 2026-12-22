# Auto-Layout & Production Generator — Design Specification

**Status:** Approved design specification (Step 7a, aligned via design interview).  
**Roadmap:** Step 7 (`docs/ROADMAP.md` §4, Decision D11) → drives **Step 7b** (`feat/auto-layout`) and **Step 7c** (`feat/generate`) for **`v0.14-alpha`**.  
**Inputs:** `docs/ROADMAP.md`, `docs/design/gamedata-v4-spec.md`, `docs/solver.md`, `docs/design/ui-decisions.md`, `docs/design/subgraphs.md`, `src/core/graph/{FactoryGraph,FactorySolver,NodeLayout,WireGeometry,SubgraphView}.*`, `src/core/data/{GameDataV4,NodeEvaluator,RecipeSearchIndex}.*`, `src/services/UndoRedoSystem.*`, `src/editor/factory_planner/FactoryNodeEditor.*`.

This document specifies:
1. **Part 1 — Auto-Layout (`GraphLayout`):** A deterministic, headless, Sugiyama-style layered layout engine for production graphs that consumes real deterministic node sizes (`computeNodeLayout` / `computeSubgraphCardLayout` / `computePortalCardLayout`) and exact pin Y coordinates, handles production cycles and disconnected components, generates clean link waypoints compatible with all three link styles (`Bezier`, `Straight`, `RightAngle`), and operates cleanly on both **selections** and **whole canvases** (including Root canvases and nested Subgraphs).
2. **Part 2 — Production Generator (`ProductionGenerator` + Dockable Generator Panel):** An OR-Tools GLOP linear-programming factory synthesizer over GameData v4 packages that scales to 50k–200k recipes via bidirectional pruning, supports raw and ready-intermediate inputs with caps/0-disables, objective presets with lexicographic tie-breaking plus optional advanced weights, alternate recipes, byproducts and catalytic cycles, actionable 3-tier infeasibility diagnostics, an interactive pan/zoom preview with direct node blacklisting and a dedicated recent-blacklist manager tab, and undoable placement (flat or wrapped as a Subgraph, with optional cursor ghost stamp).
3. **Complexity Analysis, Test Strategy, and Sequential Implementation Split (7b / 7c).**

---

## 0. Executive Summary & Locked Decisions

### Auto-Layout Decisions (`L1`–`L7`)

| ID | Topic | Locked Decision |
|---|---|---|
| **L1** | Headless & canvas-projected | `GraphLayout` (`src/core/graph/GraphLayout.{h,cpp}`) has zero ImGui/GL/OR-Tools dependencies and operates over the active canvas's `SubgraphCanvasView` (direct `Node`s, child `Subgraph` cards, `BoundaryPortal`s, direct `Connection`s, and crossing `VisualLinkView`s), as well as freshly synthesized `FactoryGraph`s from Generate. |
| **L2** | Real node sizes & exact pin anchors | Consumes exact dimensions, `kOutsideLabelGutter`, and per-pin `PinRowGeometry::socketCenter.y` from `NodeLayout` at the current `NodeDensity`. Both crossing reduction and vertical coordinate assignment are port-aware so single-wire chains align horizontally pin-to-pin. |
| **L3** | Factory-aware cycle handling | Tarjan SCC decomposition followed by domain-weighted Eades–Lin–Smyth greedy Feedback Arc Set (weighted by solved flow and source→sink distance) so recycling/catalyst return loops are reversed rather than the main forward production chain. Self-loops are routed explicitly above/below their node. |
| **L4** | Compact layer assignment | Gansner–Koutsofios–North–Vo (1993) **Network Simplex** minimizes total weighted edge span (and therefore dummy nodes and crossings). Boundary Portals inside subgraphs pin to left/right canvas borders; virtual `ResourceSource`/`ResourceSink` terminals float tightly adjacent to their consumers/producers. |
| **L5** | Style-agnostic waypoints | Long-span wires (through dummy corridors), feedback return loops, and self-loops emit minimal simplified waypoints (typically 2 waypoints per bypass/return with `|laneY - pinY| >= 28 px`) verified against `WireGeometry.cpp` to render cleanly with zero hairpins and zero node-body overlaps in **all three styles** (`Bezier`, `Straight`, `RightAngle`). Adjacent-layer `RightAngle` channels add 1 channel-track waypoint only when vertical risers would otherwise collide. |
| **L6** | Selection vs. whole canvas | When $\ge 2$ items are selected, Auto-Arrange moves **only** the selected items, uses unselected neighbors as directional & Y-barycenter anchors, centers on the selection's pre-layout centroid with minimal non-overlapping displacement against unselected AABBs (never moving unselected items), and commits everything in one undoable `CompositeCommand`. |
| **L7** | Determinism & undo symmetry | All tie-breaks use canonical IDs and pre-layout reading order; repeated runs on the same input produce bit-identical coordinates and waypoints. One `Ctrl+Z` restores every node, subgraph card, portal, connection waypoint, crossing waypoint, and `label_waypoint_index`. |

### Production Generator Decisions (`G1`–`G11`)

| ID | Topic | Locked Decision |
|---|---|---|
| **G1** | Dockable workbench panel | Generator lives in a dedicated dockable workbench panel (`View > Generator`, per-tab state following `m_activeEditor`), never a blocking modal. |
| **G2** | Auto-available raw inputs + ready intermediates | **Auto Raw Resources** is ON by default: all natural raw resources of the pack are available unlimited until the user caps one or sets it to `0` (disable). Used raw inputs appear automatically in the Inputs list. Users can add **any ready intermediate resource** (with optional limit or unlimited) at any time, and toggle **`Strict: Listed Inputs Only`** for pure whitelist mode. |
| **G3** | Objective presets + lexicographic polish + advanced weights | Primary Objective selector (`Minimize Raw Inputs` [default], `Minimize Machines`, `Minimize Nodes`, `Minimize <Pack Linear Metric>` e.g. Power/EU/t/Pollution, `Minimize Byproducts`, `Custom Weights`) backed by a continuous LP feasibility/warm-start phase + discrete MILP simplification (`G11`) + post-MILP GLOP polish pass so casual users never need to tune weights. A collapsed **`Advanced Weights & Solver`** section exposes MILP overrides, multi-objective weights, fluid/item kind normalization, and optional per-resource cost weights. |
| **G4** | Interactive pan/zoom preview | Dedicated interactive 2D graph preview embedded inside the Generator panel (drawn via `ImDrawList` from `NodeLayout` + `WireGeometry`), keeping the main canvas completely untouched until placement. Includes a **`Summary`** tab (Inputs, Outputs, Byproducts, Machines BOM, Pack Metrics via `computeScopedTotals()`). |
| **G5** | Direct node blacklisting & recent-blacklist tab | Clicking/right-clicking any node in the interactive preview lets the user **Disable (Blacklist) Recipe**, **Disable Machine**, or **Disable/Cap Input (`0`)** and immediately regenerate (with `Auto-Regenerate` toggle + inline `[Undo]` banner). A dedicated **`Blacklist (N)`** tab lists recently blacklisted recipes, machines, and disabled inputs in **reverse chronological order** (most recent at top) with 1-click **Restore**, **Undo Last**, and **Clear All**. |
| **G6** | Placement: Wrap as Subgraph + Cursor Ghost Stamp | Togglable **`Wrap as Subgraph`** option (ON = inserts the generated line inside a new smart-named Subgraph card with auto-derived proxy pins; OFF = inserts flat nodes into `activeSubgraphId`), paired with an optional **`Stamp with Cursor`** toggle (translucent ghost following the canvas cursor; click to stamp, `Esc`/right-click to cancel; OFF = immediate placement in free space). Single undoable command. |
| **G7** | 50k–200k GTNH scalability | Lazy cached `CatalogIncidenceIndex` + bidirectional reachability pruning (Backward BFS stopping at unlimited auto-raws + Kahn forward Horn-clause filter + bounded byproduct recycling/disposal pass) reduces 200k GTNH recipes to a ~100–3,000-recipe cone in milliseconds. Heavy solves run off-thread with atomic cancellation so the 60 fps UI never stalls. |
| **G8** | Full GameData v4 fidelity | Consumes `NodeEvaluator::evaluateNode()`, `EntityVisibility` (`visible_if`/`recipe_visible_if`), project globals, pack `recipe_picker.filters`, `extra_ports`, `chance`, `catalyst`, `PerMachine`/`PerCraft` linear metrics, and optional generator-wide default parameter overrides (e.g. GTNH `voltage_tier`, Satisfactory `clock`). Zero new GameData v4 schema keys required. |
| **G9** | WYSIWYG `FactorySolver` guarantee | Every generated preview graph is verified against `FactorySolver::solve()` before display. Whenever parallel alternate branches create degrees of freedom where `FactorySolver`'s Stage 2b machine minimization differs from Generator's objective (e.g., Minimize Power), minimal rollback-safe `LIMIT`/`PUSH` constraints are pinned so the pasted graph solves identically in the main editor. |
| **G10** | Actionable 3-tier infeasibility reporting | Failures diagnose *why* via (1) pre-LP structural reachability trace, (2) elastic relaxation LP (exact input shortfall, max-achievable `%` saturation, or strict byproduct blocker), and (3) dual-based conflict summary — presenting 1-click fix buttons (`Re-enable Recipe`, `Enable Resource`, `Raise Limit`, `Generate Max Achievable`, `Allow Excess`). |
| **G11** | Discrete Simplicity & Node-Count MILP | Eliminates continuous-LP node fragmentation (`0.1`-machine splits and duplicate-machine ties) via an OR-Tools MILP layer (`SCIP` → `CBC` → `HIGHS` → LP fallback, `1.5 s` budget, `0.2%` relative gap) plus a post-MILP GLOP fixed-support polish pass. Adds **`Minimize Nodes`**, upgrades **`Minimize Machines`** to discrete built machines (without a fractional Stage 1 lock), adds a **`Simplicity Tolerance`** slider (default **`5%`**, range `0%–25%`, scale-invariant node weight $\lambda = 4.0$) for continuous objectives with Advanced power-user overrides, and displays honest **`R recipes · B built (E eff.)`** status readouts. |

---

## 1. Part 1 — Auto-Layout (`GraphLayout`)

### 1.1 Architecture & Subgraph-Aware Canvas Projection

`GraphLayout` lives in `src/core/graph/GraphLayout.h` / `GraphLayout.cpp` as part of the headless core library (zero ImGui, GLFW, OpenGL, or OR-Tools dependencies).

Rather than mutating `FactoryGraph::getNodes()` blindly (which would break inside nested Subgraphs or ignore Subgraph Cards and Boundary Portals), Auto-Layout projects the active canvas (`SubgraphCanvasView`, built by `buildSubgraphCanvasView()`) into a unified abstract **`LayoutGraph`**:

```cpp
enum class LayoutItemKind : uint8_t {
    RealNode,       // Direct Node on activeSubgraphId (Recipe or ResourceSource/ResourceSink)
    SubgraphCard,   // Direct child Subgraph card on activeSubgraphId
    BoundaryPortal  // Incoming or outgoing Boundary Portal card (activeSubgraphId != 0)
};

struct LayoutItemKey {
    LayoutItemKind kind = LayoutItemKind::RealNode;
    uint64_t id = 0; // Node::id, Subgraph::id, or peer_port_id
    bool operator==(const LayoutItemKey&) const = default;
};

struct LayoutEdgeKey {
    bool is_crossing = false;
    uint64_t connection_id = 0;           // Valid when !is_crossing
    CrossingWaypointKey crossing_key{};   // Valid when is_crossing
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
};
```

```cpp
struct AutoLayoutOptions {
    NodeDensity density = NodeDensity::Default;
    LinkStyle link_style = LinkStyle::Bezier;
    bool snap_to_grid = false;
    float grid_snap_size = 16.0f;

    float base_layer_gap = 76.0f;         // Min horizontal gap between adjacent layers
    float node_gap_y = 32.0f;             // Min vertical gap between real nodes in a layer
    float dummy_height = 18.0f;           // Corridor height reserved for a long-edge dummy
    float node_to_dummy_gap_y = 20.0f;    // Vertical clearance between node and routing lane
    float dummy_gap_y = 14.0f;            // Vertical spacing between adjacent parallel lanes
    float track_spacing_x = 14.0f;        // Horizontal channel spacing between vertical risers
    float component_gap_y = 64.0f;        // Vertical gap between disconnected components
    float max_channel_extra_x = 220.0f;   // Cap so extreme fan-outs stay visually compact
    bool preserve_centroid = true;        // Keep layout centered on pre-layout bbox centroid
};

struct AutoLayoutResult {
    std::vector<std::pair<LayoutItemKey, Vec2>> item_positions;
    std::vector<std::pair<LayoutEdgeKey, std::vector<Vec2>>> edge_waypoints;
    Rect bounding_box{};
    size_t reversed_edge_count = 0;
    size_t final_crossing_count = 0;
    size_t layer_count = 0;
};
```

**Public entry points:**
- `AutoLayoutResult computeCanvasAutoLayout(const FactoryGraph& graph, const FactorySolver* solver, uint64_t activeSubgraphId, std::span<const LayoutItemKey> selectedItems, const AutoLayoutOptions& options = {});`
  - If `selectedItems.size() >= 2`, runs in **Selection Mode**; otherwise lays out the **entire active canvas**.
- `AutoLayoutResult computeGraphAutoLayout(const FactoryGraph& graph, const FactorySolver* solver, const AutoLayoutOptions& options = {});`
  - Convenience wrapper for Root-level flat graphs (used directly by **Generate** on its synthesized preview graph with `preserve_centroid = false`, anchored cleanly at `(0, 0)`).

### 1.2 Real Node Sizes, Pin Anchors & Outside Label Gutters

Because `computeNodeLayout()`, `computeSubgraphCardLayout()`, and `computePortalCardLayout()` (`src/core/graph/NodeLayout.h`) are pure, headless, and DPI-independent (`D-UI-14`):
1. **Box size:** Computed directly for every canvas item at `options.density` using the graph's cached `NodeEval` and constraint glyph presence (`hasInputGlyph`, `hasOutputGlyph`).
2. **Exact pin Y coordinates:** For every incident edge on a `RealNode`, `SubgraphCard`, or `BoundaryPortal`, look up the matching `inputPinRects[k]` or `outputPinRects[k]` and compute `computePinRowGeometry(...).socketCenter.y`.
3. **Outside label gutters:** Using `resolvePinVisualState()` / `resolveProxyPinVisualState()`, set `has_left_outside_label = true` if any left pin has `show_outside_label == true` (unconnected import or bottlenecked wired input), and `has_right_outside_label = true` if any right pin has `show_outside_label == true` (unconnected export, wired `+excess`, or bottlenecked wired output). During Stage 4 X-placement, adjacent layers automatically reserve `NodeLayoutMetrics::kOutsideLabelGutter` (`72 px`) on sides that carry floating labels so outside rate pills never collide with neighboring nodes.

### 1.3 Sugiyama Pipeline Overview

```mermaid
flowchart LR
    P["0. Project Canvas & Split WCCs (bundle wires, extract self-loops)"] --> S1["1. Cycle Handling (Tarjan SCC + Weighted ELS FAS)"]
    S1 --> S2["2. Layer Assignment (Network Simplex + Portals + Dummies)"]
    S2 --> S3["3. Crossing Reduction (Port Barycenter + Fenwick + Transpose)"]
    S3 --> S4["4. Coordinates (Pin-Aligned Brandes-Köpf + Channels)"]
    S4 --> S5["5. Waypoints & Packing (Corridors, Loops & WCC Pack)"]
```

#### Step 0 — Component Splitting, Parallel Bundling & Self-Loop Extraction
1. Partition movable items $V_S$ into weakly connected components $C_1, \dots, C_m$ over internal edges $E_S$.
2. Sort components deterministically by their pre-layout bounding-box Y centroid (tie-breaking by minimum `(kind, id)`), preserving the user's top-to-bottom organization across independent production lines.
3. Extract **self-loops** (`from_node == to_node`) into `comp.self_loops` for dedicated Step 5 routing (self-loops appear in real factories, e.g., Factorio Kovarex enrichment or GTNH autocatalytic loops).
4. Collapse parallel directed wires between the same ordered pair `(u, v)` into one `DiEdge` carrying `wire_indices[]`, `total_flow`, and `weight = wire_indices.size()`. This guarantees all parallel wires between two nodes always travel in the same direction (never reversing one wire of a pair while keeping the other forward).

#### Step 1 — Cycle Handling (Tarjan SCC + Domain-Weighted Greedy FAS)
A naive DFS back-edge reversal frequently reverses the main forward production spine instead of the catalyst/byproduct return edge. We prevent this using factory-flow directionality:

1. **Tarjan's Strongly Connected Components** ($O(V + E)$):
   - Every edge whose endpoints lie in different SCCs is strictly acyclic and is **never** reversed.
2. **Boundary-Distance Polarity inside each nontrivial SCC $K$ ($|K| > 1$):**
   - Run unweighted forward BFS from **source seeds** (nodes in $C$ with `is_source_affinity`, `in_degree == 0`, or external incoming edges from unselected items with `anchor.x < selCenter.x`) to compute $d_{\text{src}}(v)$.
   - Run unweighted backward BFS from **sink seeds** (nodes in $C$ with `is_sink_affinity`, `out_degree == 0`, or external outgoing edges to unselected items with `anchor.x > selCenter.x`) to compute $d_{\text{snk}}(v)$.
   - Score each intra-SCC edge $e = (u \to v)$ with a positive forward affinity weight:
     $$w_{\text{fwd}}(e) = \text{wireCount}(e) \cdot \left(1.0 + 0.5 \cdot \log_{10}\!\left(1 + \text{flow}_e\right) + 0.5 \cdot \mathbb{I}\!\left[d_{\text{src}}(u) < d_{\text{src}}(v)\right] + 0.5 \cdot \mathbb{I}\!\left[d_{\text{snk}}(u) > d_{\text{snk}}(v)\right]\right)$$
3. **Eades–Lin–Smyth (1993) Weighted Greedy FAS on $K$:**
   - Maintain left sequence $s_1$ and right sequence $s_2$ over active vertices of $K$:
     - While $K$ is non-empty:
       1. Repeatedly remove any vertex with active out-degree 0 and prepend to $s_2$.
       2. Repeatedly remove any vertex with active in-degree 0 and append to $s_1$.
       3. If active vertices remain, choose $v \in K$ maximizing $\sum_{e \in \text{out}(v)} w_{\text{fwd}}(e) - \sum_{e \in \text{in}(v)} w_{\text{fwd}}(e)$ (tie-break: smaller $d_{\text{src}}(v)$, then smaller `(kind, id)`), remove $v$, and append to $s_1$.
   - Form linear order $\pi = s_1 \cdot s_2$. Every edge $e = (u \to v)$ with $\pi(u) > \pi(v)$ is marked **`reversed = true`** and replaced by temporary edge $(v \to u)$ for Steps 2–4.
   - If reversing $(u \to v)$ creates an anti-parallel pair with an existing forward edge $(v \to u)$ (a direct 2-cycle), keep them as distinct `DiEdge` records (`is_reversed == false` vs `true`) so they can be routed in separate lanes without collapsing onto each other.

#### Step 2 — Layer Assignment (Network Simplex + Boundary Pinning + Dummy Expansion)
Left-to-right flow puts layer $\lambda(v) \in \{0, \dots, L_{\max}\}$ on the horizontal X axis.

1. **Objective & Constraints:**
   $$\min \sum_{e=(u \to v) \in E'} \omega_e \cdot \left(\lambda(v) - \lambda(u)\right) \qquad \text{s.t. } \lambda(v) - \lambda(u) \ge 1$$
   where $\omega_e = \text{wireCount}(e)$ for forward edges and $\omega_e = 0.25 \cdot \text{wireCount}(e)$ for reversed feedback edges (keeping the primary forward paths as short and tight as possible while letting return arcs span cleanly).
2. **Subgraph Boundary Portal Pinning (L4):**
   - If the component contains any `pin_to_left_border` items (incoming Boundary Portals), add a virtual anchor vertex $v_{\text{left}}$ with constraint $\lambda(v) - \lambda(v_{\text{left}}) \ge 1$ for every non-left-pinned vertex and $\lambda(p) = \lambda(v_{\text{left}})$ for incoming portals (enforced after shifting by pinning incoming portals to layer $0$ and ensuring all their consumers have $\lambda \ge 1$).
   - Symmetrically, pin `pin_to_right_border` items (outgoing Boundary Portals) to layer $L_{\max}$ (ensuring all their producers have $\lambda \le L_{\max} - 1$).
   - Virtual `ResourceSource` and `ResourceSink` nodes are **not** pinned to global layer $0$ or $L_{\max}$: Network Simplex automatically places a `ResourceSource` at $\min_{c \in \text{out}(s)} \lambda(c) - 1$ (adjacent to its consumer) and a `ResourceSink` at $\max_{p \in \text{in}(t)} \lambda(p) + 1$ (adjacent to its producer), avoiding unnecessary cross-factory wires.
3. **Gansner–Koutsofios–North–Vo (1993) Network Simplex Algorithm:**
   - **Initial feasible ranking:** Topological Longest-Path (`init_rank`), then build an initial tight spanning tree (`feasible_tree`) in $O(V + E)$ by iteratively pulling tight components via minimum-slack tree edges.
   - **Cut values:** Compute post-order `(low, lim)` DFS intervals on the spanning tree so tail/head membership tests run in $O(1)$, and compute exact cut values `cut[e]` for every tree edge.
   - **Simplex pivots:** While a tree edge $e_{\text{leave}}$ has `cut[e_leave] < 0` (and `pivots < maxPivots`, where `maxPivots = min(4 * (V + E), 50000)`):
     - Find non-tree edge $e_{\text{enter}}$ crossing from the head component to the tail component with minimum slack $\lambda(v) - \lambda(u) - 1$ (deterministic tie-break by edge index).
     - Exchange $e_{\text{leave}} \leftrightarrow e_{\text{enter}}$, shift the smaller component's ranks by slack, and refresh cut values.
   - **Normalization & leaf balancing:** Shift $\lambda(v) \leftarrow \lambda(v) - \min_u \lambda(u)$. For vertices with equal incoming/outgoing weight (`cut == 0`) that can slide between adjacent layers without increasing total edge length, pick the least populated layer to reduce aspect-ratio spikes.
4. **Dummy Node Expansion:**
   - For every `DiEdge` $e = (u \to v)$ with span $k = \lambda(v) - \lambda(u) > 1$, insert $k - 1$ dummy routing vertices $d_1, \dots, d_{k-1}$ in layers $\lambda(u) + 1, \dots, \lambda(v) - 1$.
   - Each dummy has `width = 0` (does not widen any layer column) and `height = options.dummy_height + (wireCount - 1) * kParallelWireOffset` (automatically reserving vertical breathing room when multiple parallel wires share a bypass corridor!).
   - Inner segments $(d_j \to d_{j+1})$ are tagged `is_inner = true` for Brandes–Köpf straight-corridor preservation.

#### Step 3 — Crossing Reduction (Port-Aware Barycenter + Fenwick Counter + Transpose)
Production nodes frequently have 4–16 stacked pins (e.g., GTNH Distillation Towers, Assembly Lines, Chemical Reactors). Ignoring port order causes avoidable wire tangles between adjacent columns.

1. **Exact Port-Aware Bilayer Crossing Count ($O(|E_{i,i+1}| \log |P_{i+1}|)$):**
   - Between adjacent layers $L_i$ and $L_{i+1}$, expand each `DiEdge` into its constituent wire endpoints (keeping dummy nodes at single virtual port 0):
     - Left sort key: `(orderInLayer[u], realPinFractionOrder(u, w))`
     - Right rank key: densely mapped rank of `(orderInLayer[v], realPinFractionOrder(v, w))`
   - Sort wires by left key (tie-breaking by right rank ascending — two wires leaving the exact same pin in the same direction do not cross each other).
   - Accumulate inversions in right ranks using a **Fenwick tree (Binary Indexed Tree)** (Barth–Jünger–Mutzel 2004).
2. **Initial Ordering & Sweeps:**
   - Build initial ordering of $L_0$ by pre-layout Y coordinate (or external anchor Y in Selection mode; tie-break by `(kind, id)`), then propagate forward via initial barycenter pass.
   - For small/medium components ($|V'| \le 250$), evaluate a second deterministic seed ordered by BFS from highest-degree source node and keep the seed with strictly fewer crossings.
   - Run up to `kMaxSweeps = 24` alternating Left→Right (`i = 1 .. L_max`) and Right→Left (`i = L_max - 1 .. 0`) passes:
     1. **Port-Weighted Barycenter Sort:** For each vertex $w \in L_i$ with neighbors in fixed layer $L_{\text{fix}}$, compute:
        $$b(w) = \frac{\sum_{e \in N_{\text{fix}}(w)} \omega_e \cdot \left(\text{pos}(u_e) + \text{fracPinY}(u_e, e)\right) + \sum_{a \in A_{\text{ext}}(w)} 0.5 \cdot \text{anchorRank}(a)}{\sum \omega_e + \sum 0.5}$$
        where $\text{fracPinY}(u, e) = \text{clamp}(y_{\text{pin}}(u, e) / \max(1, h(u)), 0.05, 0.95) - 0.5$ cleanly differentiates top vs. bottom pins on tall nodes without overpowering inter-node order, and $A_{\text{ext}}(w)$ are unselected neighbor hints in Selection mode. Vertices with zero neighbors in $L_{\text{fix}}$ retain their relative slot (interpolated between surrounding moved vertices) instead of piling at the top.
     2. **Adjacent-Pair Transpose Polish:** Sweep adjacent pairs $(w_j, w_{j+1})$ in $L_i$ (up to 4 passes per sweep); compute exact local crossing count `c(w_j, w_{j+1})` vs `c(w_{j+1}, w_j)` against both $L_{i-1}$ and $L_{i+1}$ and swap iff strictly smaller.
     3. Snapshot `bestOrder` whenever total crossings strictly decrease; stop early after 4 consecutive non-improving sweeps.

#### Step 4 — Coordinate Assignment (Real Variable Sizes + Pin-Aligned Brandes–Köpf)

1. **Vertical Y Coordinates (Variable-Height, Pin-Aligned Brandes–Köpf):**
   Standard Brandes–Köpf (2001) assumes uniform node height $\delta$ and center-to-center alignment. We generalize it cleanly in $O(V' + E')$ while guaranteeing **zero node overlap** and **straight pin-to-pin wires**:
   - **Type-1 Conflict Marking:** Mark non-inner edges that cross any inner (dummy–dummy) segment so long bypass wires remain dead-straight horizontal tracks.
   - **4 Directional Alignments (`UL`, `UR`, `DL`, `DR`):**
     - In each direction, vertically align each vertex $v$ with its upper/lower median neighbor $u$ (preferring inner segments first, then highest-flow non-conflicting wire).
     - **Pin-to-Pin Block Offset:** When attaching $v$ into $u$'s horizontal block via wire $e$, set:
       $$\text{blockOffset}[v] = \text{blockOffset}[u] + y_{\text{pin}}^{\text{local}}(u, e) - y_{\text{pin}}^{\text{local}}(v, e)$$
       (using $h_{\text{dummy}} / 2$ for dummy nodes). Thus, every aligned pair of connected pins shares the **exact same world Y coordinate**.
   - **Variable-Height Block Compaction (`place_block`):**
     - For consecutive vertices $w_{\text{prev}}, w$ in layer $L_i$, define exact minimum top-to-top separation:
       $$\text{sep}(w_{\text{prev}}, w) = h(w_{\text{prev}}) + \begin{cases} \text{node\_gap\_y} & \text{both real} \\ \text{node\_to\_dummy\_gap\_y} & \text{one real, one dummy} \\ \text{dummy\_gap\_y} & \text{both dummy} \end{cases}$$
     - When `place_block(b)` compares vertex $v \in b$ against its layer predecessor $u$ in block $b_u$:
       $$y_{\text{root}}[b] \ge y_{\text{root}}[b_u] + \text{blockOffset}[u] + \text{sep}(u, v) - \text{blockOffset}[v]$$
       (mirrored for downward passes `DL`/`DR`), followed by standard Brandes–Köpf class shifting (`shift`) with exact variable-height slack.
   - **Balanced Median Combination + Hard Non-Overlap Guarantee:**
     - Align all 4 layouts to the smallest total height span.
     - For each vertex $v$, take the average of the two middle coordinates among $\{y_{UL}(v), y_{UR}(v), y_{DL}(v), y_{DR}(v)\}$.
     - Run one linear forward repair pass per layer $L_i$: for $j = 1 \dots |L_i|-1$, clamp $y[v_j] = \max(y[v_j], y[v_{j-1}] + \text{sep}(v_{j-1}, v_j))$. Because the 4 individual layouts already satisfy separation, this repair pass only activates on extreme heterogeneous height mixes (e.g. a `36 px` terminal beside a `500 px` Distillation Tower) and **mathematically guarantees zero AABB overlap**.

2. **Horizontal X Coordinates (Variable Column Widths + Label Gutters + Routing Channels):**
   - For each layer $L_i$:
     - Column width $W_i = \max_{v \in L_i} w(v)$ (`0` if all dummy).
     - `gutterRight[i] = any(v.has_right_outside_label for v in L_i) ? kOutsideLabelGutter : 0`
     - `gutterLeft[i+1] = any(v.has_left_outside_label for v in L_{i+1}) ? kOutsideLabelGutter : 0`
   - **Channel Track Coloring (Left-Edge Algorithm):**
     - Collect every non-horizontal segment crossing channel $i$ (between $L_i$ and $L_{i+1}$) where $|y_{\text{start}} - y_{\text{end}}| > 1.0\text{ px}$ as vertical interval $[\min(y_{\text{start}}, y_{\text{end}}), \max(y_{\text{start}}, y_{\text{end}})]$.
     - Sort intervals by `minY` ascending and greedily pack non-overlapping intervals into tracks $0, 1, \dots, T_i - 1$ (`Left-Edge Algorithm`, $O(k \log k)$ — optimal minimum track count for interval graphs!).
     - Set channel gap:
       $$\text{gap}_i = \max\!\left(\text{base\_layer\_gap},\; \text{gutterRight}[i] + \text{gutterLeft}[i+1] + 24\right) + \min\!\left(\text{max\_channel\_extra\_x},\; T_i \cdot \text{track\_spacing\_x}\right)$$
   - Assign layer origins $X_0 = 0$, $X_{i+1} = X_i + W_i + \text{gap}_i$.
   - Within layer $L_i$, horizontally center each real node: $x(v) = X_i + (W_i - w(v)) \cdot 0.5$ (centering keeps short terminals and tall machines visually balanced while leaving clean horizontal stubs into the channel).
   - Compute exact track X coordinate for track $t \in [0, T_i - 1]$ inside channel $i$:
     $$x_{\text{track}}(i, t) = X_i + W_i + \text{marginLeft}_i + \frac{t + 1}{T_i + 1} \cdot \left(\text{gap}_i - \text{marginLeft}_i - \text{marginRight}_i\right)$$
     where $\text{marginLeft}_i = \max(k_{\text{RightAnglePinStub}} + 6,\; \text{gutterRight}[i] * 0.5)$ and $\text{marginRight}_i = \max(k_{\text{RightAnglePinStub}} + 6,\; \text{gutterLeft}[i+1] * 0.5)$.

3. **Multi-Component Packing & Optional Grid Snap:**
   - Stack multi-node components vertically with `options.component_gap_y` (`64 px`), left-aligned at `X = 0`.
   - If there are $> 4$ isolated 1-node components, pack those loose islands into a neat 2D shelf grid underneath the main components (row width capped to $\max(800, \text{mainWidth})$) so 20 unlinked nodes don't form a single vertical tower.
   - If `options.snap_to_grid && options.grid_snap_size > 0`, snap each item's `(x, y)` to multiples of `grid_snap_size` and run one fast per-layer Y clamp pass to guarantee grid rounding never re-introduces overlap.

#### Step 5 — Style-Agnostic Clean Link Waypoints

Verified directly against `src/core/graph/WireGeometry.cpp` (`buildBezierWirePath`, `buildStraightWirePath`, `buildRightAngleWirePath`), every edge receives minimal, high-quality waypoints that work seamlessly across **all three render styles** even if the user switches `LinkStyle` in the Status Bar after running Auto-Arrange:

| Edge Category | Waypoints Emitted | Why It Works Across `Bezier` / `Straight` / `RightAngle` |
|---|---|---|
| **Adjacent forward, straight** ($\Delta\lambda = 1$, $|y_1 - y_2| \le 1\text{ px}$) | `0` waypoints (`{}`) | Laser-straight horizontal line in all 3 styles. |
| **Adjacent forward, sloped** ($\Delta\lambda = 1$, $|y_1 - y_2| > 1\text{ px}$) | **`0` waypoints** for `Bezier`/`Straight` (or non-colliding single riser). For `RightAngle` when $T_i \ge 2$: **1 waypoint** `{x_track, (y_1 + y_2) * 0.5f}` | In `WireGeometry.cpp:589`, a single midpoint waypoint strictly between `y_1` and `y_2` shifts the entire vertical riser onto `x_track` cleanly with zero overlap; in `Bezier`/`Straight` it degrades smoothly without kinks. |
| **Long-span forward** ($\Delta\lambda > 1$, straight dummy chain at $y_c$) | **2 waypoints**: `{x_enter, y_c}`, `{x_exit, y_c}` (plus channel bend pair only if dummy chain changes Y mid-span) | Collinear intermediate dummies are simplified away. Enters the inter-node corridor at `x_enter` (in channel $\lambda(u)$), runs dead-flat across intermediate layers at $y_c$ avoiding all node AABBs, and exits at `x_exit` (in channel $\lambda(v) - 1$). |
| **Feedback / back-edge** (reversed in Step 1: $\lambda(v) \le \lambda(u)$) | **2 waypoints**: `{x_out, laneY}`, `{x_in, laneY}` | Exits $u$'s right pin to `x_out >= u.right + 22`, turns into assigned corridor/overhead/underneath `laneY` (guaranteed `|laneY - y_from| >= 28` and `|laneY - y_to| >= 28` so `buildBezierWirePath` never triggers a 180° hairpin!), travels leftward to `x_in <= v.left - 22`, and enters $v$'s left pin cleanly in all 3 styles. |
| **Self-loop** ($u == v$) | **2 waypoints**: `{u.right + 22 + k*12, u.top - 28 - k*14}`, `{u.left - 22 - k*12, u.top - 28 - k*14}` | Neat loop above the node header clearing `outsideLabelGutter` and never intersecting the node card. |
| **Parallel multi-wires** on long/back edges | Staggered `laneY +/- idx * 10 px` and distinct channel tracks | Keeps parallel buses visually distinct and individually clickable, with non-overlapping flow pills. |

**Obstacle Safety Verification Pass:** Before finalizing waypoints, test each generated polyline segment (excluding the two endpoint pin stubs) against non-endpoint movable node AABBs; if any corner clip is detected due to wide-node overhangs in a layer, clamp the waypoint's `x` strictly inside the open inter-layer channel `[maxRight(L_i) + 18, minLeft(L_{i+1}) - 18]`.

**Flow Label Reset:** Clearing `label_waypoint_index = std::nullopt` on re-routed edges lets `wire_geom::computeFlowLabelAnchor()` automatically position every rate pill cleanly along the longest clear run.

### 1.8 Selection Mode vs. Whole-Canvas Mode

When `selectedItems.size() >= 2`:
1. **Immutability invariant:** Unselected items $U = V_{\text{canvas}} \setminus V_S$ are **never moved** (`item_positions` contains strictly keys in $V_S$).
2. **External anchor guidance:** Every edge between $u \in U$ and $v \in V_S$ informs:
   - Source/sink BFS seeding in Step 1 (external inputs from the left act as source seeds; external outputs to the right act as sink seeds),
   - Barycenter Y weighting in Step 3 (`anchorRank(u)` mapped proportionally to $u$'s canvas Y relative to $V_S$'s Y range), dramatically reducing wire crossings at the boundary of the selection.
3. **Boundary edges ($E_{\text{ext}}$):** Stale waypoints on edges crossing between $V_S$ and $U$ are cleared (inside the same undoable command) so wires don't tether back to abandoned coordinates.
4. **Centroid anchoring + non-overlap nudge:**
   - Translate the arranged $V_S$ so its bounding-box center matches `preLayoutCenter(V_S)`.
   - If the placed bounding box overlaps any unselected AABB (padded by `node_gap_y * 0.5`), test candidate axis-aligned shifts generated from the overlapping obstacle edges ($\pm \Delta x, \pm \Delta y$) in ascending Euclidean displacement order up to `maxNudge = 600 px`, choosing the smallest collision-free displacement. If completely enclosed, retain the original centroid.

### 1.9 Undo/Redo, Shortcuts & UI Entry Points

- **Single Undo Command:** `FactoryNodeEditor::autoArrange(bool wholeCanvasOnly)` builds one `CompositeCommand("Auto-Arrange Layout", CommandFlags{/*needsSolve=*/false, /*needsRebuild=*/true})` containing:
  - `MoveNodeCommand` for moved `RealNode`s,
  - `MoveSubgraphCommand` for moved `SubgraphCard`s,
  - `MovePortalCommand` for moved `BoundaryPortal`s,
  - `ClearWaypointsCommand` / `SetConnectionWaypointsCommand` (saving old `waypoints` + old `label_waypoint_index`!) for direct connections,
  - `SetCrossingWaypointsCommand` for crossing/bundled visual links.
  - Because `needsSolve == false`, Auto-Arrange never alters LP flows or dirties solver state; it rebuilds the spatial quadtree and link AABB cache immediately.
- **Entry points:**
  - **`Edit > Auto-Arrange`** (shortcut **`Ctrl+L`** — currently unbound in `Application.cpp`): arranges current selection if $\ge 2$ items are selected, else arranges the entire active canvas.
  - **`Edit > Auto-Arrange Whole Canvas`** (shortcut **`Ctrl+Shift+L`**): always arranges the entire active canvas regardless of selection.
  - **Canvas / Selection Context Menu:** `"Auto-Arrange Selection"` (when $\ge 2$ items selected) / `"Auto-Arrange Canvas"` (on empty canvas right-click).
  - **Settings (`Settings > Editor`):** Optional compact Auto-Layout spacing preset (`Compact` / `Standard` / `Spacious`, scaling `base_layer_gap` and `node_gap_y`).

---

## 2. Part 2 — Production Generator (`ProductionGenerator`)

### 2.1 Core Data Model (`src/core/graph/ProductionGenerator.h`)

All generator logic lives in a headless module `src/core/graph/ProductionGenerator.{h,cpp}` (zero ImGui/GLFW/GL dependencies; links `core_gamedata`, `FactoryGraph`, `FactorySolver`, `GraphLayout`, and OR-Tools GLOP).

```cpp
enum class GeneratorObjectiveKind : uint8_t {
    MinimizeRawInputs,   // Default: minimize weighted external/raw input consumption
    MinimizeMachines,    // Minimize total machine count sum(M_k)
    MinimizeMetric,      // Minimize gross positive consumption of a pack linear metric (e.g. power, eut)
    MinimizeByproducts,  // Minimize unconsumed excess & disposal waste
    CustomWeighted       // User-configured linear combination in Advanced Weights
};

enum class GeneratorByproductPolicy : uint8_t {
    AllowWithPenalty,    // Default: excess allowed, minimized in Stage 2 tie-break
    MinimizeStrict,      // Promotes byproduct minimization aggressively
    ForbidExcess         // Hard s_i = 0 for all non-target resources (must recycle or sink)
};

struct GeneratorTargetSpec {
    std::string resource_id;
    std::string rate_expr;                         // Formula source of truth (ADD-4), e.g. "144*16"
    gamedata::RateUnit rate_unit = gamedata::RateUnit::PerMinute;
    double canonical_rate_per_s = 0.0;             // Derived cache (> 0)
};

struct GeneratorInputSpec {
    std::string resource_id;
    bool enabled = true;                           // false == hard limit 0 (disabled)
    bool unlimited = true;                         // Ignored when !enabled
    std::string limit_expr;                        // Formula source of truth when !unlimited
    gamedata::RateUnit limit_unit = gamedata::RateUnit::PerMinute;
    double canonical_limit_per_s = 0.0;            // Derived cache (>= 0)
    std::optional<double> custom_cost_weight;      // Optional Advanced override (default = auto)
    bool auto_added_raw = false;                   // UI tag: auto-populated from pack raw resources
};

enum class GeneratorBlacklistKind : uint8_t {
    Recipe,
    Machine,
    ResourceInput   // Synchronized with GeneratorInputSpec::enabled = false (limit 0)
};

struct GeneratorBlacklistEntry {
    GeneratorBlacklistKind kind = GeneratorBlacklistKind::Recipe;
    std::string id;                // recipe_id, machine_id, or resource_id
    std::string display_name;      // Cached human label for Blacklist tab
    uint64_t seq = 0;              // Monotonic sequence (newest-first display + Undo Last)
};

struct GeneratorAdvancedWeights {
    double raw_input_weight = 1.0;
    double machine_weight = 0.0;
    double metric_weight = 0.0;
    double byproduct_weight = 0.1;
    bool normalize_resource_kinds = true; // Scales fluid/gas vs item magnitudes automatically
};

struct GeneratorRequest {
    std::vector<GeneratorTargetSpec> targets;
    std::vector<GeneratorInputSpec> inputs;        // User-added intermediates + capped/disabled raws
    std::vector<GeneratorBlacklistEntry> blacklist;

    GeneratorObjectiveKind objective = GeneratorObjectiveKind::MinimizeRawInputs;
    std::string objective_metric_id;               // Used when objective == MinimizeMetric or CustomWeighted
    GeneratorByproductPolicy byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;
    GeneratorAdvancedWeights weights;

    bool auto_raw_inputs = true;                   // G2: pack natural raws unlimited unless capped/0
    bool allow_disposal_sinks = true;              // Permit out=[] sink recipes for unwanted byproducts
    bool include_extractor_nodes = false;          // false = ResourceSource terminals; true = in=[] machines
    bool preferred_machines_only = false;          // Restrict to graph.preferredMachines when matched

    // Pack-declared recipe_picker filter selections (e.g. GTNH Max Tier / Cleanroom, Satisfactory Alternates)
    gamedata::RecipePickerFilterValues picker_filters;

    // Optional generator-wide default node parameter overrides (e.g. voltage_tier="hv", clock=100)
    std::unordered_map<std::string, gamedata::ParamValue> default_param_overrides;

    // Layout options used to arrange the preview graph immediately
    AutoLayoutOptions layout_options;
};
```

### 2.2 v4 Catalog Indexing, Bidirectional Reachability Pruning & Candidate Expansion

A GTNH pack contains 50k–200k recipes and 57k resources. Building LP columns for all 200k recipes on every click would waste seconds evaluating irrelevant recipes. Instead, `ProductionGenerator` uses a 3-stage pipeline:

#### Stage A — Lazy Cached `CatalogIncidenceIndex`
Built once per `(GamePackage, globalsRevision)` on first Generator invocation (and cached on the editor / `LoadedPack`):
1. **Static & Extra-Port Incidence:**
   - Scans every recipe $r$ once: records `producers_of[resIdx]` and `consumers_of[resIdx]` for static `recipe.in` / `recipe.out` ports.
   - Calls existing `gamedata::evaluateMachineExtraPortsBatch()` (`NodeEvaluator.h:76`) per machine to index profile-declared `extra_ports` (e.g., Factorio burner fuel `xin:fuel`, DSP proliferator `xin:prolif`, Py ash `xout:ash`).
2. **Natural Raw Resource Classification (R1):**
   - A resource $i$ is marked `is_natural_raw[i] = true` iff:
     - Zero enabled recipes output $i$, **OR**
     - Every enabled non-loop recipe outputting $i$ is an **extraction recipe** (zero active inputs, e.g., Satisfactory Miner / Oil Extractor / Water Extractor, Mindustry Drill), **OR**
     - At least one enabled extraction recipe (`in = []`) outputs $i$ (e.g., GTNH Infinite Water / Air intake even if water is also produced as a chemical byproduct!).
3. **Disposal Sink Index:** Collects all recipes with $\ge 1$ active input and $0$ active outputs (`disposal_recipes[]`).
4. **Resource-Kind Scale Factors (`kind_unit_scale`):**
   - Computes the median positive port amount per `ResourceKind` across all recipes (e.g., `item` median `≈ 1–2`, GTNH `fluid` median `≈ 144–1000 L`, Satisfactory `fluid` median `≈ 30 m³`).
   - Used when `weights.normalize_resource_kinds == true`: default raw-input and byproduct cost per canonical unit of kind $k$ is $1.0 / \max(1.0, \text{kind\_unit\_scale}[k])$, preventing 1000 L of cheap Water from outweighing 100 precious Diamond items under `Minimize Raw Inputs`.
5. **Linear Metric Discovery:** Scans `pkg.profiles` and `pkg.metrics` once to list every `MetricDef` that has at least one `PerMachine` or `PerCraft` linear expression (populating the `"Minimize <Metric>"` options in the Objective dropdown dynamically for any game pack!).

#### Stage B — Bidirectional Pruning (200k Recipes → ~100–3,000 Candidate Cone)
Given a `GeneratorRequest`, the active `EntityVisibility` (from Project Globals), `preferredMachines`, `picker_filters`, and `blacklist`:

1. **Recipe Eligibility Bitmask (`recipeAllowed[r]`):**
   - Rejects recipes where:
     - `!visibility.isRecipeVisible(r)`,
     - `r` is in `blacklist` (`Recipe`),
     - `r` fails any active `picker_filters` predicate (reusing `RecipeSearchIndex` filter bitsets!),
     - Zero compatible machines survive (`isMachineVisibleForRecipe` && not blacklisted as `Machine`).
2. **Effective Available Input Set ($\mathcal{I}$):**
   - Start with all `is_natural_raw` resources as unlimited if `req.auto_raw_inputs == true`.
   - Apply every entry in `req.inputs`:
     - If `!inp.enabled` (or `!inp.unlimited && inp.canonical_limit_per_s <= 0`): remove $i$ from $\mathcal{I}$ (and mark `disabled_inputs[i] = true`).
     - Else: add/update $i \in \mathcal{I}$ with cap $U_i = \text{unlimited} ? +\infty : \text{canonical\_limit\_per\_s}$ (works identically for both raw resources and **ready intermediate resources**!).
3. **Pass 1 — Backward Reachability BFS from Targets:**
   - Initialize queue with all target resources (`D_i > 0`).
   - Pop resource $i$:
     - **GTNH Hub Stop Rule:** If $i$ is an **unlimited natural raw resource** (`auto_raw_inputs && is_natural_raw[i] && U_i == +∞ && !include_extractor_nodes`), do **not** backward-expand all recipes that incidentally produce $i$ as a byproduct (stopping immediately at `Water`, `Air`, `Iron Ore`, etc., preventing 20,000-recipe explosion in GTNH!).
     - Otherwise, enqueue every allowed producer recipe $r \in \text{producers\_of}[i]$ (skipping `in=[]` extractors unless `include_extractor_nodes == true` and `!disabled_inputs[i]`) and enqueue $r$'s input resources.
4. **Pass 2 — Forward Horn-Clause Reachability Filter (Kahn Fixed Point):**
   - Starting from `craftable = { i in I | U_i > 0 }` (plus outputs of enabled `in=[]` extractors if `include_extractor_nodes`), maintain `unsatisfied_inputs[r]` for every recipe in the backward cone.
   - Propagate forward until fixed point ($O(\sum |\text{ports}|)$).
   - Any recipe with `unsatisfied_inputs[r] > 0` can never execute under the active inputs/blacklists and is pruned immediately.
   - **Pre-LP Early Exit:** If any target resource $t$ is NOT in `craftable`, skip GLOP and jump straight to **Tier 1 Structural Infeasibility Reporting** (§2.4)!
5. **Pass 3 — Bounded Byproduct Recycling & Disposal Closure:**
   - Collect all byproduct resources $B$ produced by surviving forward-craftable recipes.
   - Add:
     - Enabled disposal sink recipes consuming any $b \in B$ (when `allow_disposal_sinks == true`), and
     - Up to 2 hops of enabled craftable recycling recipes consuming $b \in B$ whose outputs feed back into the surviving resource set (ensuring catalytic and byproduct recycling loops like Recycled Plastic/Rubber, Diluted Fuel, and GTNH Sulfuric Acid recovery are always included!).

#### Stage C — Candidate `(recipe, machine, params)` Pre-Solve Evaluation
For each surviving recipe $r$ in the pruned cone:
1. Select candidate machines $M(r)$:
   - All compatible machines that are visible for $r$ and not blacklisted.
   - If `req.preferred_machines_only` and `graph.resolvePreferredMachine(M(r))` finds a preferred machine, narrow to that single machine.
   - Otherwise keep all distinct non-dominated machines (typically 1–4 per recipe) so `Minimize Machines` picks the fastest machine and `Minimize Power` picks the most efficient machine automatically.
2. For each $(r, m)$:
   - Initialize parameters via `gamedata::resolveInitialNodeParams(pkg, m, r, &globals)`.
   - Overlay any matching `req.default_param_overrides` (clamping `Number`/`Int` to `[min, max]` and keeping `Enum`/`ResourceChoice` only if present in `allowed_options`/`allowed_resources`, avoiding spurious `BLOCKED` status).
   - Call `gamedata::evaluateNode(pkg, m, r, params, globals)`.
   - Discard any candidate where `eval.status == BLOCKED || eval.status == ERROR || eval.craft_time_s <= 0` or no active ports have `amount_per_craft > 1e-9`.
   - **Dynamic `resource_choice` expansion:** If a recipe port or active extra port uses a `resource_param` with multiple allowed resources (e.g., fuel choice or generic tag input) and the user did not override it, expand up to `kMaxResourceChoiceVariants = 8` variants restricted to resources present in `craftable`, keeping every candidate strictly linear!
   - Record exact linear LP coefficients per craft/s:
     - `a_in[res]`, `a_out[res]` (keeping separate maps so self-loops like Kovarex preserve exact self-consumption for wiring, while the LP mass-balance coefficient is `a_out[res] - a_in[res]`),
     - `craft_time_s` ($t'_k > 0$, so machine count $M_k = t'_k x_k$),
     - `metric_per_craft[metric_id]` ($\mu_{k,q} = c_{k,q} \cdot t'_k$ for `PerMachine`, $c_{k,q}$ for `PerCraft`, $0$ for `Value` or disabled).

### 2.3 OR-Tools GLOP Multi-Stage Lexicographic LP Formulation

#### Numerical Conditioning
Mirroring `FactorySolver` (`docs/solver.md` §5):
- Compute scaling factor $\sigma_{\text{gen}}$ = geometric mean of all finite positive target demands $D_i$ and finite positive input limits $U_i$ (fallback `1.0`).
- Solve in scaled rate variables $x'_k = x_k / \sigma_{\text{gen}}$, $u'_i = u_i / \sigma_{\text{gen}}$, $s'_i = s_i / \sigma_{\text{gen}}$, with $D'_i = D_i / \sigma_{\text{gen}}$ and $U'_i = U_i / \sigma_{\text{gen}}$.
- Configure GLOP with `preprocessor_zero_tolerance: 1e-14`, and apply the same defensive `ABNORMAL` fresh-basis (`INCREMENTALITY_OFF` → `PRESOLVE_OFF`) retry wrapper as `FactorySolver`.

#### LP Variables & Hard Constraints
- **Recipe activity:** $x'_k \ge 0$ for every evaluated candidate $k \in \mathcal{C}$.
- **External / ready input supply:** $0 \le u'_i \le U'_i$ for every $i \in \mathcal{I}$ ($U'_i = +\infty$ when unlimited).
- **Unconsumed excess / byproduct:** $s'_i \ge 0$ for every resource $i \in \mathcal{R}_{\text{cone}}$. When `byproduct_policy == ForbidExcess`, fix $s'_i = 0$ (`SetUB(0.0)`) for every non-target resource ($D_i = 0$).
- **Mass-Balance Equality** for every resource $i \in \mathcal{R}_{\text{cone}}$:
  $$u'_i + \sum_{k \in \mathcal{C}} \left(a^{\text{out}}_{k,i} - a^{\text{in}}_{k,i}\right) x'_k - s'_i = D'_i$$
  *(omitting $u'_i$ if $i \notin \mathcal{I}$; normalizing row by $\max(1, \max_k |a^{\text{out}}_{k,i} - a^{\text{in}}_{k,i}|)$ for GLOP conditioning).*
- **Extractor Cap Coupling** (when `include_extractor_nodes == true` and $i$ has finite limit $U'_i$):
  $$u'_i + \sum_{k \in \mathcal{C}_{\text{ext}}(i)} a^{\text{out}}_{k,i} x'_k \le U'_i$$
  guaranteeing that enabling extractor nodes can never bypass a user's cap or `0`-disable!

#### Objective Terms & Ready-Intermediate Priority
Define five non-negative linear cost expressions:

1. **Weighted Input Cost ($Z_{\text{raw}}$):**
   $$Z_{\text{raw}} = \sum_{i \in \mathcal{I}} w^{\text{in}}_i \cdot u'_i$$
   where for each $i \in \mathcal{I}$:
   - Base unit normalization: $w^{\text{norm}}_i = \text{normalize\_resource\_kinds} \;?\; \frac{1}{\max(1, \text{kind\_unit\_scale}[\text{kind}(i)])} : 1.0$.
   - User weight override: if `custom_cost_weight` is set, $w^{\text{in}}_i = \max(0, \text{custom\_cost\_weight})$.
   - **Ready Intermediate Priority (G2):** If resource $i$ is **not** a natural raw resource (`!is_natural_raw[i]`, i.e., the user explicitly supplied a ready intermediate like `60/min Screws` or `120/min Plastic`) and has no custom weight override, set:
     $$w^{\text{in}}_i = 0.01 \cdot w^{\text{norm}}_i$$
     Because crafting that intermediate from raw ores incurs full raw cost ($\ge 1.0$) plus machine activity, the LP **automatically consumes the user's available ready intermediate stock first** (up to $U_i$) and seamlessly crafts only the remaining deficit from upstream recipes!
   - Natural raw resources default to $w^{\text{in}}_i = 1.0 \cdot w^{\text{norm}}_i$.

2. **Total Machine Count ($Z_{\text{mach}}$):**
   $$Z_{\text{mach}} = \sum_{k \in \mathcal{C}} t'_k \cdot x'_k$$

3. **Gross Positive Linear Metric ($Z_{\text{metric}}(q)$):**
   $$Z_{\text{metric}}(q) = \sum_{k \in \mathcal{C}} \max\!\left(0.0,\; \mu_{k,q}\right) \cdot x'_k$$
   > **Why $\max(0, \mu_{k,q})$ instead of signed $\mu_{k,q}$?** In GameData v4 (`split_sign: true`), power generators carry *negative* `power` (`-75 MW` per Coal Generator). Minimizing raw signed power with unlimited fuel would drive Coal Generators to $+\infty$ (`UNBOUNDED`)! Using gross consumption $\max(0, \mu_{k,q})$ keeps the objective strictly non-negative and bounded.

4. **Byproduct & Voiding Waste ($Z_{\text{byp}}$):**
   $$Z_{\text{byp}} = \sum_{i \in \mathcal{R}_{\text{cone}}} w^{\text{norm}}_i \cdot s'_i \;+\; 0.1 \sum_{k \in \mathcal{C}_{\text{sink}}} \left(\sum_{i} w^{\text{norm}}_i a^{\text{in}}_{k,i}\right) x'_k$$
   *(Penalizes unconsumed excess first, and voiding sinks second at `0.1×` so productive recycling always beats dumping byproducts into a sink, while using an enabled sink beats leaving unconsumed excess when `MinimizeStrict` is active.)*

5. **Parsimony & Machine-Preference Tie-Breaker ($Z_{\text{pars}}$):**
   $$Z_{\text{pars}} = \sum_{k \in \mathcal{C}} \left(t'_k + 0.05 \cdot p_{\text{pref}}(k)\right) x'_k$$
   where $p_{\text{pref}}(k) = 0.5$ if machine $m_k$ is in `graph.getPreferredMachines()`, else `1.0` (plus a tiny $+0.01$ on recipes matching pack alternate tags/filters so base recipes win exact ties).

#### 3-Stage Lexicographic Optimization & Boundedness Proof
Let $\tau(z^\star) = \max(10^{-11}, 10^{-7} \cdot |z^\star|)$ be the stage-lock relaxation tolerance:

| Stage | Purpose | Objective | Lock Condition |
|---|---|---|---|
| **Stage 1** | **Primary Objective** | <ul><li>`MinimizeRawInputs`: $\min\; Z_{\text{raw}} + 10^{-6} Z_{\text{mach}}$</li><li>`MinimizeMachines`: $\min\; Z_{\text{mach}} + 10^{-6} Z_{\text{raw}}$</li><li>`MinimizeMetric(q)`: $\min\; Z_{\text{metric}}(q) + 10^{-6} Z_{\text{mach}}$</li><li>`MinimizeByproducts`: $\min\; Z_{\text{byp}} + 10^{-5} Z_{\text{raw}} + 10^{-6} Z_{\text{mach}}$</li><li>`CustomWeighted`: $\min\; \alpha_r Z_{\text{raw}} + \alpha_m Z_{\text{mach}} + \alpha_q Z_{\text{metric}}(q) + \alpha_b Z_{\text{byp}} + 10^{-6} Z_{\text{pars}}$</li></ul> | $Z_1 \le Z_1^\star + \tau(Z_1^\star)$ |
| **Stage 2** | **Byproduct Cleanup** *(skipped if Stage 1 was `MinimizeByproducts` or `CustomWeighted` with $\alpha_b > 0$)* | $\min\; Z_{\text{byp}} + 10^{-6} Z_{\text{mach}}$ | $Z_2 \le Z_2^\star + \tau(Z_2^\star)$ |
| **Stage 3** | **Parsimony & Tie-Break** | $\min\; Z_{\text{pars}}$ | Final solution $(x^\star, u^\star, s^\star)$ |

**Coercivity / Non-Unboundedness Guarantee:** Every variable is bounded below by $0$, every recipe candidate satisfies $t'_k > 0$ (`craft_time_s > 0`), and every stage objective contains a strictly positive term $\ge 10^{-6} Z_{\text{mach}}$ (and on any feasible point with fixed $x'$, $u'_i$ and $s'_i$ are tied to $x'$ by mass-balance equalities with non-negative objective coefficients). Therefore the objective is bounded below by $0$ on the entire feasible polyhedron and **can never return `UNBOUNDED`**, even with unlimited inputs, lossless $A \leftrightarrow B$ conversion cycles, or negative-power generators! Stage 3 additionally drives any zero-net-output phantom cycles to exact `0`.

### 2.3.1 Discrete Simplicity & Node-Count MILP Addendum (`G11`)

Pure continuous LPs treat thirty `0.1`-machine nodes ($\sum M_k = 3.0$) as cheaper than a single `4`-machine node and split identical recipes across redundant machines on zero-cost ties. `G11` layers a fast OR-Tools Mixed-Integer Linear Programming (**MILP**) phase and a post-MILP GLOP polish pass on top of Stage D while keeping Stage 1 GLOP for feasibility checking, Tier 2/3 infeasibility diagnostics, and warm-start bounds.

#### Backend Priority, Time Budget & OR-Tools 9.14 Compatibility
- **Fallback order:** `SCIP` → `CBC` → `HIGHS` → continuous LP fallback.
  - *Why `SCIP` first (verified empirically on bundled OR-Tools 9.14):* `SCIP` (`libscip.so.9.2.2`) natively honors `SuppressOutput()`, `SetTimeLimit()`, `RELATIVE_MIP_GAP`, and `SetHint()`, and accepts `.set` parameters (`numerics/feastol = 1e-8`, `numerics/epsilon = 1e-9`, `separating/maxroundsroot = 5`). In contrast, OR-Tools 9.14's `MPSolver::HIGHS` (`HighsSolveProto`) prints an unsuppressed banner to stdout, ignores `SetTimeLimit()`, and has a null-dereference bug inside `SetHint` → `Highs::setSolution`; `SetHint` is therefore skipped if `HIGHS` is ever reached as a last-resort fallback.
- **Default budget:** `milp_time_limit_ms = 1500` ms, `milp_relative_gap = 0.002` (`0.2%`). On timeout (`FEASIBLE`), the best integer incumbent is used and surfaced via a subtle `(time-limited)` status badge; if no incumbent is found, the generator falls back cleanly to the continuous LP solution with `(LP fallback)`.

#### Variables, Zero-Trickle Linking & Scale-Invariant Objective
Let $M_k = \frac{t'_k \cdot \sigma_{\text{gen}}}{c_k} \tilde{x}_k$ be the physical machine count of surviving candidate $k$, and let $\bar{M}_{\text{node}} = \max(1.0,\; M_{\text{eff}}^{\text{LP}} / \max(1.0, Y^{\text{LP}}))$ be the average effective machines per active node in the LP warm-start.

1. **Exact Lossless Reduced-Cost Bound Tightening (Continuous Primary Objectives):**
   Given allowed slack budget $\Delta = \tau \cdot \max(0, Z_1^\star) + \text{absTol}$ and unscaled Stage 1 reduced costs $rc_j > 0$ for non-basic variables at lower bound $0$:
   - When $\tau = 0$: non-basic variables with $rc_j > \text{rcTol}$ are fixed to $0$ (exact optimal face).
   - When $\tau > 0$: LP duality guarantees $rc_j \cdot v_j \le \Delta \implies v_j \le 1.02 \cdot \Delta / rc_j$. We tighten each variable's upper bound losslessly (never dropping small-rate valid alternates!) and prune only candidates whose tightened upper bound cannot exceed the `1e-7` dust floor.
2. **Discrete Variables & Tight Linking:**
   - **Compact `MinimizeMachines` (`<= 60` surviving candidates):** Binary $y_k \in \{0,1\}$ and integer $N_k \in \{0,\dots,N_k^{\max}\}$ linked via $N_k \le N_k^{\max} y_k$, $N_k \ge y_k$, and $N_k + 10^{-6} y_k \ge M_k$ (exact $\sum \lceil M_k \rceil$ with zero `y_k = 0` trickle flow regardless of $N_k^{\max}$).
   - **Large-cone `MinimizeMachines` (`> 60` candidates), `MinimizeNodes`, and Stage 3 Simplicity:** Binary-only $y_k \in \{0,1\}$ with tight LP-warm-start-derived $x_k^{\max}$ and normalized linking $\tilde{x}_k \le x_k^{\max} y_k$, halving the integer branching space for `10×–30×` faster convergence.
3. **Objective Functions & Byproduct Policy Interaction:**
   - **`MinimizeNodes` (`--objective nodes`):** $\min \sum y_k + w_M \sum M_k + w_b Z_{\text{byp}}$ (no fractional-machine Stage 1 lock; $w_M$ scaled so 1 fewer node always beats machine count).
   - **`MinimizeMachines` (`--objective machines`):** No fractional Stage 1 lock (avoids the `30 × 0.1` LP trap). Minimizes $\sum N_k + 0.25 \sum y_k + w_M \sum M_k + 0.05 Z_{\text{byp}}$ (compact cones) or $\sum (M_k + 0.85 y_k) + 0.05 Z_{\text{byp}}$ (large cones).
   - **Continuous Primary Stage 3 Simplicity (`Raw`, `Metric`, `Byproducts`, `Custom`):** Subject to $Z_1 \le (1 + \tau) Z_1^\star + \text{absTol}$, minimizes the **scale-invariant** objective:
     $$\sum_k \left( \frac{M_k}{\bar{M}_{\text{node}}} + \lambda \cdot y_k \right) + w_b Z_{\text{byp}} + \frac{10^{-3}}{\max(1, |Z_1^\star|)} Z_1$$
     Normalizing $M_k$ by $\bar{M}_{\text{node}}$ guarantees $\lambda$ behaves identically across starter bases, megabases, and high-craft-time chains (such as Factorio Gleba bacteria spoiling).
   - **Byproducts under $\tau > 0$:** `ForbidExcess` retains hard $s_c = 0$; `MinimizeStrict` locks Stage 1 byproducts at `0%` slack and applies $\tau$ only to Stage 2; `AllowWithPenalty` keeps the Stage 2 lock at $\tau = 0$ and replaces it with a calibrated byproduct penalty ($3.5\,Z_{\text{byp}}$) plus a low disposal-sink node weight (`0.55`) when $\tau > 0$, so enabled disposal sinks clean up unavoidable waste while zero-byproduct chains still beat "produce waste + void it" on equal node counts.
4. **Post-MILP Continuous GLOP Polish Pass:**
   After MILP chooses active support $\{k : \text{flow}_k > 10^{-6}\}$ (and integer $N_k^\star$ when present), a tiny fixed-support GLOP LP re-optimizes **Primary → Byproducts → Parsimony** to `1e-12` precision. This eliminates MIP integrality dust and guarantees that if a simpler topology only costs `+1.82%` raw inputs inside a `5%` tolerance budget, the user pays `+1.82%` rather than `+5%`.

#### Empirical Default Calibration (Mindustry → Satisfactory → Factorio)
Recorded via `generate_tool` (`Release` build, `SCIP 9.2.2`, ~150 runs sweeping `--no-milp` vs MILP, $\tau \in \{0, 2, 5, 10, 15, 25\}\%$, $\lambda \in \{1, 2, 4, 6, 10\}$, and byproduct policies; final binary verified across all flagship targets):

| Pack & Target | Objective | LP Baseline (`--no-milp`) | MILP Default (`τ=5%, λ=4`) | Overhead / Notes |
|---|---|---|---|---|
| **Mindustry** `surge-alloy=1/s` | `raw` / `machines` / `nodes` | 2 rec, 3 built / 2 rec, 2 built | 2 rec, 3 built / 2 rec, 2 built / 2 rec, 2 built | `0%` overhead, `2.8 ms` OPTIMAL, 0 byproducts |
| **Mindustry** `phase-fabric=2/s` | `machines` / `nodes` | 2 rec, 3 built | 2 rec, 3 built / **1 rec, 4 built** | `2.6–3.1 ms` OPTIMAL |
| **Satisfactory** `modular-frame-heavy=10/min` | `raw` / `machines` / `nodes` | 18 rec, 91 built / 21 rec, 57 built | **17 rec, 90 built** / **12 rec, 54 built** / **9 rec, 74 built** | `+3.51%` raw (`115 ms`, 0 byp); `machines` `-9` nodes in `262 ms` OPTIMAL |
| **Satisfactory** `computer=10/min` | `raw` / `machines` / `nodes` | 13 rec, 21 built / 19 rec, 25 built | **10 rec, 26 built** / **10 rec, 18 built** / **6 rec, 25 built** | `+2.96%` raw (`140 ms`, 0 byp); `machines` `-9` nodes & `-7` built in `231 ms` OPTIMAL |
| **Satisfactory** `modular-frame-fused=5/min` | `raw` / `metric:power` / `machines` / `nodes` | 20 rec, 68 built / 17 rec, 73 built / 22 rec, 48 built | **19 rec, 70 built** / **17 rec, 64 built** / **18 rec, 48 built** / **15 rec, 66 built** | `+1.82%` raw (`451 ms`, 0 byp); power `-9` built (`+4.62%`, 0 byp); `machines` `-4` nodes (`353 ms` OPTIMAL) |
| **Satisfactory** `computer-super=5/min` | `raw` / `metric:power` / `machines` / `nodes` | 32 rec, 71 built / 18 rec, 72 built / 33 rec, 56 built | **22 rec, 72 built** / **16 rec, 63 built** / **26 rec, 55 built** / **11 rec, 113 built** | `-10` nodes (`+4.25%` raw, `861 ms` OPTIMAL, 0 byp); power `-9` built (`+4.79%`) |
| **Factorio** `processing-unit=1/s` | `raw` / `machines` / `nodes` (`strict`) | 18 rec, 1354 built / 7 rec, 20 built | **17 rec, 1355 built** / 7 rec, 20 built / **1 rec** (allow) · **8 rec** (strict) | `+0.0%` raw, 0 byp (eliminates duplicate furnace split) |
| **Factorio** `chemical-science-pack=1/s` | `machines` / `nodes` | 23 rec, 41 built | **14 rec, 34 built** / **7 rec, 42 built** | `-9` nodes, `-7` built in `179 ms` OPTIMAL |
| **Factorio** `production-science-pack=1/s` | `raw` / `machines` / `nodes` | 23 rec, 3725 built / 21 rec, 46 built | **24 rec, 2516 built** / **15 rec, 43 built** / **9 rec, 110 built** | `-32%` machines (`+3.9%` raw); `machines` `-6` nodes & `-3` built in `93 ms` OPTIMAL |
| **Factorio** `utility-science-pack=1/s` | `raw` / `machines` / `nodes` (`strict`) | 28 rec, 3355 built / 21 rec, 47 built | **27 rec, 3359 built** / **16 rec, 45 built** / **9 rec** (allow) · **18 rec** (strict) | `+0.0%` raw, 0 byp; `machines` `-5` nodes in `83 ms` OPTIMAL |

- **Locked defaults:** `simplicity_tolerance = 5%` (`0.05`, Pareto knee across Satisfactory & Factorio without sacrificing major alternates), `milp_node_weight = 4.0` (matches $\lambda=6\text{–}10$ node counts while solving `2×–3×` faster on Factorio), `milp_time_limit_ms = 1500`, `milp_relative_gap = 0.002`. Power users can override all of these in **Advanced Weights & Solver** (with 1-click **Reset Solver Defaults**) or via CLI (`--simplicity-tol`, `--milp-node-weight`, `--milp-timeout-ms`, `--milp-gap`, `--no-milp`).

### 2.4 Actionable 3-Tier Infeasibility Reporting (`G10`)

When no feasible production plan exists, `ProductionGenerator` populates structured `GeneratorInfeasibilityReport` diagnostics with **1-click repair actions** (`GeneratorFixAction`):

```cpp
enum class GeneratorFixKind : uint8_t {
    ReenableRecipe,          // Remove recipe_id from blacklist
    ReenableMachine,         // Remove machine_id from blacklist
    EnableInputResource,     // Set input resource enabled = true (unlimited)
    RaiseInputLimit,         // Set input resource limit to suggested_rate_per_s
    ScaleTargetsToMax,       // Multiply all target rates by max_saturation
    AllowByproductExcess,    // Switch ByproductPolicy -> AllowWithPenalty
    EnableDisposalSinks,     // Set allow_disposal_sinks = true
    ClearPickerFilters       // Clear active recipe_picker filters
};

struct GeneratorFixAction {
    GeneratorFixKind kind;
    std::string target_id;
    std::string label;                  // Button text, e.g. "Raise Iron Ore limit to 180/min"
    double suggested_value = 0.0;       // Canonical rate or saturation fraction
};

struct GeneratorDiagnostic {
    std::string summary;                // Plain-language explanation
    std::string detail;                 // Root-cause chain / numbers
    std::vector<GeneratorFixAction> fixes;
};
```

1. **Tier 1 — Pre-LP Structural Reachability Trace (Zero LP Calls):**
   - For each desired target $t \notin \text{craftable}$:
     - Walk backward from $t$ through the **unfiltered** catalog to find the exact frontier where reachability broke:
       - **Case 1a (Blacklisted Recipe/Machine):** Recipe(s) producing $t$ (or a missing intermediate) exist but are in `blacklist` → report exact recipe/machine names + `ReenableRecipe` / `ReenableMachine` fix buttons.
       - **Case 1b (Disabled Input / Strict Mode):** Required raw input $r$ was disabled (`limit = 0`) or excluded by `Strict: Listed Only` → report `"Target 'Plastic' requires 'Crude Oil' (currently disabled)"` + `EnableInputResource` fix button.
       - **Case 1c (Pack Filter / Project Globals Block):** Recipes exist in the pack but were hidden by `picker_filters` or `EntityVisibility` (e.g. `Max Tier = LV` or `Cleanroom = No`) → report the exact blocking filter / global + `ClearPickerFilters` fix button.
       - **Case 1d (No Recipe in Pack):** Resource has no producing recipe and is not an available input → report clearly.
2. **Tier 2 — Elastic Relaxation & Max-Achievement Probes (When Structurally Reachable, Numerically Infeasible):**
   - **Probe A — Max-Achievement Water-Filling LP** (single fast LP, identical to `FactorySolver` Stage 1):
     - Replace $D'_i$ with $D'_i \cdot S$ ($S \in [0, 1]$) and maximize $S$.
     - If $S^\star > 10^{-6}$: inspect binding input-cap reduced costs ($\bar{c}_{u_i} > 10^{-6}$) to report exact bottlenecks:
       *"Maximum achievable with current limits: **66.7%** (40/min of 60/min Plastic), limited by **Crude Oil** (cap: 100/min)."*
       + 1-click **`ScaleTargetsToMax`** (`"Generate 66.7% (40/min)"`) button!
   - **Probe B — Minimum Input/Byproduct Deficit Elastic LP:**
     - Add non-negative slack variables $\delta^{\text{in}}_i \ge 0$ (`u'_i <= U'_i + delta_in_i`) for capped/disabled inputs and $\delta^{\text{byp}}_i \ge 0$ (if `ForbidExcess`) for non-target excess, minimizing $\sum M_{\text{in}} \delta^{\text{in}}_i + \sum M_{\text{byp}} \delta^{\text{byp}}_i$:
       - Any $\delta^{\text{in}}_i > 10^{-7}$ reports exact shortfall: *"Need **+60/min** more **Iron Ore** (total 180/min vs limit 120/min)"* + **`RaiseInputLimit(180/min)`** button!
       - Any $\delta^{\text{byp}}_i > 10^{-7}$ reports exact unavoidable byproduct blocking `ForbidExcess`: *"Unavoidable byproduct **Heavy Oil Residue** (30/min) has no enabled consumer or sink"* + **`AllowByproductExcess`** and **`EnableDisposalSinks`** buttons!
3. **Tier 3 — Conflict Summary:**
   - If Probes A & B cannot explain infeasibility (e.g., closed net-consuming cycle with `ForbidExcess` and zero feasible positive scaling), inspect the elastic dual values on mass-balance rows to list the conflicting resource set clearly.

### 2.5 Graph Synthesis, Minimum-Wire Flow Matching & WYSIWYG `FactorySolver` Consistency

Once GLOP finds optimal $(x^\star, u^\star, s^\star)$ (unscaled by $\sigma_{\text{gen}}$ and snapped at $|v| < 10^{-9}$):

1. **Create Preview `FactoryGraph`:**
   - Copy active project's `GameData`, `rate_unit`, `display_precision`, `globals`, and `preferred_machines`.
   - **Recipe nodes:** For each active candidate $k$ ($x^\star_k > 10^{-9}$), call `addNode(recipe.name, r.id, m.id)` and write the exact resolved `params` used in `NodeEval`.
   - **External input terminals (`ResourceSource`):** For each active external supply $i$ ($u^\star_i > 10^{-9}$), call `addVirtualNode(NodeKind::ResourceSource, i)`.
     - If the user gave a finite cap $U_i$ on $i$, set its `out:0` constraint to $U_i$ (`ConstraintMode::LIMIT`, preserving user's `limit_expr` / `limit_unit`).
     - If unlimited, leave `out:0` unconstrained (`AUTO`).
   - **Desired output terminals (`ResourceSink`):** For each target $i$ ($D_i > 0$), call `addVirtualNode(NodeKind::ResourceSink, i)` and set `in:0` to `D_i` (`ConstraintMode::TARGET`, preserving user's `rate_expr` / `rate_unit`!).
   - Call `previewGraph.evaluateAllNodes()`.

2. **Minimum-Edge Greedy Flow Wiring (Per Resource $i$):**
   For each resource $i$ appearing in active outputs/inputs:
   - **Step 2a — Autocatalytic self-loops:** For any node $n$ with both active input port $p_{\text{in}}$ and active output port $p_{\text{out}}$ of resource $i$ (e.g., Kovarex enrichment), wire $p_{\text{out}} \to p_{\text{in}}$ directly for $\min(a^{\text{in}}, a^{\text{out}}) \cdot x^\star_n$, reducing both that port's remaining supply and remaining demand.
   - **Step 2b — Exact-match pass:** Build deterministic supply list `S` (each `(outPortId, remainingRate)`, including `ResourceSource` if $u^\star_i > 0$) and demand list `D` (each `(inPortId, remainingRate)`, including `ResourceSink` if $D_i > 0$). Match any exact equalities $|\text{avail} - \text{need}| \le 10^{-6} \max(1, \text{need})$ first to produce clean 1-to-1 connections.
   - **Step 2c — Greedy spanning-forest allocation:** While both `S` and `D` have remaining rate $> 10^{-9}$, connect the largest remaining supply to the largest remaining demand, subtracting $\min(\text{avail}, \text{need})$ from both.
     - **Topology guarantee:** For $m$ producers and $n$ consumers of resource $i$, this creates at most **$m + n - 1$ wires** (a spanning forest, never an $m \times n$ mesh!), minimizing visual wire crossings!
     - Any leftover supply $> 10^{-9}$ corresponds strictly to $s^\star_i$ and naturally surfaces as amber unconsumed excess (or an unconnected byproduct pin) in the UI.

3. **WYSIWYG `FactorySolver` Verification & Minimal Pinning (`G9`):**
   - Run `FactorySolver::solve(*previewGraph)` immediately on the synthesized graph.
   - Compare every recipe node's solved machine count $M^{\text{solver}}_k$ against the LP's $M^{\text{lp}}_k = t'_k x^\star_k$ and every target `ResourceSink`'s rate against $D_i$.
   - Why could they ever differ? Only when the synthesized graph contains a **parallel alternative split** (e.g., two different recipes both producing Iron Ingots, or a capped `ResourceSource` competing with a crafted producer) where `FactorySolver` Stage 2b (which minimizes *machine count*) prefers a different split than Generator's objective (e.g., *Minimize Power* or *Minimize Raw Inputs*).
   - **Automatic Minimal Pinning Loop** (at most $|\mathcal{N}_{\text{divergent}}|$ iterations, capped at 16):
     - If $\max_k |M^{\text{solver}}_k - M^{\text{lp}}_k| / \max(1, M^{\text{lp}}_k) > 10^{-4}$:
       1. First, if any capped `ResourceSource` was under-utilized relative to $u^\star_i$ (`rate < u*_i - tol`), switch its `out:0` constraint mode from `LIMIT` to `PUSH` (at rate $u^\star_i$) so the ready intermediate/raw supply is consumed as planned.
       2. Otherwise, pick the single recipe node with the largest positive over-utilization ($M^{\text{solver}}_k > M^{\text{lp}}_k + \text{tol}$) and set a `LIMIT` machine constraint $M_k \le M^{\text{lp}}_k$ (formatted cleanly).
       3. Re-run `FactorySolver::solve(*previewGraph)`.
   - On clean single-recipe-per-resource trees/DAGs (the vast majority of designs), **0 pins are needed** and the first solve already matches identically! When parallel splits exist, minimal pinning guarantees **100% WYSIWYG parity** between Generator Preview and the main canvas.

4. **Auto-Layout Pass:**
   - Run `computeGraphAutoLayout(*previewGraph, previewSolver.get(), req.layout_options)` and apply node positions and connection waypoints directly to `previewGraph`.

### 2.6 Generator Dockable Panel UX (`G1`, `G4`, `G5`, `G6`)

Registered in `Application` alongside `Inspector`, `Totals & Balance`, `Project Globals`, `Graph Explorer`, and `Problems`:
- Toggled via `View > Generator` (default closed on fresh layout; remembered in `docking_layout.ini` / `View` state).
- Follows `m_activeEditor`; each `FactoryNodeEditor` owns its own `GeneratorPanelState` so switching project tabs keeps each project's targets, inputs, blacklist, and preview intact!

```
+---------------------------------------------------------------------------------------------------+
| Generator                                                                                      [x]|
+-------------------------------------+-------------------------------------------------------------+
| CONFIG                              | [Preview Graph]  [Summary]  [Blacklist (2)]        [Fit]    |
|-------------------------------------|-------------------------------------------------------------|
| Desired Outputs           [+ Add]   |  [i] Blacklisted 'Stitched Iron Plate'  [Undo]              |
|  [icon] Reinforced Plate  [10/m] x  | +---------------------------------------------------------+ |
|                                     | |                                                         | |
| Available Inputs  [x] Auto Raw      | |   [Iron Ore] ---> [Smelter 1.5] ---> [Constructor 1.0]  | |
|                   [+ Add Interm.]   | |                                          |              | |
|  [x] Iron Ore    (Auto)  [ inf ]    | |                                          v              | |
|  [ ] Copper Ore  (Auto)  [  0  ]    | |   [Screws (60/m)] -----------------> [Assembler 2.0]    | |
|  [x] Screws    (Ready)   [ 60/m] x  | |                                          |              | |
|                                     | |                                          v              | |
| Objective:  [Minimize Raw Inputs v] | |                                    [Reinforced Plate]   | |
| Byproducts: [Allow (Min Excess)  v] | |                                                         | |
| [x] Allow Sinks  [ ] Extractors     | |  (Pan: RMB/MMB drag · Zoom: Wheel · Click node: menu)   | |
| > Pack Filters (Tier, Alternates)   | +---------------------------------------------------------+ |
| > Node Parameter Defaults           |                                                             |
| > Advanced Weights                  | Status: 5 nodes · 4.5 machines · 42 MW · Solved in 3.2 ms   |
|-------------------------------------|-------------------------------------------------------------|
| [Generate] [x] Auto-Regen           | [x] Wrap as Subgraph   [ ] Stamp with Cursor  [ Place -> ]  |
+-------------------------------------+-------------------------------------------------------------+
```

#### Interactive Pan/Zoom Preview Canvas (`Preview Graph` Tab)
- Rendered directly with `ImDrawList` inside an `ImGui::BeginChild` canvas region using the exact same `computeNodeLayout()`, `computeWirePath()`, `computeFlowLabelAnchor()`, `ThemePalette`, and `IconCache` textures as the main editor — **zero second `imgui-node-editor` context needed!**
- **Navigation:** Middle- or Right-drag to pan, scroll wheel to zoom around cursor (`0.15×`–`2.0×`), `Fit` button (auto-fits whenever a new preview solves).
- **Direct Node Interactions:**
  - **Hover node/wire:** Shows full recipe/machine/rate/excess/metrics tooltip.
  - **Left-click (or right-click) a Recipe node:** Opens a compact inline popover:
    - **`Disable Recipe "<name>"`** (adds `BlacklistKind::Recipe` + regenerates if `Auto-Regenerate`),
    - **`Disable Machine "<name>"`** (adds `BlacklistKind::Machine` + regenerates),
    - **`Browse Alternate Recipes for "<output>"`** (shows competing recipes for that node's primary output so the user can blacklist the current one or disable unwanted alternatives).
  - **Shift+Click a Recipe node:** Instant 1-click **Disable Recipe** (power-user fast iteration!).
  - **Click a `ResourceSource` node:** **`Disable Input (Set to 0)`** or inline **`Set Rate Cap...`** `MathInput` (immediately updates `Available Inputs` and regenerates!).
- **Inline Undo Toast Banner:** Whenever a node is blacklisted from the preview, a compact dismissible strip appears at the top of the preview (`"Blacklisted 'Stitched Iron Plate'  [Undo]"`), making accidental clicks effortless to reverse without even leaving the preview!

#### `Summary` Tab
- Runs existing `computeScopedTotals()` (`TotalsScope::Project`) on `previewGraph` + `previewSolver`!
- Displays:
  - **Inputs Used** (each row has inline quick `[Cap]` / `[Disable (0)]` action!),
  - **Desired Outputs** (actual vs requested),
  - **Excess / Byproducts** (amber highlight, with quick `[Switch to No Excess]` / `[Enable Sinks]` hint if present),
  - **Machines BOM** (using the pack's `group_breakdown`, e.g., `machine + voltage_tier`),
  - **Pack Metrics** (`Power`, `EU/t`, `Pollution`, etc.).

#### `Blacklist (N)` Tab (`G5`)
- Displays live badge count `(N)` on the tab title whenever `blacklist.size() > 0`.
- **Reverse chronological order (newest at top):** Accidental clicks appear right at the first row!
- Top toolbar: **`Undo Last`** (restores top entry) · **`Clear All`** (clears entire blacklist + re-enables all 0-disabled auto-raw inputs + regenerates) · optional quick filter (`All` / `Recipes` / `Machines` / `Inputs`).
- Each row shows: `[Kind Pill: Recipe | Machine | Input=0]` · `[Icon] Name` · **`[Restore]`** button (removes entry and immediately regenerates when `Auto-Regenerate` is ON).
- **Bidirectional Sync with Available Inputs:** Disabling an input checkbox (or setting its limit to `0`) in `Available Inputs` inserts a `ResourceInput` entry into `Blacklist`; clicking `Restore` in `Blacklist` re-enables that input in `Available Inputs`!

#### Placement Flow: `Wrap as Subgraph` + `Stamp with Cursor` (`G6`)
- **`Wrap as Subgraph` = ON:**
  - Creates a new `Subgraph` in `activeSubgraphId` named via `proposeSubgraphName()` (e.g., `"Reinforced Iron Plate"`).
  - Copies every node, port, connection, constraint formula, and Auto-Layout waypoint from `previewGraph` into that new Subgraph (with internal coordinates centered at `(0, 0)` and `camera.initialized = false` so stepping in auto-fits cleanly!).
  - Places the new Subgraph Card at the target canvas position in `activeSubgraphId`.
  - Because `ResourceSource`/`ResourceSink` terminals inside a Subgraph have `local_only == false` by default, the new Subgraph Card automatically displays clean replaceable input/output proxy pins ready to wire into the rest of the factory!
- **`Wrap as Subgraph` = OFF:**
  - Copies all nodes, ports, connections, constraints, and waypoints directly into `activeSubgraphId`, translated to the target canvas anchor, and selects the newly placed nodes.
- **Target Canvas Position (`Stamp with Cursor` toggle):**
  - **OFF (default fast flow):** Computes a clean non-overlapping anchor beside the existing canvas bounding box (to the right of existing nodes, or at the viewport center if canvas is empty), executes one undoable `PlaceGeneratedGraphCommand`, and smoothly pans/fits to the newly placed items!
  - **ON (Blueprint Ghost Stamp):** Activates `m_pendingGeneratorStamp` on `FactoryNodeEditor`:
    - The main canvas renders a translucent ghost (Subgraph Card silhouette if `Wrap as Subgraph`, or arranged node rects + wires if OFF) tracking the canvas mouse cursor (respecting `snapToGrid`!).
    - Left-click commits `PlaceGeneratedGraphCommand` at the clicked cursor position (snapped if enabled) and exits stamp mode (or holds `Shift+Click` to stamp multiple copies!).
    - `Esc` or Right-click cancels stamp mode cleanly with zero graph mutation.
- **Single-Step Undo:** `PlaceGeneratedGraphCommand` (built cleanly on `FactoryGraph` with pre-assigned IDs / `restoreNode` / `restoreSubgraph` / `restoreConnection`) ensures one `Ctrl+Z` removes the entire generated subgraph or flat node set and restores previous selection cleanly.

### 2.7 Async Execution & Cancellation Architecture

Following the established worker pattern in `Application.h` (`PendingProjectLoad` / `MigrateAnalyzeJob`):
- `ProductionGenerator::generate(const GamePackage& pkg, const GeneratorRequest& req, const CatalogIncidenceIndex& index, const gamedata::ResolvedGlobals& globals, const std::vector<std::string>& preferredMachines, std::atomic<bool>* cancelFlag = nullptr)`:
  - Checks `cancelFlag` between pruning passes, every 256 candidate evaluations, before each GLOP stage, and before `FactorySolver` verification / layout.
  - Small/medium solves (e.g. Satisfactory / Mindustry / small cones `< 500` candidates) finish in `< 10 ms`.
  - In `FactoryNodeEditor`, Generator runs asynchronously on a dedicated background job (taking a `std::shared_ptr<const GamePackage>` + copied `GeneratorRequest` + `ResolvedGlobals` snapshot); starting a new regeneration atomically cancels any in-flight job (`cancelFlag->store(true)`), keeping the 60 fps UI completely responsive even while dragging sliders or rapidly blacklisting nodes in a 200k-recipe GTNH pack!
  - Tests call `ProductionGenerator::generate(...)` synchronously and headlessly.

---

## 3. Complexity Analysis & Scale Budgets

### 3.1 Auto-Layout (`GraphLayout`)

Let $V = |V_S|$ (movable canvas items), $E = |E_S|$ (internal visual links), $D = \sum_{e} \max(0, \Delta\lambda_e - 1)$ (inserted dummy vertices, minimized by Network Simplex), $V' = V + D$, $E' = E + D$, and $P = \text{total pins}$.

| Stage | Time Complexity | Space Complexity | Notes & Safeguards |
|---|---|---|---|
| **0. Projection, WCC & Bundling** | $O(V + E + P)$ | $O(V + E)$ | Single linear pass over `SubgraphCanvasView`. |
| **1. Cycle Removal (Tarjan + ELS FAS)** | $O((V + E) \log V)$ | $O(V + E)$ | Only runs ELS inside nontrivial SCCs; $O(V + E)$ on acyclic graphs. |
| **2. Layer Assignment (Network Simplex)** | Empirically $O(V + E)$; worst-case bounded $O(K_{\max} \cdot V)$ | $O(V + E)$ | Hard pivot cap $K_{\max} = \min(4(V+E), 50000)$; every intermediate state is 100% feasible. |
| **3. Crossing Reduction (Sweeps + Fenwick + Transpose)** | $O(S \cdot (V' + E' \log P_{\max}))$ | $O(V' + E')$ | $S \le 24$ sweeps, early stop after 4 stagnant sweeps; transpose capped at 4 passes/sweep. |
| **4. Coordinate Assignment (4-Dir Var-Height B-K + Left-Edge Channels)** | $O(V' + E' \log E')$ | $O(V' + E')$ | 4 linear passes + $O(E' \log E')$ channel coloring + linear overlap-repair guarantee. |
| **5. Waypoint Simplification & Packing** | $O(E' + V \log V)$ | $O(E')$ | Emits $\le 2$ waypoints per straight corridor/back-edge/self-loop; obstacle check bounded to spanned layers. |
| **Total** | **$O(S \cdot (V' + E' \log E'))$** | **$O(V' + E')$** | **Release targets:** `< 2 ms` (50 nodes), `< 20 ms` (500 nodes), `< 100 ms` (2,000 nodes). |

### 3.2 Production Generator (`ProductionGenerator`)

Let $R_{\text{all}}, P_{\text{all}}$ be full-pack recipes/ports (up to 200k recipes in GTNH), $R_{\text{cone}}, \mathcal{R}_{\text{cone}}$ be the pruned cone recipes/resources, and $|\mathcal{C}|$ be evaluated `(recipe, machine)` candidates.

| Stage | Time Complexity | Space Complexity | Practical GTNH (200k Pack) Budget |
|---|---|---|---|
| **A. Lazy `CatalogIncidenceIndex` (once per pack/globals)** | $O(R_{\text{all}} + P_{\text{all}} + M_{\text{all}})$ | $O(R_{\text{all}} + P_{\text{all}})$ (~12–25 MB) | `~15–40 ms` once (cached across all subsequent regenerations). |
| **B. Bidirectional Pruning (Backward + Kahn Forward + Byproduct)** | $O(R_{\text{cone}} + P_{\text{cone}})$ | $O(R_{\text{all}} / 8 + R_{\text{cone}})$ (bitsets) | `~1–5 ms`; auto-raw stop rule prevents hub explosion (`Water`/`Air`/`Ores`). |
| **C. Pre-Solve `NodeEval` Batch** | $O(|\mathcal{C}| \cdot \text{evalCost})$ | $O(|\mathcal{C}|)$ | `~2–15 ms` for typical $|\mathcal{C}| \in [50, 3000]$. |
| **D. GLOP 3-Stage Lexicographic LP** | Sparse simplex on $|\mathcal{C}| + 2|\mathcal{R}_{\text{cone}}|$ vars, $|\mathcal{R}_{\text{cone}}|$ rows (~4–6 nnz/col) | $O(\text{nnz})$ | `~2–30 ms` typical; warm-started across Stages 1→2→3; async worker keeps UI at 60 fps. |
| **E. Elastic Infeasibility Probes (failure only)** | $O(\text{2 sparse LP solves})$ | $O(\text{nnz})$ | `~5–40 ms` only when Tier 1 passes and LP is infeasible. |
| **F. Synthesis + `FactorySolver` Verify + `GraphLayout`** | $O(V_{\text{out}} \log V_{\text{out}} + \text{LP}_{\text{out}})$ | $O(V_{\text{out}} + E_{\text{out}})$ | `~1–8 ms` on typical 5–80 node generated subgraphs. |

---

## 4. Test Strategy & Verification Matrix

Following `AGENTS.md` §5 and `docs/design/ui-decisions.md` §7.3:
- All algorithmic and solver tests run **100% headlessly in `ctest`** (zero GLFW window required).
- **Non-flaky performance testing:** Normal `ctest` runs assert deterministic **structural invariants** (0 overlaps, bounded cone sizes, crossing counts, 0 leaked state, solver parity) and log timings via `LOG(INFO)`; tight wall-clock millisecond assertions are gated behind `FP_STRICT_PERF=1`.

### 4.1 Auto-Layout Test Matrix (`tests/test_graph_layout.cpp`)

| Category | Test Cases & Invariants |
|---|---|
| **Cycle Handling** | 2-cycle (`A <-> B`), 3-cycle, nested SCCs, Kovarex self-loop (`A -> A`), flow-weighted forward chain + small catalyst return loop (asserts the return edge is reversed, **not** the main forward spine!). |
| **Layer Assignment** | Diamond DAG, long-span bypass, multi-sink tree: asserts Network Simplex total edge span $\le$ longest-path span; asserts `BoundaryPortal`s pin to `layer 0` / `layer L_max`; asserts `ResourceSource` sits adjacent to its deep consumer (`layer(c) - 1`), not stranded at layer 0. |
| **Crossing Reduction** | Untangling swapped $K_{2,2}$, butterfly graph, 3-layer permutation, and tall multi-pin node port ordering (2 nodes connected by 4 crossing-free pin pairs vs reversed order: asserts **0 crossings** after layout!). |
| **Real Node Sizes & Non-Overlap** | Heterogeneous mix (`36 px` terminal cards, `240 px` recipe cards, `500 px` 16-pin GTNH-style nodes, `Subgraph` cards) across `Minimal`/`Default`/`Detailed`: asserts **0 pairwise AABB overlaps** (with required `node_gap_y`), exact pin-to-pin Y alignment ($|y_{\text{pin1}} - y_{\text{pin2}}| < 0.01$) on straight chains, `kOutsideLabelGutter` spacing when unconnected/excess pins exist, and grid-snap non-overlap. |
| **Waypoints & `WireGeometry`** | Long-span edge emits $\le 2$ collinear-simplified waypoints avoiding intermediate node AABBs; feedback loop emits 2 waypoints with $|laneY - pinY| \ge 28\text{ px}$ (zero Bezier hairpins); self-loop clears node header; `RightAngle` crowded channel assigns disjoint track X values; **wire-vs-node intersection test** sampling `wire_geom::computeWirePath()` across all 3 `LinkStyle`s! |
| **Selection Mode** | Selecting a 5-node subset inside a 15-node graph: asserts all 10 unselected nodes have **bit-identical** positions; unselected left/right neighbors guide layer order and reduce boundary crossings; selection stays near pre-layout centroid and avoids overlapping unselected AABBs. |
| **Subgraphs & Undo Symmetry** | Running Auto-Arrange at Root with `SubgraphCard`s + crossing links, and inside a Subgraph with `BoundaryPortal`s; single `Ctrl+Z` / `Ctrl+Y` restores exact node/subgraph/portal positions, connection waypoints, crossing waypoints, and `label_waypoint_index`. |
| **Determinism & Scale** | Running layout twice (and with permuted node insertion order) produces identical results; 500-node / 1,000-edge cyclic stress graph asserts 0 AABB overlaps and completes cleanly. |

### 4.2 Production Generator Test Matrix (`tests/test_production_generator.cpp`)

| Category | Test Cases & Invariants |
|---|---|
| **Core Chains & Ready Intermediates** | Linear chain, diamond shared-intermediate, multi-target simultaneous outputs; adding a capped **ready intermediate** (`60/min Screws`) consumes all `60/min` ready stock first and crafts only the shortfall; unlimited ready intermediate skips upstream crafting completely. |
| **All Objectives & Normalization** | Synthetic + Satisfactory fixture tests proving distinct optimal choices across `MinimizeRawInputs`, `MinimizeMachines`, `MinimizeMetric("power")` (including negative-power generators proving **no unboundedness**!), `MinimizeByproducts`, and `CustomWeighted`; fluid-vs-item scaling test verifying `normalize_resource_kinds = true` prevents 1000 L cheap water from outweighing rare items. |
| **Alternates & Blacklist Workflow** | Best alternate chosen by default → blacklisting that recipe switches to next-best alternate → blacklisting a machine switches machine → disabling a raw input (`limit = 0`) switches input resource chain → restoring from `Blacklist` recovers original optimum; reverse-chronological ordering, `Undo Last`, and `Clear All`. |
| **Byproducts & Cycles** | Byproduct reused by sibling branch; catalytic recycling loop (Kovarex self-loop & 2-node catalyst cycle) computes exact net makeup + self-loop/feedback wire; lossless $A \leftrightarrow B$ conversion cycle yields $x_A = x_B = 0$ (no phantom flow); `AllowWithPenalty` vs `MinimizeStrict` vs `ForbidExcess` + `allow_disposal_sinks` ON/OFF. |
| **GameData v4 Mechanics** | Profile `extra_ports` (fuel/catalyst), `chance < 1`, `requires` (`BLOCKED` excluded), `visible_if` / `recipe_visible_if` via Project Globals, `recipe_picker.filters`, `default_param_overrides` (clamping invalid overrides safely), `include_extractor_nodes` ON vs OFF (asserting extractor output respects `limit = 0` and finite caps!). |
| **3-Tier Infeasibility Diagnostics** | Tier 1: blacklisted-only recipe returns `ReenableRecipe` fix; disabled raw input returns `EnableInputResource` fix; blocking pack filter returns `ClearPickerFilters` fix. Tier 2: numeric cap shortfall reports exact missing rate + `RaiseInputLimit` + exact max-achievable `%` (`ScaleTargetsToMax`); `ForbidExcess` unavoidable byproduct reports byproduct ID + `AllowByproductExcess` / `EnableDisposalSinks`. |
| **WYSIWYG `FactorySolver` Parity** | **Mandatory invariant across every feasible test case** (including multi-alternate splits, Minimize Power, capped ready intermediates, and cycles): `FactorySolver::solve(*result.preview_graph)` reproduces every target rate, raw input rate, and recipe machine count within `1e-5`! |
| **Placement & Subgraph Integration** | Flat placement & `Wrap as Subgraph` placement into an existing `FactoryGraph`: verifies non-overlapping placement, derived proxy pins on the new Subgraph Card, `INV-SOLVE-1` parity, and single-step Undo/Redo complete cleanup. |
| **50k Synthetic Pack Scale & Cancel** | Runs `CatalogIncidenceIndex` + bidirectional pruning + solve on the existing synthetic 50k package generator (asserting cone size $\ll 50{,}000$, deterministic optimum, clean cancellation via `cancelFlag`, logged timings). |

### 4.3 UI & Integration Tests (`tests/test_editor_layout_and_generate_ui.cpp`)

Using the shared `ApplicationLifecycleTest` GLFW fixture (run under `xvfb-run` in CI):
- `Ctrl+L` / `Ctrl+Shift+L` Auto-Arrange on whole canvas, selection, and nested Subgraph + `Ctrl+Z` / `Ctrl+Y` symmetry.
- `View > Generator` panel open/close, docking persistence, independent per-tab Generator state across two open project tabs.
- End-to-end UI flow: add target output → generate preview → blacklist recipe → verify `Blacklist (1)` tab & `[Undo]` banner → restore → toggle `Wrap as Subgraph` ON/OFF → place on canvas (and test `Stamp with Cursor` `Esc` cancel vs click confirm).

---

## 5. Sequential Implementation Split (Steps 7b & 7c)

Following Roadmap Decisions **D1** (strictly sequential) and **D11** (Auto-Layout ships first, then Generate reuses it):

```mermaid
flowchart TD
    B1["7b.1 Core GraphLayout Engine (Stages 0-5, Headless, Unit Tests)"]
    B2["7b.2 Auto-Arrange Editor Integration (Selection/Subgraph Undo, Ctrl+L, Settings, UI Tests)"]
    C1["7c.1 Core ProductionGenerator Engine (v4 Pruning, GLOP 3-Stage LP, Infeasibility, WYSIWYG)"]
    C2["7c.2 Generator Dockable Panel & Preview (ImDrawList Preview, Summary, Blacklist Tab, Async)"]
    C3["7c.3 Placement Modes & Polish (Wrap as Subgraph, Cursor Ghost Stamp, Undo, UI Tests)"]

    B1 --> B2 --> C1 --> C2 --> C3
```

| Step | Branch / Scope | Key Deliverables | Recommended Model |
|---|---|---|---|
| **7b — Auto-Arrange** *(can run as 1 task or 7b.1 + 7b.2)* | `feat/auto-layout` | `src/core/graph/GraphLayout.{h,cpp}` (Tarjan + ELS FAS, Network Simplex, Port-Aware Barycenter + Fenwick + Transpose, Pin-Aligned Var-Height Brandes–Köpf, Left-Edge Channels, Style-Agnostic Waypoints, Selection Mode); `FactoryNodeEditor` `Ctrl+L` / `Ctrl+Shift+L` + Context Menus + Undo `CompositeCommand` + spacing preset in Settings; `tests/test_graph_layout.cpp` + UI tests; `docs/CHANGELOG.md` entry. | **Orchestrator (Neon)** |
| **7c.1 — Generator Core LP & Synthesis** | `feat/generate` | `src/core/graph/ProductionGenerator.{h,cpp}` (`CatalogIncidenceIndex`, bidirectional pruning + GTNH auto-raw stop rule, v4 `NodeEval` candidate expansion, 3-stage GLOP LP + coercivity regularizer, 3-tier infeasibility diagnostics + fix actions, greedy spanning-forest wiring, `FactorySolver` WYSIWYG verification/pinning, `GraphLayout` pass); `tests/test_production_generator.cpp` (incl. 50k scale & solver parity). | **Orchestrator (Neon)** |
| **7c.2 — Generator Panel, Interactive Preview & Placement** | `feat/generate` | Dockable `Generator` panel in `Application` / `FactoryNodeEditor` (`View > Generator`, per-tab state, async worker + cancellation, Targets & Auto-Raw/Ready-Intermediate Inputs with `MathInput`, Objective Presets + collapsed Advanced Weights + Pack Filters + Default Param Overrides, Interactive `ImDrawList` Pan/Zoom Preview with direct node blacklisting & Undo banner, `Summary` tab, reverse-chronological `Blacklist (N)` tab with `Restore`/`Undo Last`/`Clear All`, 1-click Infeasibility fix buttons, `Wrap as Subgraph` + `Stamp with Cursor` ghost placement, `PlaceGeneratedGraphCommand`); UI tests; `docs/CHANGELOG.md` entry. | **Orchestrator (Neon)** |
