# Factory Planner — Whole-App UI/UX Audit & Design Decisions

**Status:** Approved design specification (Step 5 audit, locked across three alignment reviews + adversarial architectural review). **Revision 2 (2026-12-05):** owner decisions on Node Mute, Subgraphs, formulas, node geometry, snapping and the fork strategy (see §0.1); cross-cutting requirements added (§7); Step 6 task order revised (§6).  
**Roadmap:** Step 5 (`docs/ROADMAP.md` §4) → drives **Step 6** (`v0.13-alpha`) and prepares the architecture for the dedicated **Subgraphs** step before **Step 7** (Auto-Layout + Generate).  
**Inputs:** `docs/ROADMAP.md`, `docs/audits/ui-inventory.md`, `docs/design/gamedata-v4-spec.md`, `docs/gamedata-v4.md`, `docs/solver.md`, `src/app/Application.*`, `src/editor/factory_planner/FactoryNodeEditor.*`, `src/core/data/RecipeSearchIndex.*`, `src/core/graph/*`, `src/services/ProjectIo.*`, `src/services/UndoRedoSystem.*`, `src/tools/gamedata_tool/IconToolUtils.h`, and `external/imgui-node-editor/*`.

---

## 0. Executive Summary & Locked Decisions

Factory Planner's core engine — GameData v4 formulas, the 4-stage lexicographic OR-Tools LP solver, `gamedata_tool`, `icons.pak`, and async lazy icon loading — already scales cleanly to GTNH's 50k+ recipe catalog. The application's **UI shell, node visuals, recipe picker, and vendored `imgui-node-editor` integration**, however, remain prototypes from v0.10: stock Dear ImGui styling, a cramped non-dockable per-tab side panel, a blind 3-column icon-only recipe picker, opaque-icon-breaking pin status fills, jittery in-node rate text, and severe $O(N^2)$ / leaking `showFlow` bottlenecks.

This document defines the exact **REMOVE / REVISE / ADD** changes for Step 6, grounded in the following locked product decisions:

| ID | Topic | Locked Decision |
|---|---|---|
| **D-UI-1** | Workbench shell | **Lighter VS Code-inspired dockable workbench** in native Dear ImGui Docking: separate dockable panels bound to the active project tab, thin bottom Status Bar, clean VS Code Dark+/Light+ theme. **No Activity Bar and no Command Palette.** |
| **D-UI-2** | Math & number typography | Bundle a dedicated **tabular monospace Regular + Italic font pair** (`JetBrainsMono-Regular.ttf` + `JetBrainsMono-Italic.ttf`, SIL OFL) used for **all** numbers, rates, machine counts, metrics, and italic math expressions—consistent regardless of the user's selected UI prose font. |
| **D-UI-3** | GameData v4 UI extensions | Keep extensions **100% declarative JSON** (no scripting, strictly validated by `gamedata_tool`) across four surfaces: dynamic tier/parameter icons (`icon_param`), node body layout (`node_view`), customizable recipe picker (`recipe_picker`), and flexible Totals sections + standalone dockable panels (`totals_sections`, `panels`). |
| **D-UI-4** | Flow rate placement | **Remove flow rate numbers from inside node cards** so node bounds never jitter on solve. Connected flows render as compact pills on **connections (wires)**; unconnected pin rates, wired `+excess` tags, and bottlenecked wired targets float **outside** the pin. All flow labels auto-hide when zoomed out. |
| **D-UI-5** | Opaque-icon pin states & constraint glyphs | Replace background fills behind pin icons (invisible on opaque GTNH blocks/fluids/cells) with **outer edge pin sockets + 2 px outer accent strips + framed icon slots**. Replace `[P]`/`[T]`/`[L]`/`[!*]` text prefixes with crisp `ImDrawList` **vector glyphs** and subtle saturation bars. |
| **D-UI-6** | Wire-drag guidance | **Compatible-Pin Dimming** during wire dragging: dragging from any pin grays out all incompatible/non-matching resource pins so valid target pins (e.g., all `Oxygen` inputs) pop out immediately across the viewport. |
| **D-UI-7** | Recipe picker | **Canvas Popup** (never permanently docked) driven by GameData v4 `recipe_picker` config, with a **left vertical scrollable Machine/Category tab rail** (icons + names + live match counts, auto-hiding 0-match tabs when filtering), multi-field search (`in:`, `out:`, `m:`, `cat:`, `setup:`), pack-defined filters, and **strictly Per-Craft** amounts + craft time. Reused for in-place `Change Recipe`. |
| **D-UI-8** | Inline math inputs | **Every calculation-related numeric input** (pin constraints, machine constraints, numeric/int node params & project globals) evaluates math expressions (`144*16`, `780*2`, `100/3`) via existing `src/core/expr/`, rendered in **italic/cursive** while editing with live preview. **The formula string is the single source of truth** (persisted and undone); the numeric value is a derived runtime cache recomputed from it. |
| **D-UI-9** | Machine constraints & node mute | Add LP-linear **Machine-Count Constraints** directly on node machine count text (`Limit`/`Target`/`Push`) and **Node Mute** (`M` shortcut + right-click/Inspector): a **plain on/off switch** — a muted node solves exactly as if it were temporarily deleted, while its wires and settings are kept. |
| **D-UI-10** | Dynamic tier/parameter icons | Profile/Machine `"icon_param"` convention (`machines/<id>_<opt>.png` → fallback `machines/<id>.png`) + optional corner tier/option badge (`options/<set>/<key>.png` or colored `label` pill). Statically enumerable by `gamedata_tool` (`check-icons`, `prune-icons`, `pack-icons`, `validate`). |
| **D-UI-11** | Node-editor rework | App-owned `Node::position`/`size` (GUI-free `Vec2` in `core/graph/Node.h`), undoable/serialized `Connection::waypoints`, `Bezier`/`Straight`/`Right-Angle` link styles, configurable snapping (OFF by default; `Alt` **toggles** snapping by default, with a Settings option to switch to hold-to-invert), 4-part `showFlow` + link-culling performance fix, and aggressive pruning of dead vendored code. |
| **D-UI-12** | Subgraphs scheduling & meaning | **Subgraphs are a pure canvas-organization feature and are invisible to the solver**: nodes keep living in one flat `FactoryGraph`; a subgraph only records which nodes are shown inside which collapsible, step-in container. Step 6 keeps the architecture **subgraph-ready** (app-owned `Node` state, scoped Totals, Breadcrumb bar slot, Graph Explorer panel, removal of `imgui-node-editor` Groups). Subgraphs ship as their own dedicated step immediately after Step 6, before Step 7 (Auto-Layout + Generate). |
| **D-UI-13** | `imgui-node-editor` strategy | **Own the fork.** Upstream is bloated and lacks required features, so the vendored copy is treated as app-owned code and shaped for Factory Planner (strip unused subsystems first, then extend). Upstream compatibility is explicitly not a goal. |
| **D-UI-14** | Node geometry | **Deterministic node layout:** node size is computed by a pure, headless `computeNodeLayout()` function from node content + density in canvas units (not measured from rendered ImGui output), so Auto-Layout/Generate can work headlessly and nodes never jump on the first frame. |

### Deliberate Non-Goals (Explicitly Excluded from Step 6)
To keep the app clean, fast, and focused, the following ideas were evaluated and **intentionally excluded**:
- **VS Code Activity Bar & Command Palette** — Native Dear ImGui Docking + `View` menu toggles + `Ctrl+F` Graph Explorer cover layout switching and navigation with less visual clutter.
- **Canvas Minimap** — Overkill given fast `Fit View` (`F`), `Shift+F` (Fit Selection), Graph Explorer jump-to-node, and upcoming Subgraphs.
- **Upstream/Downstream Chain Highlight & Drop-Node-Onto-Wire Insertion** — Unnecessary interaction complexity for Step 6.
- **Align / Distribute Selected Nodes** — Skipped in favor of Step 7 Auto-Layout.
- **Recipe Picker Per-Rate-Unit Toggle** — Picker stays strictly **Per Craft** (plus craft time) to keep recipe comparisons simple and faithful to in-game recipes.
- **Canvas Comment Frames / Annotation Boxes** — Not a priority; Subgraphs cover canvas organization.
- **Shared / Instanced Subgraph Definitions** ("edit one, update all copies") — Subgraphs are plain organization containers; copying a subgraph copies its nodes.
- **ImGui Multi-Viewport** (dragging panels outside the main OS window) — Stays disabled in Step 6 (avoids platform-specific GLFW/Wayland issues).

> [!NOTE]
> Pixel sizes, hex colors, zoom thresholds and timing numbers in this document are **starting values**. Tune them during implementation; the *behavior* is what's locked.

> [!NOTE]
> **GameData schema keys in this document are provisional.** No packs exist yet, and the full GameData schema will be rewritten after this plan, so the `ADD-3` keys show *what capabilities* the UI needs and are not a frozen file format.

### 0.1 Revision 2 — Owner Decisions

| Topic | Decision | Where |
|---|---|---|
| Node Mute | Simple on/off toggle. Muted = solved as if deleted (wires and settings kept). No special starvation or propagation logic. | `ADD-5` |
| Subgraphs | UI-only organization over one flat graph; the solver never sees them. This also settles project-wide ID uniqueness (one ID space already exists) and undo scoping (all commands target the one graph). | `ADD-9`, `D-UI-12` |
| Formulas | Formula string is the source of truth; values are derived caches. Step 6 formulas are pure scalar math (no references to globals or other fields). | `ADD-4`, `D-UI-8` |
| Node geometry | Deterministic `computeNodeLayout()`; measured size is only a debug cross-check. | `REV-6`, `D-UI-14` |
| Snapping modifier | `Alt` tap toggles snapping (default); Settings can switch to hold-to-invert. | `REV-7` |
| Shortcuts overlay | `Ctrl+/` (replaces `?`). | `REV-9`, §5.1 |
| Fork strategy | Own and customize `imgui-node-editor`; prune first, then extend. | `D-UI-13`, §6 |
| GameData UI schema | Provisional; final schema rewritten after this plan. | `ADD-3` |
| Comment frames | Not a priority. | Non-Goals |
| Virtual Resource Source / Sink | `Shift+Drag` from any pin to empty canvas creates a connected compact Resource Source (from input) or Resource Sink (from output) node and focuses its rate `MathInput` (no dummy recipes or manual sum formulas needed). Included in Task 6.9. | `ADD-10`, §6 Task 6.9 |

---

## 1. Competitive UX Comparison

Comparing Factory Planner against the four strongest factory-planning tools clarifies where Factory Planner already excels and which proven UX ergonomics we should adopt or surpass:

| Dimension | Factory Planner (Current v0.12) | Satisfactory Tools | Factorio's FactoryPlanner | YAFC (Yet Another Factorio Calculator) | Satisfactory Modeler | **Factory Planner (Target v0.13+)** |
|---|---|---|---|---|---|---|
| **Core Model** | Freeform directed graph + 4-stage lexicographic LP (`LIMIT`/`TARGET`/`PUSH`) | Black-box LP generator → static Sankey diagram | Hierarchical tabular subfloors + matrix/LP solver | Hierarchical tabular sheets + cost-weighted LP | Freeform node graph + local propagation | **Freeform graph + exact global LP** (cycles & multi-goal water-filling) **+ solver-transparent Subgraphs** for canvas organization |
| **Multi-Game / GTNH Scale** | GameData v4 formulas, `icons.pak`, 50k+ clipped search | Satisfactory only | Factorio runtime Lua only | Factorio Lua dump only (handles Pyanodons/Seablock well) | Satisfactory only | **Universal GameData v4** + pack-declared picker tabs, node views, and side panels |
| **Recipe Picker & Comparison** | Blind: icon-only 3-col table, no amounts/time/machine/filters | Toggle alternates in sidebar list | Rich modal with I/O icons + amounts + time + machine tabs | Rich searchable modal with costs, I/O amounts, machine tabs | Visual category picker | **GameData-defined vertical machine rail + multi-field search + Per-Craft amounts/chances/time/tier/setup** |
| **Flow Rate Readability** | Inside node pins (causes node width jitter); zero wire labels | Numbers on Sankey bands | Tabular columns (items/s, belts, machines) | Tabular columns (items/s, fuel, power) | **Clean numbers on connections**, compact nodes | **Numbers on connections + outside unconnected pins**, stable non-jittering nodes, zoom LOD |
| **Totals, Balance & BOM** | Schema metrics only; no I/O balance, no machine BOM, no selection totals | Global inputs/outputs/power/buildings | Per-subfloor & total ingredients, products, byproducts, building counts | Per-sheet & total items, buildings, power, pollution | Per-outpost inputs/outputs/power | **Scoped (`Project` / `Subgraph` / `Selection`) Metrics + Resource I/O Balance + GameData-flexible Machine Breakdown with rich hover summaries** |
| **Constraints & Math Input** | Pin rate only (`strtod` + SI); no machine constraint; no math expressions | Target outputs + max raw inputs | Target items OR target machine count; **inline math expressions** | Target items/buildings; inline math | Target outputs OR machine count; inline math | **Pin + Machine-Count constraints + Node Mute (`M`) + italic persistent inline math (`144*16`) everywhere** |
| **Large-Graph Ergonomics** | Quadtree node culling; unculled links; `showFlow` $O(N^2)$ lag; no error list; no node search | Auto-generated Sankey (uneditable layout) | Subfloors collapse complexity | Multi-page sheets + NEI-like search | Outpost subgraphs + orthogonal wires | **App-owned state + waypoints + orthogonal/bezier wires + flow LOD + Problems panel + Graph Explorer + upcoming Subgraphs** |

### Key Takeaways Driving Our Decisions
1. **Beat Satisfactory Modeler on solver power while matching its clean graph readability:** Moving flow rates off node pins onto connections (and floating outside unconnected pins) plus orthogonal/waypoint routing gives Satisfactory Modeler's visual clarity *on top of* Factory Planner's exact cyclic multi-goal LP solver.
2. **Adopt Factorio FactoryPlanner / YAFC's tabular calculation ergonomics:** Scoped **Resource I/O Balance** + **Machine Breakdown** (grouped flexibly by `machine + tier` for GTNH with hover metric summaries) + **Machine-Count Constraints** + **Inline Math Expressions** (`144*16`) turn the side panels into a genuine build-ready engineering workbench.
3. **Adopt Minecraft NEI/EMI's machine-tab mental model for GTNH:** A vertical scrollable machine/category rail inside the Recipe Picker with live match counts solves the "200k recipes across 150 machines" navigation problem cleanly.

---

## 2. REMOVE — Bloat, Dead Subsystems & Broken Patterns

### Summary Table

| ID | Item | Primary Location | Priority | Effort |
|---|---|---|---|---|
| `REM-1` | Hardcoded non-dockable per-tab `##EditorSidePanel` | `FactoryNodeEditor.cpp:418-423, 3818-3937` | **P0** | S |
| `REM-2` | Stock raw `ImGui::StyleColorsDark/Light()` & ASCII chrome buttons (`<`, `>`, `P`) | `Application.cpp:436-441`, `FactoryNodeEditor.cpp:1913, 3829, 3839` | **P0** | S |
| `REM-3` | In-node pin rate text, behind-icon `AddRectFilled` status boxes & `[P]`/`[T]`/`[L]`/`[!*]` text tags | `FactoryNodeEditor.cpp:1304-1331, 1487-1522, 3389-3414` | **P0** | S |
| `REM-4` | `imgui-node-editor` Groups, `SizeAction`, `HintBuilder` & `Shift+Drag` group marquee | `imgui_node_editor.cpp:1374-1375, 3779-3949, 4138, 5521-5664` | **P1** | M |
| `REM-5` | `imgui-node-editor` `ShortcutAction` & `BeginShortcut`/`Accept*` API | `imgui_node_editor.cpp:1372-1373, 4451-4565` | **P1** | S |
| `REM-6` | `imgui-node-editor` internal node persistence, `Config` callbacks & `crude_json` | `imgui_node_editor.cpp:2718-2986, 5831-5920`, `crude_json.*`, `ProjectIo.cpp:101-125, 350-419` | **P0** | M |
| `REM-7` | Unused vendored files under `external/imgui-node-editor/` (`examples/`, `docs/`, nested deps) | `external/imgui-node-editor/{examples,docs,.github,misc,external}` | **P2** | S |
| `REM-8` | Hardcoded always-on 16 px pin-pivot snapping & invisible grid draw loop when `showGrid == false` | `imgui_node_editor.cpp:1494-1509, 4038-4078` | **P1** | S |

---

### Detailed `REMOVE` Items

#### `REM-1` — Non-dockable per-tab `##EditorSidePanel`
- **Where:** `src/editor/factory_planner/FactoryNodeEditor.cpp:418-423, 484-489, 3818-3937`
- **Priority:** `P0` · **Effort:** `S`
- **Rationale:** Currently each project tab renders a hardcoded `BeginChild("##EditorSidePanel")` clamped to `210–265 px` that vanishes below `360 px`, cannot be resized or docked to the left/bottom, duplicates layout state per tab, and jams Rate Unit, Precision, Graph Totals, Project Globals, and Node Properties into one cramped scroll column.
- **Replaced by:** Separate dockable workbench panels (`REV-1`, `REV-2`, `REV-3`, `ADD-2`) and the bottom Status Bar (`ADD-1`).

#### `REM-2` — Stock Dear ImGui styling & ASCII placeholder buttons
- **Where:** `src/app/Application.cpp:436-441`, `src/editor/factory_planner/FactoryNodeEditor.cpp:1913, 3829, 3839`
- **Priority:** `P0` · **Effort:** `S`
- **Rationale:** Raw `ImGui::StyleColorsDark()` / `StyleColorsLight()` gives the app a dated prototype look (harsh primary blue highlights, heavy borders, inconsistent padding), and single-letter ASCII controls (`<`, `>`, `P` for preferred machine) hurt clarity and aesthetics.
- **Replaced by:** Custom VS Code Dark+/Light+ theme tokens and crisp `ImDrawList` vector glyphs (`REV-1`, `REV-2`).

#### `REM-3` — In-node pin flow numbers, behind-icon status fills, and `[P]`/`[T]`/`[L]`/`[!*]` tags
- **Where:** `src/editor/factory_planner/FactoryNodeEditor.cpp:1304-1331, 1487-1522, 3389-3414`
- **Priority:** `P0` · **Effort:** `S`
- **Rationale:**
  1. Rendering flow rate text *inside* the node changes node width whenever solved values change (`10` → `10.3333`), causing nodes to resize, pins to shift, and layouts to jitter.
  2. Drawing red/green/orange `AddRectFilled` *behind* pin `ImGui::Image` only works for transparent Satisfactory cutout sprites; in **GTNH / Minecraft**, opaque 64×64 block/fluid/cell textures cover 100% of the rect, making the status color **completely invisible**.
  3. ASCII tags `[T]`, `[L]`, `[P]`, `[!T]`, `[!L]`, `[!P]` add horizontal clutter and look unpolished.
- **Replaced by:** Zero internal pin rates + connection flow pills + floating outside rates (`ADD-7`, `REV-5`), outer pin sockets + 2 px edge accent strips + framed icon slots (`REV-5`), and `ImDrawList` vector constraint glyphs (`REV-5`).

#### `REM-4` — `imgui-node-editor` Groups, `SizeAction`, `HintBuilder` & `Shift+Drag` group marquee
- **Where:** `external/imgui-node-editor/imgui_node_editor.h:163-164, 192-193, 227-228, 330, 333-338, 366`, `imgui_node_editor.cpp:666-682, 737-880, 1374-1375, 1401-1439, 1473-1484, 3779-3949, 4138, 4232-4241, 5521-5664`
- **Priority:** `P1` · **Effort:** `M`
- **Rationale:** Factory Planner never calls `ed::Group()` or `ed::BeginGroupHint()`, yet `SizeAction`, group z-sorting, group region hit-testing, and `Shift+Drag` group marquee (which currently selects nothing on canvas!) run every frame. Real hierarchical **Subgraphs** (`ADD-9`) completely supersede visual group boxes.
- **Migration:** Remove all group types, APIs, style enums, `SizeAction`, and `HintBuilder` in Task 6.1 (`refactor/ne-prune`), simplifying z-order channel sorting and `Node` structs.

#### `REM-5` — `imgui-node-editor` `ShortcutAction` & `BeginShortcut`/`Accept*` API
- **Where:** `external/imgui-node-editor/imgui_node_editor.h:413-422`, `imgui_node_editor.cpp:1372-1373, 4442-4642`
- **Priority:** `P1` · **Effort:** `S`
- **Rationale:** Factory Planner handles all shortcuts in `Application::handleShortcuts()` and never calls `ed::BeginShortcut()`. However, `ShortcutAction::Accept()` still runs every frame inside `ed::End()`, silently capturing `Ctrl+D` and `Space` into `m_CurrentAction` for 1 frame! Removing it eliminates dead code and frees `Space` (Quick Add Recipe) and `Ctrl+D` (Duplicate Selection).

#### `REM-6` — `imgui-node-editor` internal node persistence, `Config` callbacks & `crude_json`
- **Where:** `external/imgui-node-editor/imgui_node_editor.h:70-104, 113, 116-123, 296-300, 373`, `imgui_node_editor.cpp:2718-2986, 5831-5920`, `external/imgui-node-editor/crude_json.{h,cpp}`, `misc/crude_json.natvis`, `src/services/ProjectIo.cpp:101-125, 350-419`
- **Priority:** `P0` · **Effort:** `M`
- **Rationale:** Factory Planner already disables all `Config` file/callback hooks (`FactoryNodeEditor.cpp:307-313`), only using `SerializeSettingsToString()` / `ApplySettingsFromString()` (backed by vendored `crude_json`) to round-trip node positions and camera view into `ProjectIo`'s `nlohmann::json`. Once `Node` owns position/size (`REV-6`) and `ProjectIo` reads/writes camera scroll/zoom directly via `ed::GetView()` / `ed::SetView()`, `NodeSettings`, `Config` persistence callbacks, and `crude_json` have zero remaining callers.

#### `REM-7` — Unused vendored upstream directories & duplicate dependencies in `external/imgui-node-editor/`
- **Where:** `external/imgui-node-editor/examples/`, `docs/`, `.github/`, `misc/`, and `external/imgui-node-editor/external/{DXSDK,ScopeGuard,gl3w,imgui}`
- **Priority:** `P2` · **Effort:** `S`
- **Rationale:** These directories are unused upstream leftovers (including an entire stale copy of Dear ImGui and DirectX SDK headers!). **Critical check:** `src/common/TextureUtils.cpp:6` currently includes `"imgui-node-editor/external/stb_image/stb_image.h"`. Relocate `stb_image.h` cleanly to `external/stb/stb_image.h` (with its license header intact), update that single `#include`, and then delete the entire `external/imgui-node-editor/external/` tree alongside `examples/`, `docs/`, `.github/`, and `misc/`.

#### `REM-8` — Hardcoded always-on 16 px pin-pivot snapping & invisible grid draw loop
- **Where:** `external/imgui-node-editor/imgui_node_editor.cpp:1494-1509` (grid loop), `4038-4078` (snapping), `src/app/Application.cpp:468-470`
- **Priority:** `P1` · **Effort:** `S`
- **Rationale:**
  1. `DragAction::Process()` unconditionally snaps dragged nodes to a hardcoded 16 px grid via an experimental pin-pivot alignment loop (`TODO` in upstream code) with no config toggle.
  2. When `showGrid == false`, `Application.cpp:468-470` sets `StyleColor_Grid = StyleColor_Bg`, so `imgui_node_editor.cpp:1505-1508` still iterates and emits dozens of invisible background-colored `AddLine` calls every frame! Add an explicit `bool ShowGrid` (or alpha == 0 early-out) to skip the loop completely when disabled.

---

## 3. REVISE — Existing Features to Rework

### Summary Table

| ID | Area | Primary Location | Priority | Effort |
|---|---|---|---|---|
| `REV-1` | Clean VS Code dockable workbench, theme & dedicated tabular math/number font | `Application.cpp:99-160, 224-335, 436-476`, `SettingsEditor.cpp` | **P0** | M |
| `REV-2` | Inspector panel (single + multi-node bulk edit, machine picker, Change Recipe) | `FactoryNodeEditor.cpp:1839-1931, 3632-3716` | **P0** | M |
| `REV-3` | Scoped Totals & Balance panel (Project / Subgraph / Selection, I/O Balance, flexible Machine Breakdown) | `FactoryNodeEditor.cpp:3583-3630`, `NodeEvaluator.h:88-90` | **P0** | M |
| `REV-4` | GTNH-grade GameData-driven Canvas Popup Recipe Picker | `FactoryNodeEditor.cpp:2145-2342`, `RecipeSearchIndex.*` | **P0** | L |
| `REV-5` | Node card redesign (zero internal rates, deterministic layout, `node_view`, colorblind & opaque-safe pins, vector constraint glyphs, outside tags) | `FactoryNodeEditor.cpp:1230-1575, 3389-3414` | **P0** | M |
| `REV-6` | App-owned node state (`Node::position` & deterministic `Node::size`, headless undo, indexed `FindNode`) | `Node.h`, `FactoryGraph.*`, `ProjectIo.*`, `UndoRedoSystem.*`, `CopyBuffer.h`, `imgui_node_editor.*` | **P0** | L |
| `REV-7` | Configurable grid snapping (OFF by default; `Alt` toggles by default, optional hold-to-invert) | `SettingsManager.h`, `SettingsEditor.cpp`, `imgui_node_editor.*` | **P1** | S |
| `REV-8` | `showFlow` & large-graph performance (4-part fix + viewport link culling + flow LOD) | `imgui_node_editor.cpp:3130-3335`, `FactoryNodeEditor.cpp:703-709, 1578-1588` | **P0** | M |
| `REV-9` | Discoverability & keyboard flow cleanup | `Application.cpp:566-836`, `FactoryNodeEditor.cpp:1737-2143` | **P1** | S |

---

### Detailed `REVISE` Items

#### `REV-1` — Clean VS Code Dockable Workbench, Theme & Dedicated Math/Number Font
- **Where:** `src/app/Application.cpp:99-160, 224-335, 436-476`, `src/editor/settings_editor/SettingsEditor.cpp`
- **Priority:** `P0` · **Effort:** `M`
- **Rationale:** Visual cleanliness and flexible docking are foundational to multi-panel factory engineering (GTNH / Factorio / Satisfactory).
- **Target Design:**
  - **Custom VS Code Dark+ & Light+ ImGui Theme** (no new dependencies; centralized in a single `ThemePalette` POD struct in `Theme.h` so canvas, pin, wire, pill, and ImGui colors are never scattered as raw hex literals):
    - **Dark+ palette:** Canvas bg `#18181B`, Panel bg `#1E1E1E`, Sidebar/Title bg `#252526`, Header/Tab active `#1E1E1E` with `#007ACC` top/accent indicator, Subtle 1 px borders `#2D2D30`, Primary text `#CCCCCC`, Muted text `#858585`, Node card bg `#26272B` (92% opacity), Node header `#2F3137`, Node border `#3E4047`, Hover `#3B82F6` / `#3794FF`, Selection `#F59E0B` / `#E5A93C`.
    - **Light+ palette:** Canvas bg `#F5F6F8`, Panel bg `#FFFFFF`, Sidebar bg `#F3F3F3`, Borders `#E0E0E0`, Accent `#0066B8`, Node card bg `#FFFFFF`, Node header `#F0F2F5`, Node border `#D0D4DC`.
    - **Geometry tokens:** `WindowRounding = 0`, `FrameRounding = 3`, `PopupRounding = 4`, `TabRounding = 3`, `WindowBorderSize = 1`, `FrameBorderSize = 0` (1 px on inputs), `ScrollbarSize = 10`, `ItemSpacing = (8, 5)`, `FramePadding = (6, 4)`.
  - **Typography & Dedicated Math/Number Font (`D-UI-2`):**
    - Default UI prose font changes from `DroidSans.ttf` to `NotoSans-Regular.ttf` (already bundled in `data/assets/fonts/`). Existing fonts remain selectable in Settings.
    - Bundle **`JetBrainsMono-Regular.ttf`** and **`JetBrainsMono-Italic.ttf`** (SIL OFL) under `data/assets/fonts/mono/` (or a dedicated subdirectory excluded from the UI prose font dropdown so the dropdown stays clean).
    - Expose a small `FontRegistry` helper (`uiFont()`, `mathFont()`, `mathItalicFont()`), all scaled proportionally from `settings.fontSize`:
      - `mathFont()` (tabular monospace Regular): used for **all** rates, machine counts, totals, metrics, recipe picker amounts/craft times, and numeric badges.
      - `mathItalicFont()` (tabular monospace Italic): used for **active/stored math expressions** (`144*16`, `780*2`, `100/3`) inside `MathInput` fields (`ADD-4`).
  - **Dockable Panel Architecture (`D-UI-1`):**
    - Root dockspace spans main viewport **minus** Menu Bar (top) and Status Bar (bottom, `ADD-1`).
    - **No Activity Bar and no Command Palette.**
    - Built-in dockable windows (each follows the currently focused `FactoryNodeEditor` tab, toggled under `View` menu, persisted in `docking_layout.ini`):
      - **Central Dock Node:** Project editor tabs (one per open `.fpp`).
      - **Right Dock (default):** `Inspector` (top) and `Totals & Balance` (bottom or tabbed with `Project Globals` + pack custom panels; pack panels use stable namespaced ImGui IDs `"<Title>###pack_panel:<game_id>:<panel_id>"` so switching packs or renaming titles never breaks `docking_layout.ini`).
      - **Left Dock (default collapsed/tabbed):** `Graph Explorer` (`ADD-2`).
      - **Bottom Dock (default collapsed/auto-openable):** `Problems` (`ADD-2`).
    - `Window > Reset Window Layout` rebuilds this clean deterministic split via `ImGui::DockBuilderSplitNode`.
    - **Active-Tab Latching & Edit Commit:** Panels always follow the last focused project tab (`m_activeEditor`). Switching `m_activeEditor` immediately calls `commitPendingEdits()` on the previous tab so no half-edited parameter or constraint is orphaned.
    - **Shortcut Scope Split (critical for dockable panels):** Separate `Application::handleShortcuts()` (`Application.cpp:752-835`) into **Active-Project** shortcuts (`Ctrl+S`, `Ctrl+Shift+S`, `Ctrl+Z`, `Ctrl+Y`/`Ctrl+Shift+Z`, `Ctrl+F`, `Ctrl+/` — active whenever `m_activeEditor >= 0`, even while focus is inside `Inspector`, `Totals & Balance`, `Project Globals`, `Problems`, or `Graph Explorer`, still respecting `!io.WantTextInput` for Undo/Redo) vs. **Canvas-Only** shortcuts (`Space`, `Delete`, `Ctrl+A`, `Ctrl+C`/`X`/`V`/`D`, `F`, `Shift+F`, `Z`, `M`, `Ctrl+0`, `Alt` snap toggle — active only when the canvas window is focused and `!io.WantTextInput`).
  - **Crisp Vector Chrome Icons:** Replace ASCII `<`, `>`, `P`, `X` and Unicode dingbats (`✓`, `⚠`) with lightweight `ImDrawList` vector primitives (chevron, star/pin for preferred machine, close cross, filter funnel, checkmark, warning/error badges) so UI chrome never depends on font symbol coverage.

#### `REV-2` — Inspector Panel (Single + Multi-Node Bulk Edit)
- **Where:** `src/editor/factory_planner/FactoryNodeEditor.cpp:1839-1931, 3632-3716`
- **Priority:** `P0` · **Effort:** `M`
- **Rationale:** Currently `Node Properties` cannot change a node's machine, cannot change a node's recipe (even though `ChangeRecipeCommand` already exists in `UndoRedoSystem.h:298`!), cannot bulk-edit multiple selected nodes, and shows only `"N nodes selected."` on multi-selection.
- **Target Design:**
  - **Single-node selection:**
    1. **Header:** Dynamic node icon (`icon_param` resolved) + recipe/node name + status pill (`OK` / `WARN` / `BLOCKED` / `ERROR` / `UNRESOLVED` / `MUTED`) + quick **Mute (`M`)** icon toggle.
    2. **Recipe Row:** Current recipe name + **"Change Recipe..."** button → opens the upgraded Recipe Picker (`REV-4`) in replace mode and executes `ChangeRecipeCommand` (preserving matching resource connections).
    3. **Machine Row:** Clipped Machine selector combo (moved from context-menu-only to Inspector as well, showing icon + speed) + crisp **Star** vector toggle button for Preferred Default Machine (replacing `"P"`).
    4. **Machine Count & Constraint Row:** Solved `machine_count` in `mathFont()` + inline `MathInput` **Machine-Count Constraint** (`ADD-5`) + compact `Auto / Limit / Target / Push` selector.
    5. **Diagnostics & Setup:** Evaluation/metric messages (wrapped, colored) and recipe `setup` items with icons.
    6. **Parameters:** Grouped schema parameters using `MathInput` (`ADD-4`) for all numeric/int params.
    7. **Node Metrics:** All enabled post-solve metrics in `mathFont()` with right-aligned tabular values.
  - **Multi-node selection (`N > 1`):**
    1. Header: `"N nodes selected"` + quick **Mute / Unmute All (`M`)** toggle + summary link to `Totals & Balance (Selection)`.
    2. **Common Machine Selector** (when all selected nodes share ≥1 compatible visible machine): shows current value or `"<Mixed>"`; changing applies a single `CompositeCommand` of `ChangeMachineCommand`.
    3. **Shared Parameters** (intersection of visible profile parameters across selected nodes): displays uniform value or `"<Mixed>"`; editing commits a single undoable `CompositeCommand` of `ChangeNodeParamCommand` (enabling 1-click MV → HV tier upgrades across 20 GTNH machines or 100% → 250% clock updates across 15 Satisfactory Constructors!).
  - **Empty selection:** Shows subtle hint (`"Select one or more nodes to inspect or bulk-edit."`) and active project summary (game pack, node/link counts).

#### `REV-3` — Scoped Totals & Balance Panel
- **Where:** `src/editor/factory_planner/FactoryNodeEditor.cpp:3583-3630`, `src/core/data/NodeEvaluator.h:88-90`
- **Priority:** `P0` · **Effort:** `M`
- **Rationale:** Players need **Net Raw Inputs**, **Net Outputs**, **Excess Byproducts**, and **Machine Bill of Materials** (grouped by `machine + tier` in GTNH!) — not just top-level metrics — and need them scoped to the **Whole Project**, the **Current Subgraph**, or the **Current Selection**. `NodeEvaluator::aggregateMetricTotals(pkg, span<NodeMetricsResult>)` already accepts any arbitrary node slice.
- **Target Design:**
  - **Scope Switcher Bar** at top of the panel: segmented toggle **`Project`** | **`Subgraph`** *(disabled/hidden until Subgraphs step lands, or reflects active scope)* | **`Selection (N)`** (auto-highlights when `N > 0`; optional pin toggle to stay on Project).
  - **Composable Sections** rendered from GameData's `totals_sections` (`ADD-3`) — or built-in defaults when the pack defines none:
    1. **Metrics Summary (`metrics_summary`):** All `display: totals` metrics (split-sign `+` / `-` / `Net`, SI auto-scaling, tabular `mathFont()` alignment).
    2. **Resource I/O Balance (`resource_balance`):** Computed directly over the scoped node set (boundary flows crossing out of/into the scoped set + unconnected pins + excess outputs):
       - **Inputs (Imports / Raw):** Resource icon + name + right-aligned rate in `mathFont()`.
       - **Outputs (Exports / Net):** Resource icon + name + right-aligned rate.
       - **Excess (Byproducts / Unconsumed):** Amber-highlighted unconsumed outputs.
       - Clicking any resource row highlights/selects contributing nodes on canvas (or filters Graph Explorer).
    3. **Machine / Group Breakdown (`group_breakdown`):**
       - Default (when pack omits config): grouped by `machine.id`, rounding `sum_ceil`.
       - GameData-customizable (e.g., GTNH groups by `["machine.id", "param.voltage_tier"]` so `Macerator (LV)` and `Macerator (HV)` appear as distinct rows with their respective dynamic `icon_param` icons!).
       - Each row shows: `[Resolved Icon]` · `Name` · `[Optional Param/Tier Badge]` · right-aligned **`exact`** (muted/grayed `mathFont()`) + **`rounded`** (primary `mathFont()`, computed via GameData's `count_rounding`: `sum_ceil` vs. `ceil_sum`).
       - **Rich Hover Summary Tooltip** on every breakdown row: summarizes **all aggregated metrics** for the nodes in that group (e.g., Energy/EU/t, Power MW, Pollution, Power Shards, Somersloops, Modules) using `aggregateMetricTotals()`, plus key parameter summary and the contributing recipe list (up to top 10 + `"…and K more"`).
       - **Click Row:** Selects all nodes belonging to that group on the canvas (`Shift+Click` appends to selection; double-click fits camera to those nodes).

#### `REV-4` — GTNH-Grade GameData-Driven Canvas Popup Recipe Picker
- **Where:** `src/editor/factory_planner/FactoryNodeEditor.cpp:2145-2342`, `src/core/data/RecipeSearchIndex.*`
- **Priority:** `P0` · **Effort:** `L`
- **Rationale:** At GTNH scale (50k–200k recipes across ~150 machines), an icon-only 3-column popup with single-substring search makes distinguishing recipes impossible. Users need NEI/EMI-grade machine tabs, multi-field search (`in:`, `out:`, `m:`, `cat:`, `setup:`), pack-defined filters, and Per-Craft I/O amounts, chances, craft times, machines/tiers, and setup items — while preserving `< 5 ms` filter latency.
- **Target Design:**
  - **Presentation (`D-UI-7`):** Resizable floating **Canvas Popup** (default `920×560`, clamped to viewport) opened by:
    - Right-clicking empty canvas,
    - Dragging a wire from a pin onto empty canvas (auto-binds `out:<res>` or `in:<res>` context),
    - Pressing `Space` while canvas is focused (places node at cursor),
    - Clicking **"Change Recipe..."** in Inspector or Node Context Menu (replace mode via `ChangeRecipeCommand`).
  - **Layout (3 zones):**
    1. **Top Search & Filter Bar:**
       - Auto-focused search input with hint: `"Search recipes… (in: out: m: cat: setup:)"` + clear `×` button + match count badge (`"142 / 54,120"` in `mathFont()`).
       - Active drag-context chip when opened from a pin (e.g., `[Output: Crushed Copper ×]`, removable if user wants to browse freely).
       - **Filter row:** Quick scope chips (`Any` / `Input` / `Output` / `Machine`) + GameData-defined `recipe_picker.filters` controls (e.g., GTNH *Max Voltage Tier* enum combo, *Cleanroom* tri-state toggle; Satisfactory *Alternates* toggle) + **Sort** combo (`Relevance` | `Name` | `Craft Time` | `Inputs` | pack-declared numeric `recipe.<attr>` sorts like `EU/t`).
    2. **Left Vertical Scrollable Tab Rail (`190–220 px` wide, collapsible):**
       - Driven by GameData `recipe_picker.tabs` (`by: "machine"` | `"category"` | custom list; default: `by: "machine"` when pack has `> 1` machine).
       - Starts with **`All`** tab, followed by machine/category entries showing `[Machine Icon] Name` + right-aligned live match count (`mathFont()`).
       - **Auto-filters to tabs with `count > 0`** whenever a search query or pin context is active (critical for 150-machine GTNH so only relevant machines appear!).
       - Clicking a tab filters the recipe list immediately without clearing the text query.
    3. **Main Clipped Recipe Table (`ImGuiListClipper`, fixed 2-line row height ~`46–52 px` for 50k smoothness):**
       - **Strict Per-Craft display (`D-UI-7`):** Amounts always show raw per-craft recipe quantities (never scaled by project rate unit) alongside explicit craft time (`2.5s` or `50t`).
       - **Column 1 — Inputs (`~30%`):** Compact `[Icon + amount]` chips (e.g., `[Iron Ore] 2`, with muted `%` badge if `chance < 1`, e.g., `10%`), plus subtle outlined **Setup / Circuit chip** (`[#1]` or setup resource icon + count) separated by a thin divider. Hovering any chip shows full resource name, exact amount, chance, and catalyst info.
       - **Column 2 — Recipe & Machine (`~40%`):**
         - *Line 1:* **Recipe Name** (bold/primary) + pack `row_meta` badges (e.g., GTNH `[MV · 120 EU/t]`, `[1800K]`, Satisfactory `[Alt]`).
         - *Line 2:* Compatible **Machine icon(s) + primary machine name** (`+N` overflow pill if >3 compatible machines) · **Craft time** (`2.5s` in `mathFont()`).
       - **Column 3 — Outputs (`~30%`, right-aligned):** `[Icon + amount + optional chance%]` chips mirroring Inputs.
  - **Keyboard Flow:**
    - Opens with focus in Search input.
    - `Up` / `Down` / `PageUp` / `PageDown` move highlighted row (scrolls viewport cleanly with `ImGuiListClipper`).
    - `Enter` confirms highlighted recipe (first row highlighted by default when results non-empty).
    - `Tab` / `Shift+Tab` cycles focus between Search → Filter bar → Tab rail.
    - `Esc` closes popup cleanly without side effects.
  - **`RecipeSearchIndex` Upgrade (Headless, in `core_gamedata`):**
    - Precompute per-recipe: lowered tokens for recipe name, input resource names/ids, output resource names/ids, compatible machine names/ids, category id, and setup item names/ids; plus per-machine/per-category inverted posting lists (`std::vector<uint32_t>`).
    - **200k-recipe load & filter performance:** Never evaluate `recipe_picker.row_meta` eagerly across all recipes at load time—evaluate `row_meta` **only for the ~15–20 visible rows inside `ImGuiListClipper`** (~0.02 ms/frame, 0 ms load cost). Lazy-cache `recipe_picker.filters`, `sorts`, and `tabs.custom` bitsets/values on first activation (recomputing only when `globals` change if the expression reads `global.*`), with a direct `recipe.attrs` fast-path for simple attribute predicates to avoid per-recipe `EvalEnv` allocation.
    - Multi-token whitespace-split AND matching (`"poly eth chem"` matches any recipe containing all three tokens across fields; explicit prefixes `in:`, `out:`, `m:`, `cat:`, `setup:` narrow the match to that field).
    - Target `< 5 ms` filter latency on 50k–200k synthetic & GTNH packs in Release builds (verified via structural count assertions in `ctest` + logged benchmark timings per §7.3 so CI never flakes).

#### `REV-5` — Node Card Redesign (Zero Internal Flow Rates, Opaque-Safe Pins, Vector Constraint Glyphs)
- **Where:** `src/editor/factory_planner/FactoryNodeEditor.cpp:1230-1575, 3389-3414`
- **Priority:** `P0` · **Effort:** `M`
- **Rationale:** Removing solved rate strings from inside nodes stops solver-driven width jitter (`D-UI-4`), outer sockets/accents fix invisible status colors on opaque GTNH textures (`D-UI-5`), and GameData `node_view` + View Density let nodes stay both informative and compact.
- **Target Design:**
  - **Node Card Anatomy (3 clean zones, zero flow numbers inside the node box):**
    1. **Compact Header Strip** (shown in `Default` and `Detailed` density; hidden in `Minimal`):
       - Subtle tinted header bar (`#2F3137` dark / `#F0F2F5` light) showing truncated **Recipe Name** (or custom node name) + status indicator dot/badge if `WARN`/`BLOCKED`/`ERROR`/`UNRESOLVED`/`MUTED` + optional GameData `node_view.header_badges` (e.g., GTNH `[HV]` colored pill or circuit `#1`).
    2. **3-Column Body:**
       - **Left Column (Input Pins):** Only `[Outer Edge Socket] [2 px Status Accent] [Framed Resource Icon (padded 1.5 px)] [Vector Constraint Glyph if constrained]` (+ optional resource name in `Detailed` mode only). **No rate text inside node.**
       - **Middle Column (Machine & `node_view`):**
         - Dynamic Machine Icon (`icon_param` resolved, `2 × kLayoutEm` canvas square, with optional corner tier/option badge from `ADD-3`).
         - **Inline Editable Machine Count** in `mathFont()` (e.g., `2.40`) + vector constraint glyph beside it if node has a Machine-Count Constraint (`ADD-5`). Left-click focuses an inline `MathInput` directly on the node body (no popover menu): `Enter` or left-click outside applies (empty clears constraint); `Esc` or right-click outside cancels; right-click on the machine count/input clears the constraint immediately. Explicit `Auto / Limit / Target / Push` mode override lives in the Inspector (and Node Context Menu).
         - GameData `node_view.rows` (or fallback `ui.placement == Body` params, `display == Body` metrics, and `setup` chips) — hidden in `Minimal` density.
       - **Right Column (Output Pins):** Mirror of Left Column: `[Vector Constraint Glyph if constrained] [Framed Resource Icon] [2 px Status Accent] [Outer Edge Socket]`. **No rate text inside node.**
  - **Opaque-Icon & Colorblind-Safe Pin Status Indicators (`D-UI-5`):**
    - Remove `AddRectFilled` behind icons completely (`REM-3`).
    - Render a crisp **Pin Socket** (`r = 4 px` at outer edge of pin) pairing **distinct shape + color** so red-green colorblind users can distinguish pin states effortlessly:
      - **Unconnected Input (Raw Import):** Hollow **diamond** socket + soft red/rose (`#E05A5A` dark / `#D13438` light) 2 px outer accent bar & 1.5 px icon frame.
      - **Unconnected Output (Final Product):** Hollow **circle** socket + emerald green (`#3FB950` dark / `#107C10` light) 2 px outer accent bar & 1.5 px icon frame.
      - **Excess Output (`excess_rate > 1e-4`):** Double-ring / half-filled **circle** socket + amber (`#E5A93C` dark / `#C87A00` light) accent & frame + floating outside `+excess` tag.
      - **Normal Wired Pin:** Solid **filled circle** dot + neutral subtle icon frame (or optional `resource_kinds.<kind>.color` tint on the socket if declared by pack).
      - **Bottlenecked Goal:** High-contrast crimson/orange (`#F97316` / `#EF4444`) double-ring around the constraint glyph + thin saturation progress bar (visually distinct from excess amber).
    - Keep a 1.5 px padded frame around every 64×64 icon slot so the status accent is always visible around 100% opaque GTNH block/fluid/cell textures.
  - **Vector Constraint Glyphs (replacing `[P]`/`[T]`/`[L]`/`[!*]`):**
    - Drawn with `ImDrawList` at `0.85 × kLayoutEm` in canvas space (crisp at all zoom levels):
      - **Target (`T`, pull):** Bullseye / crosshair circle (`#3794FF` when met; `#F97316` when bottlenecked).
      - **Limit (`L`, cap):** Horizontal top bar with upward arrow (`⊤` cap glyph; `#94A3B8` normal, `#E5A93C` when active/binding).
      - **Push (`P`, force downstream):** Double forward chevron (`»`; `#A855F7` when met; `#F97316` when bottlenecked).
  - **Floating Outside Pin Labels (drawn on a dedicated canvas overlay draw channel *outside* node bounds, zero impact on `Node::size`, auto-hidden when `zoom < 0.45`):**
    - **Geometry & Culling:** Keep pill height strictly `<= pin_row_height - 2 px` so stacked 12–16 pin GTNH nodes (Distillation Tower, Assembly Line) never overlap vertically. Expand the quadtree viewport query margin from `100 px` to `160 px` so outside labels poking into the screen from near-edge nodes never pop abruptly. Draw on an overlay channel **above links and node bodies** without advancing ImGui's layout cursor.
    - **Unconnected Input Pin:** Rate pill right-aligned `6 px` left of the input socket (e.g., `120/m` in `mathFont()`).
    - **Unconnected Output Pin:** Rate pill left-aligned `6 px` right of the output socket.
    - **Wired Output with Excess (`excess_rate > 1e-4`):** Compact amber `+40/m` pill `6 px` outside the output socket.
    - **Wired Constrained Pin:** Shows **only** its vector glyph on the pin when satisfied (keeping wired pins ultra-clean; full target/actual in tooltip); when **bottlenecked**, renders a compact outside amber pill (e.g., `42 / 60`) + thin saturation bar so bottlenecks jump out immediately!
  - **Muted Node Visual (`ADD-5`):** Dimmed card alpha (`0.45`), desaturated border, muted header badge `[MUTED]`, and inactive wires (`0.35` alpha).
  - **View Density Presets (Status Bar & Settings):**
    - **`Minimal`:** Icons + outer sockets + machine icon + machine count only (no header, no body params/metrics, no resource names).
    - **`Default`** *(recommended)*: Header + GameData `node_view` (or `placement: body` / `display: body`) + setup chips.
    - **`Detailed`:** `Default` + resource names next to pins + machine name subtitle.

#### `REV-6` — App-Owned Node State (`Node::position` & `Node::size`)
- **Where:** `src/core/graph/Node.h`, `src/core/graph/FactoryGraph.*`, `src/services/ProjectIo.*`, `src/services/UndoRedoSystem.*`, `src/common/CopyBuffer.h`, `src/editor/factory_planner/FactoryNodeEditor.*`, `external/imgui-node-editor/*`
- **Priority:** `P0` · **Effort:** `L`
- **Rationale:** Currently `imgui-node-editor` owns `m_Bounds` and `NodeSettings`, causing duplicate state, `ProjectIo` parsing `crude_json` strings, `UndoRedoSystem` coupling to `ed::GetNodePosition()`/`SetNodePosition()` (untestable headlessly!), and `FactoryNodeEditor` polling every node every frame to maintain its quadtree. App-owned geometry is also a hard prerequisite for **Subgraphs** (`ADD-9`) and **Step 7 Auto-Layout**.
- **Target Design:**
  - **GUI-free geometry in `core/graph/`:** Add a tiny POD struct `struct Vec2 { float x = 0.0f; float y = 0.0f; };` (in `src/core/graph/GraphMath.h` or `Node.h`) and store `Vec2 position{0.0f, 0.0f}; Vec2 size{0.0f, 0.0f};` directly on `Node`. `src/core/graph/` stays 100% ImGui-free.
  - **`imgui-node-editor` API change:**
    - `ed::BeginNode(NodeId id, const ImVec2& position, const ImVec2& size)` positions **and sizes** the node from app state every frame (no internal `NodeSettings` lookup, no `SetNodePosition()`).
    - `ed::EndNode(ImVec2* outMeasured = nullptr)` optionally reports the measured content size, used only as a debug cross-check (`VLOG(1)` when content overflows the computed layout) — it never feeds back into `Node::size`.
    - During active node drag, `ed::DragAction` (running inside `ed::End()`) reports per-frame live drag deltas and a final `dragFinished` batch `(NodeId, startPos, finalPos)` via a query API (`ed::QueryDraggedNodes(...)`) so `FactoryNodeEditor` updates `Node::position` live, rebuilds/updates the quadtree, and commits a single `MoveNodeCommand` (plus co-translated `Connection::waypoints` in Task 6.8) on release—eliminating `FactoryNodeEditor`'s fragile external `ImGui::IsMouseDragging()` shadow tracking (`FactoryNodeEditor.cpp:1692-1734`)!
    - Expose `ed::GetViewState(ImVec2* scroll, float* zoom)`, `ed::SetViewState(ImVec2 scroll, float zoom)`, and **`ed::ResetTransientState()`** (clears selection, hover, and active animations in one call—needed when stepping into/out of future Subgraphs in `ADD-9`!).
  - **Deterministic Node Layout (`D-UI-14`):**
    - Add a pure, headless `NodeLayout computeNodeLayout(const Node&, const GamePackage&, Density)` (no ImGui/GL types; lives next to the graph/data code so tests and Step 7 Auto-Layout/Generate can call it). It returns the card size plus every zone/pin-row rectangle in **canvas units**, built from fixed layout metrics (header height, pin row height, icon slot, body row heights, column widths) expressed in a reference em (`kLayoutEm = 16` canvas units).
    - The renderer draws **into** that layout: text is rendered at the reference size (scaled by zoom) and truncated with an ellipsis to its column width, so user font choice, DPI and platform font metrics never change node geometry.
    - It also exports `kOutsideLabelGutter` (horizontal space reserved for floating outside pin labels, `REV-5`) so Auto-Layout can keep labels from colliding with neighbors.
    - `Node::size` is a runtime cache of `computeNodeLayout().size`, refreshed whenever node content (recipe, machine, params, enabled ports) or density changes.
  - **Serialization & Format Version Bump:**
    - `FactoryGraph::serialize()` writes `pos: [x, y]` per node (later tasks add `waypoints`, machine-constraint formulas, `muted`, and other formula fields to the same v2 format).
    - **Do NOT serialize `Node::size`**: it is always recomputed from content, so it can't spuriously dirty projects and is identical on every machine.
    - Bump `ProjectIO::kFormatVersion` (`src/services/ProjectIo.h:17`) from `1` → `2` (per Roadmap Decision D4, clean break with clear version error on older files). The format stays **v2 for the rest of Step 6**: fields added by later tasks are additive, and since there are no users yet (D4) no further bumps happen before the `v0.13-alpha` release.
  - **Headless Undo/Redo & CopyBuffer:**
    - `AddNodeCommand`, `RemoveNodeCommand`, `MoveNodeCommand`, and `PasteCommand` read/write `Node::position` directly on `FactoryGraph` with zero `ed::GetNodePosition` / `ed::SetNodePosition` calls (drop `CopyBuffer::nodePositions` since `CopyBuffer::nodes` already carries `Node::position`!). All position undo/redo becomes 100% unit-testable in headless `ctest`!
  - **Indexed `FindNode()`:** Replace `FindItemInLinear` (`imgui_node_editor.cpp:2119`) with an `std::unordered_map<uintptr_t, Node*>` (or sorted vector + separate z-order array) so node lookup inside `BeginNode`/`End` is $O(1)$ instead of $O(N)$.

#### `REV-7` — Configurable Grid Snapping (Off by Default, `Alt` Toggles by Default)
- **Where:** `src/services/SettingsManager.h`, `src/editor/settings_editor/SettingsEditor.cpp`, `external/imgui-node-editor/imgui_node_editor.{h,cpp}`
- **Priority:** `P1` · **Effort:** `S`
- **Rationale:** Always-on 16 px pin-pivot snapping makes free placement feel sticky and surprises users, while holding `Alt` during a drag can conflict with `Alt+Drag` window-move in some Linux window managers unless configurable.
- **Target Design:**
  - Add `bool snapToGrid = false;`, `float gridSnapSize = 16.0f;` (clamped `4–128 px` in Settings), and `SnapModifierMode snapModifierMode = SnapModifierMode::TapToggle;` (`TapToggle` | `HoldInvert`) to `AppSettings` and `ed::Config`.
  - Quick toggle in the Status Bar (`Snap: Off` / `Snap: 16px`) synced live to all open editors.
  - **`Alt` Modifier Behavior (configurable in Settings):**
    - **`TapToggle` (default):** Pressing and releasing `Alt` cleanly (with no mouse button click/drag or chorded key pressed while `Alt` was down — so `Alt+Click` link delete, `Alt+Drag` link marquee, menu mnemonics, and Linux WM `Alt+Drag` never trigger false toggles) flips `snapToGrid` on/off immediately.
    - **`HoldInvert` (optional in Settings):** Holding `Alt` during a drag temporarily inverts `snapToGrid` (`const bool snap = config.SnapToGrid ^ ImGui::GetIO().KeyAlt;`) without changing the persistent setting.
  - Inside `DragAction::Process()`: remove the pin-pivot alignment loop (`REM-8`) and apply the effective snap state cleanly to node top-left and dragged link waypoints (`ADD-7`).

#### `REV-8` — `showFlow` & Large-Graph Rendering Performance
- **Where:** `external/imgui-node-editor/imgui_node_editor.cpp:3130-3335`, `src/editor/factory_planner/FactoryNodeEditor.cpp:703-709, 1578-1588`
- **Priority:** `P0` · **Effort:** `M`
- **Rationale:** Code audit uncovered **four concrete root causes** of `showFlow` lag on large graphs and extreme zoom-out:
  1. `FlowAnimationController::GetOrCreate()` (`imgui_node_editor.cpp:3312`) runs an $O(N)$ linear `std::find_if` over `m_Animations`, making `FactoryNodeEditor::showFlow()` **$O(N^2)$** when activating flow on all links.
  2. `FlowAnimationController::Release()` (`imgui_node_editor.cpp:3332`) is a **no-op (`IM_UNUSED`)** — `m_FreePool` is never populated, so finished animations leak and remain in `m_Animations` for the lifetime of the editor!
  3. `FlowAnimation::SamplePath()` (`imgui_node_editor.cpp:3237`) scans `m_Path` from `begin()` via `std::find_if` for every dot, making per-link rendering **$O(M^2)$** per frame.
  4. `FactoryNodeEditor::drawConnections()` (`FactoryNodeEditor.cpp:1579`) submits **every** connection without viewport culling, `showFlow()` triggers flow on off-screen links, and `FlowAnimation::Draw()` emits fixed 30 px canvas-space filled circles (`AddCircleFilled`, 12+ verts each) even at `0.1×` zoom where thousands of sub-pixel circles overlap!
- **Target Design:**
  1. Replace linear scan in `FlowAnimationController` with an `std::unordered_map<uintptr_t, FlowAnimation*>` keyed by `LinkId`, and properly stop/erase or pool finished animations in `Release()` so inactive animations consume zero CPU and zero leaked slots.
  2. Replace `SamplePath()` per-marker `find_if` with a single linear cursor walk along `m_Path` ($O(M)$ per frame).
  3. **Viewport-cull links** in `FactoryNodeEditor::drawConnections()` using cached link AABBs (endpoints + waypoints) vs. padded `viewRect` (reusing the exact same `visibleConnections` list for `showFlow()` so only on-screen links animate!).
  4. **Zoom-adaptive Flow LOD:**
     - `zoom >= 0.35`: Draw highlighted wire + animated markers, scaling effective canvas spacing to `max(FlowMarkerDistance, 24.0f / zoom)` so screen-space marker density stays bounded and never turns into overlapping soup; use 6-segment triangles/diamonds or low-segment circles (`num_segments = 6`) when `zoom < 0.75`.
     - `0.15 <= zoom < 0.35`: Draw **only** the fading `StyleColor_Flow` wire glow (zero marker circles).
     - `zoom < 0.15`: Skip flow animation draw entirely.
  5. Verify with an automated 1,000-node / 2,000-link stress test asserting structural complexity invariants (0 leaked animations after `FlowDuration`, culled link submission count == visible links) in `ctest`, plus logged update/draw benchmark timings per §7.3.

#### `REV-9` — Discoverability & Keyboard Flow Cleanup
- **Where:** `src/app/Application.cpp:566-836`, `src/editor/factory_planner/FactoryNodeEditor.cpp:1737-2143`
- **Priority:** `P1` · **Effort:** `S`
- **Rationale:** Key interactions (`Alt+Click` delete link, `Alt+Drag` link marquee, `Ctrl+Shift+Z` redo, `Ctrl+Shift+V` paste special, `F3` debug) are currently invisible in the UI, and common workflows lack direct shortcuts.
- **Target Design:**
  - **Enforce Active-Project vs. Canvas-Only shortcut scoping (`REV-1`):** `Ctrl+S`, `Ctrl+Shift+S`, `Ctrl+Z`, `Ctrl+Y`/`Ctrl+Shift+Z`, and `Ctrl+F` stay active even when focus is in dockable panels (`Inspector`, `Totals`, `Globals`, `Problems`, `Explorer`); canvas-manipulation shortcuts (`Space`, `Delete`, `Ctrl+A`, `Ctrl+C`/`X`/`V`/`D`, `F`, `Shift+F`, `Z`, `M`, `Ctrl+0`) fire only when the canvas itself is focused and `!io.WantTextInput`.
  - Add **`Space`** (reclaimed via `REM-5`) → Quick Add Recipe popup at cursor.
  - Add **`Ctrl+D`** (reclaimed via `REM-5`) → Duplicate selected nodes & internal wires with a small `(+32, +32)` offset (undoable `PasteCommand` or `DuplicateCommand`).
  - Add **`M`** → Toggle Mute/Unmute on selected node(s) (`ADD-5`).
  - Add **`Ctrl+F`** → Focus **Graph Explorer** search box (`ADD-2`).
  - Add **`Shift+F`** → Fit camera to current selection (`F` remains Fit All).
  - Add **`Ctrl+0`** → Reset zoom to `100%`.
  - Unify Redo menu label (`Ctrl+Y / Ctrl+Shift+Z`) and add `View` panel toggles + `Help > Keyboard Shortcuts` (`Ctrl+/`) modal listing all shortcuts and mouse modifiers cleanly.
  - Add **quick pin & inline machine-count editing**: left-clicking a node's machine count focuses an inline `MathInput` directly on the node body (no popover; `Enter` or left-click outside applies, `Esc` or right-click outside cancels, right-click on the machine count/input clears the constraint; mode override in Inspector); double-clicking a pin opens the Pin Constraint popover (right-click context menus remain available too).

---

## 4. ADD — New Capabilities & GameData v4 Schema Extensions

### Summary Table

| ID | Feature | Primary Modules | Priority | Effort |
|---|---|---|---|---|
| `ADD-1` | Thin Status Bar & Subgraph-Ready Breadcrumb Bar | `Application.*`, `FactoryNodeEditor.*` | **P0** | S |
| `ADD-2` | Problems / Diagnostics Panel & Graph Explorer Panel | `FactoryNodeEditor.*`, `Application.*` | **P1** | M |
| `ADD-3` | GameData v4 UI Schema Extensions (`icon_param`, `node_view`, `recipe_picker`, `totals_sections`/`panels`, optional `resource_kinds.color`) | `core/data/*`, `tools/gamedata_tool/*`, `docs/gamedata-v4.md` | **P0** | L |
| `ADD-4` | Inline Italic Math Expression Inputs (`MathInput`) | `core/expr/*`, `src/editor/`, `FactoryGraph.*`, `UndoRedoSystem.*` | **P0** | M |
| `ADD-5` | Node Machine-Count Constraints & Node Mute (`M`) | `Node.h`, `FactoryGraph.*`, `FactorySolver.*`, `UndoRedoSystem.*`, `docs/solver.md` | **P0** | M |
| `ADD-6` | Compatible-Pin Dimming During Wire Dragging | `FactoryNodeEditor.*`, `imgui_node_editor.*` | **P1** | S |
| `ADD-7` | Link Waypoints (add, drag, delete, undo, serialize) | `Connection.h`, `FactoryGraph.*`, `UndoRedoSystem.*`, `imgui_node_editor.*` | **P0** | L |
| `ADD-8` | Link Render Styles (`Bezier` / `Straight` / `Right-Angle`) & Connection Flow Labels | `imgui_node_editor.*`, `FactoryNodeEditor.*`, `SettingsManager.*` | **P0** | M |
| `ADD-9` | Subgraphs Architectural Blueprint *(Dedicated Post-Step 6 Milestone, solver-transparent)* | `FactoryGraph`, `ProjectIo`, `UndoRedoSystem`, `FactoryNodeEditor`, `common/IdUtils.h` | **P1** | L |
| `ADD-10` | Virtual Resource Source (Import) & Resource Sink (Export) Nodes (`Shift+Drag` from Pin) | `Node.h`, `FactoryGraph.*`, `FactorySolver.*`, `UndoRedoSystem.*`, `NodeLayout.*`, `FactoryNodeEditor.*`, `docs/solver.md` | **P0** | M |

---

### Detailed `ADD` Items

#### `ADD-1` — Thin Status Bar (with Subgraph-Ready Breadcrumb Slot)
- **Priority:** `P0` · **Effort:** `S`
- **Rationale:** Moves high-frequency controls (`Rate Unit`, `Precision`, `Grid`, `Snap`, `Link Style`, `Density`) and Subgraph scope navigation out of cramped sidebars and redundant top bars into a single persistent `24 px` VS Code-style footer always visible regardless of panel layout, maximizing vertical canvas space.
- **Specification:**
  - **Bottom Status Bar** (`ImGuiViewport` bottom strip, `24 px` high, non-dockable):
    - *Left cluster:* Active Game Pack (`"GTNH 2.7.2"`) · Subgraph Breadcrumb slot (`Root` in Step 6, ready for `ADD-9` Subgraphs to render clickable `Root > Petrochem > Polyethylene` segments directly in the Status Bar without adding a separate top canvas bar) · Clickable **Solver Status & Time** (`ImDrawList` vector checkmark + `"1.4 ms"` or vector warning triangle + `"3 problems"` → opens/focuses `Problems` panel; never raw Unicode dingbats) · Selection count (`"3 selected"`).
    - *Right cluster (split by a thin vertical divider `|` so **per-project** display settings are visually separated from **global app/view** preferences):*
      - *Project Display (saved in `.fpp`, undoable):* **Rate Unit** (`/s`, `/m`, `/h`, `/t`) · **Precision** (`Auto`, `.0`–`.4`)
      - `|`
      - *App & Canvas View:* **Density** (`Min` / `Std` / `Det`) · **Link Style** (`Bezier` / `Straight` / `Ortho`) · **Snap** (`Off` / `16px`) · **Grid** (`Off` / `On`) · **Zoom %** (`100%` in `mathFont()`, click to reset 100% / right-click Fit View).

#### `ADD-2` — Problems / Diagnostics Panel & Graph Explorer Panel
- **Priority:** `P1` · **Effort:** `M`
- **Rationale:** Essential for large-graph readability and troubleshooting in GTNH (100–500+ node factories).
- **Specification:**
  - **Problems Panel** (bottom dockable window, collapsed by default, badge count in Status Bar):
    - Aggregates live issues from the active graph & solver:
      - `ERROR` / `UNRESOLVED` nodes (missing recipe/machine/eval failure),
      - `BLOCKED` nodes (failed `requires` rule, e.g., `"Machine tier too low"`),
      - `WARNING` nodes (clamped params, fallback options),
      - `INVALID` wires (resource mismatch after dynamic `resource_param` change),
      - **Bottlenecked Goals & Root-Cause Attribution** (`isGoalBottlenecked()` / `isNodeGoalBottlenecked()` showing `%` saturation **plus** GLOP dual/reduced-cost root cause(s): which upstream/downstream binding `LIMIT`/`TARGET`/`PUSH` cap, no-overflow lock `E_p = 0`, or closed cycle without external supply is limiting the goal, with click-to-jump to either the victim or the limiting cause).
    - Filter pills (`All`, `Errors`, `Warnings`, `Bottlenecks`).
    - Clicking any row selects the node/link and smoothly centers/zooms the camera on it (`ed::NavigateTo`).
  - **Graph Explorer Panel** (left dockable window, focused via `Ctrl+F`):
    - Search input filtering placed nodes by recipe name, machine name, or connected resource names.
    - Scrollable clipped list showing `[Node Icon] Recipe Name` + right-aligned `machine_count` (`mathFont()`) + status dot; clicking selects & pans to the node (double-click zooms to fit).
    - Structured as a tree container so **Subgraphs** (`ADD-9`) plug directly in as collapsible parent folders (`Root` → `Petrochem` → nodes).

#### `ADD-3` — GameData v4 UI Schema Extensions (Icons, `node_view`, `recipe_picker`, `totals_sections` & `panels`)
- **Priority:** `P0` · **Effort:** `L`
- **Rationale:** Lets each game pack (GTNH, Satisfactory, Factorio, DSP, ONI, etc.) tailor its icons, node cards, recipe picker tabs/filters, and Totals/side panels declaratively — keeping `core_gamedata` headless, deterministic, and strictly validated by `gamedata_tool` with zero load-time regression on 50k+ packs.

##### 1. Dynamic Parameter/Tier-Driven Node Icons (`icon_param` + `badge_color`)
- **Schema addition:**
  - On `Profile` (inheritable, replaceable by child) and optional override on `Machine`:
    ```json
    "icon_param": "voltage_tier",
    "icon_badge": { "param": "voltage_tier", "position": "top_right" }
    ```
    - `icon_param`: optional string naming an `enum` parameter listed in `profile.params` (`V-UI-1` rejects unknown param, unlisted param, or non-`enum` type).
    - `icon_badge`: optional object `{ "param": "<enum_param_id>", "position": "top_left"|"top_right"|"bottom_left"|"bottom_right" }` (default `"bottom_right"`). Renders the selected option's icon (`options/<set>/<key>.png`) if present, or a compact colored pill using `option.badge_label` (default `option.label`) and `option.badge_color`.
  - On `OptionDef` (inside `option_sets.<set>.options[]`):
    - Optional `"badge_color": "#RRGGBB"` (validated hex color, `V-UI-2`) and optional `"badge_label": "HV"` (short text fallback to `label`).
- **Runtime resolution order (`IconSourceResolver` / `IconCache`):**
  - Add optional `std::string fallback_id;` to `IconRef` (`src/services/IconSourceResolver.h:26-31`). When a node's active profile/machine has `icon_param` resolving to option key `<opt>`, construct `IconRef{kind: Machine, id: "<machine>_<opt>", fallback_id: "<machine>", name: machine.name}`.
  - Inside `IconSourceResolver::resolve()` (`IconSourceResolver.cpp:506-574`) on the worker thread, resolve in a **single async job** (zero UI flicker, and guaranteed local base-icon fallback *before* cross-pack fallback!):
    1. Primary package exact `machines/<machine>_<opt>` (T8 order: root pak → icon pak → loose PNG).
    2. Primary package exact `machines/<machine>` (`fallback_id`, T8 order) — still rendering `icon_badge` if declared, so packs work gracefully without 500 per-tier PNGs!
    3. Cross-pack fallback (if enabled): exact `ref.id` → exact `ref.fallback_id` → `name_slug`.
- **`gamedata_tool` static enumeration (`IconToolUtils.h:18-28`):**
  - Add `bool optional = false;` to `ReferencedIcon`.
  - For every machine whose effective profile/machine specifies `icon_param`, `collectReferencedIcons()` statically enumerates `machines/<machine.id>_<opt.key>` for **all** options in that parameter's `option_set` with `optional = true` (no fragile runtime `allowed_if` evaluation inside `IconToolUtils`, since `allowed_if` may reference `recipe.*` or `global.*`).
  - Behavior across commands:
    - `pack-icons`: packs every present variant PNG into `icons.pak`.
    - `prune-icons`: treats `optional` keys as referenced — **never deletes** variant PNGs.
    - `check-icons` / `validate`: validates `V-ICON-1` (valid square PNG ≤ 128×128) on every *present* variant PNG; skips `V-W-1` missing-icon warnings for `optional` variants when base `machines/<machine.id>.png` exists.

##### 2. Optional `resource_kinds.<kind>.color`
- Optional `"color": "#RRGGBB"` on `resource_kinds.<kind>` (`V-UI-2`), used for subtle socket/wire kind tinting (e.g., blue for `fluid`, amber for `power`). Omitting it uses the neutral theme color.

##### 3. Declarative Node Body Layout (`Profile::node_view`)
- Optional `"node_view"` object on `Profile` (inherited/replaced via `extends`):
  ```json
  "node_view": {
    "header_badges": [
      { "param": "voltage_tier" },
      { "setup": true }
    ],
    "rows": [
      { "kind": "param",  "id": "voltage_tier" },
      { "kind": "metric", "id": "eut" },
      { "kind": "text",   "label": "OC", "expr": "oc", "format": "%.0fx", "visible_if": "oc > 0" }
    ]
  }
  ```
- Supported `header_badges` entries: `{ "param": "<id>" }` (renders option badge/value), `{ "setup": true }` (renders compact setup chip e.g. `[#1]`), or `{ "expr": "...", "format": "...", "visible_if": "..." }`.
- Supported `rows` entries: `param` (widget for a profile parameter), `metric` (post-solve metric readout), `setup` (setup item list), `text` (pre-solve or post-solve formatted expression with optional `visible_if`).
- **Backward compatibility:** When `node_view` is omitted, the node card automatically falls back to existing `parameter.ui.placement == "body"`, `metric.display` containing `"body"`, and `recipe.setup`.

##### 4. GameData-Driven Recipe Picker (`recipe_picker`)
- Optional top-level `"recipe_picker"` object in `game.json` (mergeable/validatable, strictly checked):
  ```json
  "recipe_picker": {
    "tabs": { "by": "machine" },
    "filters": [
      { "id": "max_tier", "label": "Max Tier", "type": "enum", "option_set": "gt_tiers",
        "allow_none": true, "match": "recipe.eut <= option.v" },
      { "id": "cleanroom", "label": "Cleanroom", "type": "tristate",
        "match": "recipe.cleanroom" }
    ],
    "row_meta": [
      { "label": "EU/t", "expr": "recipe.eut", "format": "%.0f EU/t", "visible_if": "recipe.eut > 0" },
      { "label": "Heat", "expr": "recipe.coil_heat", "format": "%.0fK", "visible_if": "recipe.coil_heat > 0" }
    ],
    "sorts": [
      { "id": "eut", "label": "EU/t", "expr": "recipe.eut" }
    ]
  }
  ```
- **Expression Context (`ExprEnv.h`):** Add `ExprContext::RecipePickerFilter` (`game.*`, `global.*`, `recipe.*`, plus `option` of type `Option<S>` inside `enum` filters).
- `tabs`: `{ "by": "machine" }` | `{ "by": "category" }` | `{ "custom": [ { "id", "label", "icon_machine"?, "match": "<recipe-bool-expr>" } ] }`.
- `filters`: `enum` (option set + `match` expr in `RecipePickerFilter`), `tristate` (Any / Yes / No over bool `recipe.*` expr), or `range` (min/max over numeric `recipe.*` expr). Filters/sorts/custom tabs are **lazily evaluated & cached** on first use (with direct `recipe.attrs` fast-path) so 200k-recipe load stays `< 2 s`.
- `row_meta`: compact badges evaluated **only on the ~15–20 visible rows inside `ImGuiListClipper`** (0 ms load overhead, ~0.02 ms/frame render cost).
- **Fallback:** When omitted, the picker defaults to `tabs: { "by": "machine" }` (when >1 machine exists), universal multi-field search (`in:`, `out:`, `m:`, `cat:`, `setup:`), and standard sorts (`Relevance`, `Name`, `Craft Time`, `Inputs`).

##### 5. Flexible Totals Sections & Standalone Custom Panels (`totals_sections` & `panels`)
- Optional top-level keys in `game.json`:
  - `"totals_sections": [ <Block>, ... ]` — customizes the sections inside the built-in **Totals & Balance** panel.
  - `"panels": [ { "id": "<slug>", "title": "<Title>", "default_open": false, "sections": [ <Block>, ... ] }, ... ]` — registers standalone dockable side panels in the `View` menu (like VS Code extension views).
- **Cross-Profile Filter Context (`ExprEnv.h`):** Add `ExprContext::PanelNodeFilter` allowing `game.*`, `global.*`, `machine.*`, `recipe.*`, `node.machines`, `node.crafts`, and **cross-profile safe `param.*`** (any declared parameter may be referenced; when evaluated against a node whose profile does not include `param.x`, `param.x` resolves safely as unset/`null`—so `is_set(param.x)` returns `false` and `param.x == 'hv'` returns `false` without runtime `ERROR`!).
- **Five Composable Declarative `<Block>` Kinds** (all automatically scoped to `Whole Project` | `Current Subgraph` | `Selection` and validated by `V-UI-*` rules):
  1. **`metrics_summary`**: `{ "kind": "metrics_summary", "title": "Power & Energy", "metrics": ["eut", "pollution"] }` (omitting `metrics` shows all `display: totals` metrics).
  2. **`group_breakdown`** *(generalizes Machine BOM, Power-by-Tier, Planet Breakdown, etc.)*:
     ```json
     {
       "kind": "group_breakdown",
       "title": "Machines",
       "group_by": ["machine.id", "param.voltage_tier"],
       "filter": "true",
       "count_rounding": "sum_ceil",
       "row": {
         "icon": "node_icon",
         "label": "machine.name",
         "badge": "param.voltage_tier",
         "show_exact": true,
         "show_rounded": true,
         "inline_metric": "eut"
       },
       "tooltip": {
         "metrics": "all",
         "show_nodes": true
       },
       "sort": "rounded_desc"
     }
     ```
     - `group_by`: array of key selectors (`machine.id`, `recipe.category`, `param.<id>`, `machine.<attr>`, `recipe.<attr>`). Missing params on non-matching profiles resolve to empty bucket key cleanly.
     - `count_rounding`: `"sum_ceil"` (`sum(ceil(max(0, node.machines - 1e-6)))`, clean default) or `"ceil_sum"` (`ceil(max(0, sum(node.machines) - 1e-6))`), defined per block by the pack (`D-UI-3`).
     - `row`: renders icon (`node_icon` automatically uses `icon_param`!), label, optional badge, muted/grayed exact count (`2.40`), bold rounded count (`3`), and optional inline metric column.
     - `tooltip`: `"metrics": "all"` (default) or explicit `["eut", "pollution", "shards", "sloops"]` — evaluates `aggregateMetricTotals()` over the exact nodes in that group so hovering `"Macerator (HV)"` immediately displays Energy used, Pollution produced, Somersloops/Shards used, etc., plus contributing recipe nodes!
  3. **`resource_balance`**: `{ "kind": "resource_balance", "title": "Fluids Balance", "resource_kinds": ["fluid"], "show_inputs": true, "show_outputs": true, "show_excess": true }`.
  4. **`globals_group`**: `{ "kind": "globals_group", "title": "Progression Filters", "globals": ["max_tier_filter", "allow_space"] }`.
  5. **`node_list`**: `{ "kind": "node_list", "title": "Cleanroom Machines", "filter": "recipe.cleanroom", "columns": ["machine_count", "eut"] }` (clickable rows focus/select the node on canvas).

- **New Validation Rules (`V-UI-1` .. `V-UI-5`):**
  - `V-UI-1`: `icon_param` / `icon_badge.param` references unknown, unlisted, or non-`enum` parameter.
  - `V-UI-2`: Invalid `#RRGGBB` hex color on `badge_color` or `resource_kinds.<kind>.color`.
  - `V-UI-3`: Invalid `node_view` reference (unknown param/metric id or bad expression type).
  - `V-UI-4`: Invalid `recipe_picker` filter/tab/sort/meta reference or non-recipe-context expression.
  - `V-UI-5`: Invalid `totals_sections` / `panels` block kind, duplicate panel `id`, unknown `group_by` key, invalid `count_rounding`, or unknown metric/global id.

#### `ADD-4` — Inline Italic Math Expression Inputs (`MathInput`)
- **Priority:** `P0` · **Effort:** `M`
- **Rationale:** Players constantly calculate belt multiples (`780*2`), GTNH fluid ingot multiples (`144*16`), stack conversions (`64*4/60`), or clock splits (`100/3`). Reusing our existing zero-dependency `src/core/expr/` engine eliminates external calculators while preserving intent across edits.
- **Specification (`D-UI-8`):**
  - **Scope:** Used for **every** calculation-related numeric input in the app:
    - Pin flow-rate constraints (also supporting SI suffixes on rate-invariant SI resources, e.g., `2 * 512 kW` or `1.5 GW / 3`),
    - Node machine-count constraints (`ADD-5`),
    - `Number` and `Int` node parameters (e.g., Satisfactory clock speed `100/3`, Factorio beacon count `4*2`),
    - `Number` and `Int` project globals.
  - **Evaluation Engine (`core/expr` helper `evalUserMathExpr`):**
    - Pure scalar arithmetic context (no entity roots required): `+`, `-`, `*`, `/`, `%`, `^`, unary `-`, parentheses, and math built-ins (`min`, `max`, `floor`, `ceil`, `round`, `sqrt`, `abs`, `clamp`).
    - Rejects non-finite (`NaN`/`Inf`), syntax errors, or negative values where bounds disallow them, returning a crisp diagnostic string.
    - Decimal separator is always `.` (`,` separates function arguments); typing `1,5` as a number yields a clear hint (`"use '.' for decimals"`).
  - **Formula as Source of Truth (`D-UI-8`):**
    - Every `MathInput`-backed field persists **only its formula text** (a plain number like `120` is simply a trivial formula). The numeric value used by the solver, evaluator and UI is a **derived runtime cache**, recomputed on load, on edit, and on undo/redo.
    - Storage fields: `Port::constraint_expr` + `Port::constraint_expr_unit`, `Node::machine_constraint_expr`, `Node::param_exprs[id]`, `FactoryGraph::global_exprs[id]`. The existing numeric fields (`Port::user_constraint`, `Node::machine_constraint`, param/global values) become caches that are never serialized on their own.
    - Undo commands store **old/new formula strings** (not numbers), so undo restores exactly what the user typed.
    - **Invalid formula on load** (e.g. hand-edited file): keep the text untouched, treat the field as unset (unconstrained / default value), and list it in `Problems` as `INVALID FORMULA` with the diagnostic so the user can fix it. Never silently drop or rewrite a formula.
    - **Step 6 formulas are static scalar math** (no references to globals, params or other fields). Because the formula is the source of truth, a later step can add references (e.g. `global.belt_speed * 2`) with dependency-ordered recomputation without changing the storage model.
  - **Visual & Editing Lifecycle:**
    1. **Plain number entered (e.g., `120`):** Stored as formula `120`; displays `120` in `mathFont()` (Regular) with no `fx` indicator.
    2. **Math expression typed (contains operators/parens/functions, e.g., `144*16`):**
       - While editing (active focus), input text switches to **`mathItalicFont()` (`JetBrainsMono-Italic.ttf`)** with a subtle accent border and a live non-intrusive preview hint right beside/under the field (`"= 2304"`, or red error text if incomplete/invalid).
       - On **`Enter`** or deactivation: evaluates the expression; if valid, commits the **formula string** (`constraint_expr`, `machine_constraint_expr`, `node.param_exprs[id]`, `graph.global_exprs[id]`) inside the undo command and `.fpp` file and refreshes the cached value. An invalid formula is not committed (the field keeps its previous formula and shows the error).
       - When unfocused, displays the evaluated numeric result (`2304`) in `mathFont()` (Regular) with a subtle `fx` tint/micro-dot indicating an underlying formula exists (hover tooltip shows `"= 144*16"`).
    3. **Re-editing a formula-backed input:** Clicking/focusing the field automatically restores the saved formula (`144*16`) in **`mathItalicFont()`** (`AutoSelectAll`) so the user can edit `*16` → `*32` directly!
  - **Wrapping `Drag`, `Slider`, and `Stepper` Parameter Widgets (`FactoryNodeEditor.cpp:2900-3122`):** ImGui's built-in `Ctrl+Click` text edit on `DragScalar`/`SliderScalar` uses `sscanf` and cannot evaluate math expressions. Wrap `drag`, `slider`, and `stepper` widgets in a shared `MathScalarWidget` helper: clicking/`Ctrl+Click`/double-clicking the numeric field swaps it into our custom `MathInput` `InputText` in `mathItalicFont()` (committing via `evalUserMathExpr()` on `Enter`/deactivate), while mouse-dragging a slider/drag scrubs numerically and, on release, replaces the formula with the scrubbed number (shortest round-trip decimal text) as one undoable command per drag gesture.
  - **Rate-Unit Safety for Pin Constraints (preventing 60× silent scaling bugs):** A pin-constraint formula is always interpreted in the rate unit it was typed in (`constraint_expr_unit`); the cached canonical value is `toCanonicalRate(eval(expr), constraint_expr_unit)`.
    - Switching the project rate unit never touches the formula; the field just displays the cached value converted to the current unit.
    - When `current_rate_unit == constraint_expr_unit`: focusing restores the exact saved formula (`144*16`).
    - When `current_rate_unit != constraint_expr_unit` (e.g., user typed `144*16` in `/min` and later switched the project to `/s`): if the user clicks to **edit** under `/s`, prefill the italic input with the explicit unit-converted expression (e.g., `(144*16)/60`, or `(144*16)*60` in reverse). Committing stores that text with the new unit, so pressing `Enter` **never** silently multiplies or divides the constraint by 60×. Pressing `Esc` keeps the original formula and unit.

#### `ADD-5` — Node Machine-Count Constraints & Node Mute (`M`)
- **Priority:** `P0` · **Effort:** `M`
- **Rationale:** "I built 4 Macerators — how much do they produce?" and "What happens if I mute this alternate line?" are top daily planning operations in Factorio, Satisfactory, and GTNH. Both are 100% LP-linear.
- **Specification (must update `docs/solver.md` and add dedicated solver tests per `AGENTS.md` Hard Rule 3):**
  - **Data Model (`src/core/graph/Node.h`):**
    - `std::string machine_constraint_expr;` (**source of truth**, `ADD-4`; empty = unconstrained)
    - `double machine_constraint = -1.0;` (derived cache of the formula; `< 0` = unconstrained; unrated `PUSH` is **not** offered on nodes—only rated `>= 0` for `AUTO`/`LIMIT`/`TARGET`/`PUSH`).
    - `ConstraintMode machine_constraint_mode = ConstraintMode::AUTO;`
    - `bool muted = false;`
  - **Exact Solver Integration (`src/core/graph/FactorySolver.cpp`, documented in `docs/solver.md`):**
    - **Muted node (`node.muted == true`) — a plain on/off switch:** the solver treats the node **exactly as if it were temporarily deleted**. Implementation reuses the existing exclusion path in `isNodeActiveInSolver()` (same as `BLOCKED`): all ports, `machine_count`, `crafts` and metrics are `0`, and incident wires stay in the project but become `WireState::INACTIVE` (never deleted). There is no extra starvation or propagation logic: neighbors simply see those wires as absent (so, as with a deleted node, a downstream input fed only by the muted node shows up as an unwired import, and an upstream output as an unconnected output). Muting never changes the node's recipe, machine, params or constraints; unmuting restores everything. Muted nodes are excluded from totals and **not** reported in `Problems`; status pill shows `MUTED`.
    - **Mute invariant test:** solving a graph with node `n` muted must produce the same results as solving a copy of the graph with `n` (and its wires) deleted.
    - **Linear Form & Rate Scaling ($\sigma_K$):** For active node $n$ with reference port $p_{\text{ref}} = \text{ref}(n)$ (`findReferencePort`), $M_n = w_n R_{p_{\text{ref}}}$ where $w_n = t'_n / a_{p_{\text{ref}}}$. Equivalent reference-port ceiling is $g^{\text{ref}}_n = g_n / w_n = g_n \cdot a_{p_{\text{ref}}} / t'_n$. **Include all positive $g^{\text{ref}}_n$ values in the geometric mean computing $\sigma_K$** (`docs/solver.md` §5) so components constrained *only* by machine count retain full GLOP numerical conditioning!
    - **Exact `AUTO` Resolution for Node Machine Constraints (`machine_constraint >= 0`):**
      1. **Raw source node** (0 active recipe inputs & 0 wired extra inputs): participates in Step 3 boundary resolution—resolves to **`LIMIT`** in a demand-driven component ($\ge 1$ effective `TARGET`), or **`PUSH`** in a supply-driven component (with the same auxiliary sink-supplier demotion to `LIMIT`).
      2. **Sink node** (0 active outputs): resolves to **`LIMIT`** if the component already has another effective `TARGET` or explicit `PUSH`, else **`TARGET`** (or `LIMIT` if $g_n == 0$).
      3. **Intermediate / export node** (has active inputs and active outputs): resolves to **`LIMIT`** if $g_n = 0$, if another effective `TARGET` exists **strictly downstream** of $n$ (or on a port of $n$ itself), or if another positive `AUTO` intermediate/export node exists strictly downstream of $n$; otherwise resolves to **`TARGET`** (so parallel non-upstream branches pull their requested machine count instead of sitting at `0`, while upstream nodes act as capacity caps without creating unwanted excess).
    - **Structural Set Participation ($\mathcal{S}^+_K$, $G_K$, $\mathcal{T}_K$, $Z_K$, Rule 3):**
      - `LIMIT`: hard cap $R_{p_{\text{ref}}} \le g^{\text{ref}}_n$ (never pulls/pushes).
      - `TARGET` ($g_n > 0$): enters `B_seeds` for $\mathcal{S}^+_K$, enters Stage 1 water-filling $G_K$ alongside port goals (saturation $M_n / g_n = R_{p_{\text{ref}}} / g^{\text{ref}}_n$), seeds $\mathcal{T}_K$ backward BFS from node $n$, and **satisfies No-Overflow Rule 3** (`docs/solver.md` §4.4) just like an active `TARGET` port on $n$ (so a capped downstream wire on a `TARGET`-constrained multi-output node sheds excess rather than stalling).
      - `PUSH` ($g_n > 0$): enters `B_seeds` for $\mathcal{S}^+_K$, enters Stage 1 $G_K$, and seeds $Z_K$ forward reachability from **all** active output ports of $n$ (forcing downstream consumption of its outputs).
      - Expose `getResolvedNodeConstraintMode(node_id)`, `getNodeGoalSaturation(node_id)`, and `isNodeGoalBottlenecked(node_id)` on `FactorySolver`.
      - Note: `machine_constraint == 0` enforces $M_n \le 0$ cleanly without muting wires.
  - **Undo & Persistence:** `SetNodeMachineConstraintCommand` and `ToggleNodeMutedCommand` (composite for multi-selection when pressing `M`); serialized on `Node` in `FactoryGraph::serialize()`.
  - **UI (upgraded to inline node-body edit in Task 6.9):** Left-clicking the machine count on a node focuses an inline `MathInput` directly on the node body (no popover menu): `Enter` or left-click outside applies (empty clears constraint); `Esc` or right-click outside cancels; right-click on the machine count/input clears the constraint directly. Explicit `Auto / Limit / Target / Push` mode override lives in the Inspector (and Node Context Menu); `M` toggles mute on selected node(s).

#### `ADD-6` — Compatible-Pin Dimming During Wire Dragging
- **Priority:** `P1` · **Effort:** `S`
- **Rationale:** In dense GTNH petrochem graphs (dozens of fluids and dusts on screen), dragging an `Oxygen` wire and visually hunting for `Oxygen` inputs among 80 pins is slow and error-prone (`D-UI-6`).
- **Specification:**
  - Expose `ed::GetActiveCreatePin()` (returns the `PinId` currently being dragged in `CreateItemAction`, or `PinId::Invalid` when idle).
  - Whenever a link drag is active from `dragPin`:
    - Determine `dragRes = dragPin->resource_key` and `dragIsInput = isInputPort(dragPin->id)`.
    - For every visible pin `p` on every visible node during `drawNodes()`:
      - **Compatible target (`isValidConnection` matches: opposite direction, same `resource_key`, different node):** Render at `100%` alpha with a crisp glowing highlight ring around its socket and icon!
      - **Source pin (`p == dragPin`):** Render at `100%` alpha.
      - **Incompatible pin (different resource or same direction):** Dim to `0.25` alpha (grayed out!).
    - Nodes with **zero** compatible pins subtly dim their border/middle body (`0.55` alpha) so compatible destination nodes stand out instantly across the canvas!

#### `ADD-7` — Link Waypoints
- **Priority:** `P0` · **Effort:** `L`
- **Rationale:** Clean manual routing around nodes (and upcoming Step 7 Auto-Layout edge routing) requires links to pass through user-controlled waypoints.
- **Specification:**
  - **Data Model (`src/core/graph/Connection.h`):** `std::vector<Vec2> waypoints;` (canvas-space points ordered `from_port` → `to_port`). Serialized in `FactoryGraph::serialize()`, preserved in `CopyBuffer` (translated by paste offset for internal pasted connections!).
  - **Undo Commands (`UndoRedoSystem.*`):**
    - `AddWaypointCommand(connId, insertIndex, pos)`
    - `MoveWaypointCommand(connId, index, oldPos, newPos)`
    - `RemoveWaypointCommand(connId, index, oldPos)`
    - `ClearWaypointsCommand(connId, oldWaypoints)`
    - When dragging a multi-selection containing **both** endpoint nodes of a connection, all waypoints on that connection translate together by the same drag delta (included in the drag `CompositeCommand`) so routed sub-circuits stay intact when moved!
  - **Interactive UX:**
    - **Insert:** Double-click anywhere along a link segment to insert a waypoint at the clicked canvas position (or right-click link → `"Add Waypoint Here"`).
    - **Select & Drag:** Hovering or selecting a link displays subtle circular waypoint handles (`r = 4.5 px`); dragging a handle moves the waypoint live (respecting grid snapping + `Alt` modifier behavior from `REV-7`) and commits `MoveWaypointCommand` on release.
    - **Delete:** Double-click a waypoint handle, press `Delete` while handle is selected, or right-click handle → `"Delete Waypoint"` (plus `"Clear All Waypoints"` in Link Context Menu).
  - **Library Integration (`imgui-node-editor`):**
    - Pass `std::span<const ImVec2> waypoints` into `ed::Link(...)`.
    - All link geometry — rendering, point hit-test `TestHit(point)`, marquee rect hit-test `TestHit(rect)`, `GetBounds()`, viewport culling, and `FlowAnimation` path sampling — operates uniformly on the multi-segment polyline/spline through `[m_Start, wp_0, ..., wp_{k-1}, m_End]`.

#### `ADD-8` — Link Render Styles & Connection Flow Labels
- **Priority:** `P0` · **Effort:** `M`
- **Rationale:** Different factory layouts read best with different routing styles (circuit-board orthogonal vs. organic Bezier), and moving flow numbers off node cards (`D-UI-4`) makes crisp wire flow pills the primary way users read rates across the factory.
- **Specification:**
  - **Three Link Render Styles** (`enum class LinkStyle { Bezier, Straight, RightAngle };`, stored in `AppSettings::linkStyle`, default `Bezier`, live-switchable in Settings & Status Bar):
    1. **`Bezier`:** Single cubic Bezier when `waypoints.empty()`; when waypoints exist, $C^1$-continuous piecewise cubic Hermite / Catmull-Rom spline passing smoothly through every waypoint while honoring pin exit/entry horizontal tangents `(1,0)` / `(-1,0)`.
    2. **`Straight`:** Crisp polyline segments connecting `Start → wp_0 → … → End` with subtle `4 px` corner bevel/rounding at waypoints and short `12 px` horizontal pin stubs so wires exit pins cleanly.
    3. **`RightAngle` (Orthogonal):** Axis-aligned H/V routed path exiting pins horizontally (`16 px` stub), routing cleanly through each waypoint with `6 px` rounded 90° corners (classic Satisfactory Modeler / EDA schematic look!).
  - **Connection Flow Labels (`D-UI-4`):**
    - **Draw Channel Layering (`imgui_node_editor.cpp:1545-1574`):** Render on a dedicated canvas draw channel (`c_LinkChannel_Labels`) **above links/flow and below hovered/active nodes** so pills pan/zoom natively in canvas coordinates without z-fighting.
    - **Placement, Fan-Out & Parallel-Wire Stagger:** Render a compact rounded pill (`height <= fontSize + 2 px`, `mathFont()`) at the link's **visual midpoint** (arc-length 50% on Bezier, or midpoint of the longest clear segment on Straight/RightAngle — nudged away from waypoint handles). When an output pin has $\ge 2$ outgoing wires (a fan-out splitter) **or** when multiple parallel wires connect the same pair of nodes, alternate/stagger pill positions along $t \in \{0.50, 0.36, 0.64, 0.28, 0.72\}$ by branch/pair index so adjacent splitter and parallel-bus labels do not pile on top of one another.
    - Styled with theme-matched dark/light translucent pill bg + crisp 1 px subtle border so the number stays 100% legible over crossing wires or grid lines.
    - **Zoom LOD & Short-Wire Threshold:** Automatically hidden when `zoom < 0.45` (matching outside pin rates) or when the wire's screen-space length is `< 24 px` (so tight `35–45 px` node gaps still show their flow rate at `1.0×` zoom, hiding only when nodes nearly touch; hovered links always show their rate tooltip).
    - Hovering a link highlights the link + its flow pill and shows full resource name + flow rate tooltip.

#### `ADD-9` — Subgraphs Architectural Blueprint *(Dedicated Post-Step 6 Milestone)*
- **Priority:** `P1` · **Effort:** `L` *(scheduled right after Step 6, before Step 7 Auto-Layout/Generate)*
- **Rationale:** Step-in Subgraphs ("a factory section inside one card") are the biggest canvas-organization feature for GTNH megabases (similar to Factorio FactoryPlanner subfloors / Satisfactory Modeler outposts, but without changing how the factory is solved). Designing Step 6 against this contract avoids rework when Subgraphs land.
- **Architectural Contract (preserved throughout Step 6):**
  1. **Definition — UI-only, solver-transparent (`D-UI-12`):** A subgraph is a named, collapsible, nestable **view container**. `FactorySolver`, `NodeEvaluator` and the LP never see subgraphs. **Invariant (tested):** solving a project gives identical results whether or not any nodes are grouped into subgraphs.
  2. **Graph Model — one flat graph + membership:**
     - Each project keeps **one flat `FactoryGraph`** holding every node, port and connection. This already gives one project-wide ID space, so no ID-allocation changes are needed, and every undo command keeps targeting the single graph.
     - Add `struct Subgraph { uint64_t id; std::string name; uint64_t parent_id; /* 0 = root */ Vec2 position; ViewState camera; };` stored in `FactoryGraph` (own ID counter), plus `uint64_t Node::subgraph_id = 0;` (0 = root canvas). Nesting is expressed by `parent_id`; cycles are rejected on load.
     - Node positions are in their own subgraph's canvas coordinates.
     - Reserve a `SUBGRAPH_ID_OFFSET` range (and a derived proxy-pin range) in `src/common/IdUtils.h` so subgraph cards get `imgui-node-editor` handles that never collide with node/pin/link handles.
  3. **Subgraph Card & Boundary (derived, never stored):**
     - In its parent canvas, a subgraph renders as a **Subgraph Card** (name, member count, summed machine counts, optional icon of its main output). Its pins are **proxy pins derived each solve/edit** from connections that cross the membership boundary, grouped per (resource, direction). They are not solver entities and hold no constraints (constraints stay on the real ports; the Inspector lists the inner boundary ports for editing).
     - Crossing wires are drawn to/from the proxy pins; their flow label shows the summed flow.
     - Inside a subgraph, external connections are shown as read-only **boundary stubs** along the canvas edge (resource icon + rate + peer node name; click to jump to the peer).
     - Connecting a new wire to a proxy pin opens a small chooser of matching inner ports (v1 may simply require stepping in).
  4. **Navigation & Editing UI:**
     - Double-click a Subgraph Card (or select it in `Graph Explorer`) to **step into** it (switching the visible scope + restoring that subgraph's saved camera). Call `ed::ResetTransientState()` (`REV-6`) on every scope change so selection, hover and animations never leak between canvases.
     - **Breadcrumb Bar** (`ADD-1`) shows the clickable hierarchy (`Root > Petrochem > Polyethylene`).
     - **`Ctrl+G` — Group Selection into Subgraph:** creates a `Subgraph` at the selection's bounding-box center and moves the selected nodes into it (positions re-based into the new canvas). No wires are created, removed or rewired, so solved flows are identical **by construction**. Right-click → **Ungroup** moves members back to the parent. Both are single undoable commands (`SetSubgraphMembershipCommand`).
     - Undo/redo of a change inside another subgraph navigates to that subgraph so the user sees what changed.
     - Copy/paste of a Subgraph Card copies its members recursively (with internal wires and waypoints); muting a Subgraph Card mutes all its members (composite command).
  5. **Scoped Totals:** Switching `Totals & Balance` (`REV-3`) to **`Current Subgraph`** aggregates metrics, Resource I/O Balance, and GameData `group_breakdown` recursively over all member nodes of the active subgraph (and selecting a Subgraph Card in the parent view aggregates its contents under **`Selection`**).

#### `ADD-10` — Virtual Resource Source (Import) & Resource Sink (Export) Nodes (`Shift+Drag` from Pin)
- **Priority:** `P0` · **Effort:** `M`
- **Rationale:** Players frequently want to tap a specific side-output from a production chain (e.g., building a `Polyethylene` factory while also exporting `50/s` of intermediate `Ethylene`) or model an external resource supply arriving from another outpost/train without writing manual math constraints on the producer or authoring dummy GameData recipes. A quick `Shift+Drag` from any resource pin creates a lightweight, solver-native terminal node wired directly to that pin.
- **Specification (must update `docs/solver.md` and add dedicated solver tests per `AGENTS.md` Hard Rule 3):**
  - **Data Model (`src/core/graph/Node.h`, `FactoryGraph.*`, `.fpp` v2):**
    - Add `enum class NodeKind { Recipe, ResourceSource, ResourceSink };`, `NodeKind kind = NodeKind::Recipe;`, and `std::string virtual_resource_key;` on `Node`.
    - Virtual terminals have no recipe, no machine, no profile parameters, `machine_count = 0.0`, and zero post-solve pack metrics:
      - **`ResourceSource` (Import):** 0 input ports, 1 active output port (`out:0`, `resource_key = virtual_resource_key`, `amount_per_craft = 1.0`).
      - **`ResourceSink` (Export):** 1 active input port (`in:0`, `resource_key = virtual_resource_key`, `amount_per_craft = 1.0`), 0 output ports.
    - **`.fpp` v2 Persistence (non-breaking):** Normal `Recipe` nodes omit `"kind"` (zero change to existing `.fpp` v2 files). Virtual terminals persist `"kind": "resource_source"` or `"kind": "resource_sink"` and `"resource": "<resource_id>"`, reusing existing `pos`, `ports`, formula-only `port_constraints` (`D-UI-8`), `port_constraint_modes`, and `muted` (`ADD-5`). Unknown resource IDs on load set `is_unresolved = true` (surfaced in `Problems`) and preserve verbatim on save.
    - **Undo/Redo & Clipboard:** Creating a terminal via `Shift+Drag` executes as **one atomic undoable command** (creating the terminal node + connecting the wire together so one `Ctrl+Z` removes both); `RemoveNodeCommand`, `MoveNodeCommand`, `ToggleNodeMutedCommand`, `SetPortConstraintCommand`, and `CopyBuffer`/`PasteCommand` preserve `kind` and `virtual_resource_key`.
  - **Exact Solver Semantics (`src/core/graph/FactorySolver.cpp`, documented in `docs/solver.md`):**
    - Non-muted, non-unresolved virtual terminals are active in the solver with `craft_time = 1.0`, `amount_per_craft = 1.0`, and **zero machine objective weight ($w_n = 0$)** in Stage 2b/3a so adding a virtual terminal never biases real-machine tie-breaking (and an explicitly placed `ResourceSource` import is naturally utilized up to its cap before spinning up extra real extraction machines).
    - **`ResourceSource` (`out:0`):** Classified as a Raw Source ($\mathcal{B}^{\text{raw}}_K$) by Rule R1 — unconstrained acts as unlimited import; positive `AUTO` resolves in Step 3 to **`LIMIT`** in demand-driven components (caps available import) or **`PUSH`** in supply-driven components (with standard auxiliary sink-supplier demotion). Explicit `LIMIT`/`TARGET`/`PUSH` overrides work identically.
    - **`ResourceSink` (`in:0`):**
      - Positively constrained (`user_constraint > 0`, `AUTO`): resolves to **`TARGET`** in **Step 1** (mirroring an export output port $\mathcal{X}_K$), entering $G^{\text{pre}}_K$ and $G_K$ so it pulls its desired quantity **simultaneously alongside other `TARGET`s** in the same component (e.g., pulling `50` `Ethylene` while `Polyethylene` pulls its own target) and placing upstream producers in $\mathcal{T}_K$.
      - Zero-constrained (`user_constraint == 0`, `AUTO`): resolves to **`LIMIT`** (blocks flow cleanly without putting the component in demand mode).
      - Unconstrained (`user_constraint < 0`, `AUTO`): passive sink — pulls `0` in demand-driven components (minimized by real upstream machine weights) and absorbs upstream `PUSH` / coproduct surplus cleanly in Stage 2a.
      - Explicit `LIMIT` override caps absorption (e.g., capped byproduct disposal); explicit `TARGET` pulls.
    - **Mute (`M`):** Muting a `ResourceSource` or `ResourceSink` excludes it identically to deletion (`WireState::INACTIVE`, zero flow), enabling one-key toggling of extra exports or external imports.
  - **Interactive UX (`Shift+Drag` from Pin & Compact Terminal Card):**
    - **Wire-drag creation (`FactoryNodeEditor::handleUserInteractions`, `ed::QueryNewNode`):** Holding `Shift` while dragging from any pin onto empty canvas switches the cursor hint to `"+ Create <Resource> Export"` (from an output pin) or `"+ Create <Resource> Import"` (from an input pin) — zero conflict with `Shift+Drag` marquee since `REM-4` pruned group marquee in Task 6.1 and `CreateItemAction` owns the active drag. Dropping on empty canvas spawns the wired terminal aligned horizontally to the pin and **immediately opens & focuses its inline `MathInput` rate popover** so the user can type `50` (or `144*16`) + `Enter` in one fluid gesture (or press `Esc` to leave unconstrained). Also accessible via Pin Context Menu (`"Create Connected Import / Export"`) for discoverability.
    - **Compact Terminal Card (`computeNodeLayout()` & `drawNodes()`):** Deterministic compact card showing `[Direction Glyph] [Resource Icon] [Resource Name]`, a single opaque-safe outer socket (`out:0` right for Source, `in:0` left for Sink), vector `T`/`L`/`P` constraint glyph, outside rate/target pill, and dimmed `[MUTED]` styling when muted. Clicking/double-clicking the terminal card opens its inline `MathInput` rate popover directly.
  - **Workbench Integration (`Totals & Balance`, `Inspector`, `Graph Explorer`, `Problems`):**
    - `computeScopedTotals()` (`REV-3`): `ResourceSource` output flow counts as **Net Inputs (Imports)** and `ResourceSink` input flow counts as **Net Outputs (Exports)** in Resource I/O Balance (so wiring a producer to a `ResourceSink` keeps that flow visible as an intentional Export rather than hiding it or counting it as excess); virtual terminals are excluded from `group_breakdown` Machine BOM and pack metrics.
    - `Inspector` shows Resource icon/name, terminal direction, inline `MathInput` rate constraint + `Auto`/`Limit`/`Target`/`Push` selector, saturation/bottleneck status, and `Muted (M)` checkbox. `Graph Explorer` indexes virtual terminals by resource name (`Import` / `Export`).

---

## 5. Discoverability, Keyboard Flow & Large-Graph Readability

### 5.1 Unified Keyboard & Mouse Reference (surfaced in `Help > Keyboard Shortcuts`, `Ctrl+/`)

| Shortcut / Interaction | Scope | Action | Status |
|---|---|---|---|
| `Space` | Canvas focused (`!WantTextInput`) | Open Recipe Picker at cursor | **New (`REV-9`, freed by `REM-5`)** |
| `Ctrl+D` | Canvas focused (`!WantTextInput`) | Duplicate selection (+offset) | **New (`REV-9`, freed by `REM-5`)** |
| `M` | Canvas focused (`!WantTextInput`) | Mute / Unmute selected node(s) | **New (`ADD-5`)** |
| `Ctrl+F` | Active project (canvas or panels) | Focus Graph Explorer search box | **New (`ADD-2`, `REV-1`)** |
| `F` / `Shift+F` | Canvas focused (`!WantTextInput`) | Fit All / Fit Selection | `F` existing, `Shift+F` **New** |
| `Ctrl+0` | Canvas focused | Reset zoom to 100% | **New (`REV-9`)** |
| `Z` | Canvas focused (`!WantTextInput`) | Show Flow animation (viewport-culled + LOD) | **Revised (`REV-8`)** |
| `Delete` | Canvas focused (`!WantTextInput`) | Delete selected nodes, links, or waypoint | **Revised (`ADD-7`)** |
| `Ctrl+Z` / `Ctrl+Y` (`Ctrl+Shift+Z`) | Active project (canvas or panels, `!WantTextInput`) | Undo / Redo | **Revised (`REV-1`, works inside dockable panels!)** |
| `Ctrl+X` / `Ctrl+C` / `Ctrl+V` / `Ctrl+Shift+V` | Canvas focused (`!WantTextInput`) | Cut / Copy / Paste / Paste Special | Existing (scoped to canvas) |
| `Ctrl+A` | Canvas focused (`!WantTextInput`) | Select All nodes | Existing |
| `Ctrl+N` / `Ctrl+O` / `Ctrl+S` / `Ctrl+Shift+S` / `Ctrl+W` / `Ctrl+Shift+T` / `Ctrl+Q` | Global / Active project | File & tab lifecycle (`Ctrl+S`/`W` work from panels too) | **Revised (`REV-1`)** |
| `F3` / `Ctrl+/` | Global (`!WantTextInput` for `F3`; `Ctrl+/` anywhere) | Toggle Debug Window / Keyboard Shortcuts overlay | `F3` existing, `Ctrl+/` **New** |
| `Alt` (tap; or hold during drag if configured) | Canvas | **Toggle** grid snapping on/off (`TapToggle`, default) or temporarily **invert** while held (`HoldInvert` in Settings) | **Revised (`REV-7`)** |
| `Alt + Click` on link | Canvas | Delete clicked link immediately | Existing (now documented in `Ctrl+/`) |
| `Alt + Drag` marquee | Canvas background | Select links inside marquee | Existing (now documented in `Ctrl+/`) |
| `Double-Click` on link / waypoint | Canvas | Insert waypoint on link / Delete clicked waypoint | **New (`ADD-7`)** |
| `Shift + Drag` from pin to empty canvas | Canvas | Create connected Resource Source (from input) or Resource Sink (from output) & focus rate `MathInput` | **New (`ADD-10`)** |
| `Double-Click` on pin / machine count | Canvas | Open quick inline Pin / Machine-Count Constraint popover | **New (`REV-9`, `ADD-5`)** |
| `Up`/`Down`/`Enter`/`Tab`/`Esc` | Recipe Picker popup | Navigate rows / Place recipe / Cycle filters / Close | **New (`REV-4`)** |
| `Enter` | Any `MathInput` field | Evaluate math expression (`144*16`) and commit | **New (`ADD-4`)** |

### 5.2 Large-Graph Readability & Zoom LOD Matrix

| Canvas Zoom (`ViewScale`) | Background Grid | Node Cards | Connection & Outside Flow Labels | `showFlow` Animation | Viewport Culling |
|---|---|---|---|---|---|
| **`>= 0.75`** | Full grid (if `showGrid` on) | Full active Density (`Minimal` / `Default` / `Detailed`) | Shown (skipped only if wire < 24 px on screen) | Wire glow + markers (12-seg circles, spacing `max(30, 24/zoom)`) | Nodes (quadtree +160 px) + Links (AABB) |
| **`0.45 – 0.75`** | Faded grid (`zoom²` alpha) | Full active Density | Shown (skipped only if wire < 24 px on screen) | Wire glow + low-poly markers (6-seg, screen-bounded spacing) | Nodes (+160 px) + Links |
| **`0.35 – 0.45`** | Faded grid | Full active Density | **Hidden** (shown on hover only) | Wire glow + low-poly markers (screen-bounded spacing) | Nodes + Links |
| **`0.15 – 0.35`** | Skipped (alpha negligible) | Auto-simplified card (body widgets non-interactive/compact) | **Hidden** (hover only) | **Wire glow only** (zero marker circles) | Nodes + Links |
| **`< 0.15`** | Skipped | Simplified silhouette (icon + count + border) | **Hidden** | **Skipped completely** | Nodes + Links |

---

## 6. Proposed Sequential Split of Step 6 (and Follow-On Subgraphs Step)

Following Roadmap Decision **D1** (strictly sequential, one merged branch at a time, with **`dev` 100% usable after every merge**) and **D-UI-13** (own the fork: prune dead subsystems before extending), Step 6 is split into **10 tightly scoped sequential tasks (`6.1`–`6.10`)** ordered so that:
- **Dead-code pruning (`6.1`)** lands **first**, shrinking `imgui-node-editor` and removing `ShortcutAction` before later tasks rely on `Space` (`6.4`) and `Ctrl+D` (`6.6`),
- **App-owned node state & `.fpp` v2 (`6.2`)** lands **second** (deleting `crude_json` in the same step), so formula/mute serialization (`6.5`), Explorer/Problems camera navigation (`6.6`), and waypoint co-translation (`6.8`) build once on the final model with only a single `.fpp` version bump (`1 → 2`),
- **Connection Flow Labels (`6.8`)** land **immediately before** **Node Card Redesign (`6.9`)** strips internal pin rates — guaranteeing **zero intermediate merges where flow numbers disappear from connected pins**!

```mermaid
flowchart TD
    S61["6.1 Prune Dead Node-Editor Code & Move stb_image"] --> S62["6.2 App-Owned Node State, Layout Skeleton & .fpp v2"]
    S62 --> S63["6.3 GameData v4 UI Core Ext (icons, node_view, recipe_picker)"]
    S63 --> S64["6.4 GTNH Flexible Recipe Picker (rail, filters, Space, ChangeRecipe)"]
    S64 --> S65["6.5 Formula-Source-of-Truth Math Inputs, Machine Constraints & Mute"]
    S65 --> S66["6.6 Workbench Shell, Theme, HiDPI, Inspector, Problems & Explorer"]
    S66 --> S67["6.7 Scoped Totals, I/O Balance & GameData Custom Panels"]
    S67 --> S68["6.8 Link Waypoints, Styles & Connection Flow Labels"]
    S68 --> S69["6.9 Node Cards, Deterministic Layout, Opaque Pins, Drag Dimming & Resource Source/Sink"]
    S69 --> S610["6.10 Configurable Snapping (Alt Toggle), Link Culling & showFlow LOD"]
    S610 --> SUB["Next Step: Solver-Transparent Subgraphs (spec + flat-graph UI)"]
    SUB --> S7["Step 7: Auto-Layout & Generate"]
```

### Task Overview Table

| Task | Branch | Recommended Model | Covered IDs | Depends On | Primary Acceptance Criteria |
|---|---|---|---|---|---|
| **6.1** | `refactor/ne-prune` | **Hydrogen (High)** | `REM-4`, `REM-5`, `REM-7`, `REM-8` *(grid)* | — | Groups/`SizeAction`/`HintBuilder`, `ShortcutAction`, `examples/`, `docs/`, nested deps removed; `stb_image.h` moved to `external/stb/`; grid loop skipped when off; `Space`/`Ctrl+D` unswallowed |
| **6.2** | `refactor/ne-prune` | **Opus** or **Neon (High)** | `REV-6`, `REM-6`, `D-UI-14` *(core)* | 6.1 | `Node::position` & `Node::size` + headless `computeNodeLayout()`, `imgui-node-editor` keeps zero node state, `.fpp` v2 (camera JSON), `crude_json` & `NodeSettings` deleted, headless undo/paste tests, $O(1)$ `FindNode()`, `ed::ResetTransientState()` |
| **6.3** | `feat/recipe-picker-and-math` | **Orchestrator (Neon)** | `ADD-3` *(§1–§4)* | — (after 6.2) | Provisional `icon_param`/`icon_badge`/`badge_color`, `IconRef::fallback_id`, `gamedata_tool` `optional = true` variants, `resource_kinds.color`, `node_view`, `recipe_picker`, `ExprContext::RecipePickerFilter`, `V-UI-1..4` |
| **6.4** | `feat/recipe-picker-and-math` | **Orchestrator (Neon)** | `REV-4` | 6.1, 6.3 | Multi-token + field search (`< 5 ms` target on 50k), vertical machine rail, lazy-cached filters/sorts, visible-row `row_meta`, Per-Craft rich rows, keyboard flow, `Space` trigger, `ChangeRecipeCommand` wired |
| **6.5** | `feat/recipe-picker-and-math` | **Orchestrator (Neon)** | `ADD-4`, `ADD-5`, `D-UI-2`, `D-UI-8`, `D-UI-9` | 6.2 | `JetBrainsMono` Regular/Italic + `FontRegistry`, `evalUserMathExpr`, **formula as single source of truth** in `.fpp` v2 & Undo, `MathInput`/`MathScalarWidget` (rate-unit safety, 1-command drag scrub), LP Machine Constraints + plain on/off Node Mute (`M`, mute==delete test) + `docs/solver.md` |
| **6.6** | `feat/workbench-ui` | **Orchestrator (Neon)** | `REM-1`, `REM-2`, `REV-1`, `REV-2`, `REV-9`, `ADD-1`, `ADD-2` | 6.2, 6.4, 6.5 | `ThemePalette` Dark+/Light+, HiDPI content scale, dockable panels (Inspector single + bulk edit, Globals, Problems, Explorer, Totals shell), generation-cached panel state, Active-Project vs. Canvas-Only shortcuts, Status Bar (project `|` view split, vector glyphs), Breadcrumb slot, `Ctrl+/` shortcuts modal |
| **6.7** | `feat/workbench-ui` | **Orchestrator (Neon)** | `ADD-3` *(§5)*, `REV-3` | 6.3, 6.6 | Provisional `totals_sections`/`panels` (`###pack_panel:<game>:<id>`) + `ExprContext::PanelNodeFilter` + `V-UI-5`, generation-cached Scoped Totals (`Project`/`Subgraph` slot/`Selection`), Resource I/O Balance, `group_breakdown` (`count_rounding`, cached hover summaries) |
| **6.8** | `feat/canvas-visuals-and-perf` | **Orchestrator (Neon)** | `ADD-7`, `ADD-8` | 6.2, 6.6 | `Connection::waypoints` in `.fpp` v2 (insert/drag/delete/undo/co-translate), `Bezier`/`Straight`/`Right-Angle` pure geometry & hit-testing, Connection Flow Labels on `c_LinkChannel_Labels` (`< 0.45` zoom LOD, `< 24 px` cutoff, fan-out + parallel-wire stagger) |
| **6.9** | `feat/canvas-visuals-and-perf` | **Orchestrator (Neon)** | `REM-3`, `REV-5`, `ADD-6`, `ADD-10`, `D-UI-14` *(final)* | 6.3, 6.7, 6.8 | Strip internal pin rates (wires already labeled in 6.8!), lock card geometry to `computeNodeLayout()` + `kOutsideLabelGutter`, floating outside rates (`+160 px` quadtree pad), `node_view` + Density, `icon_param` + badges, colorblind & opaque-safe sockets/accents, vector `T`/`L`/`P` glyphs, Compatible-Pin Dimming, `Shift+Drag` virtual Resource Source/Sink terminals (+ solver/totals/docs) |
| **6.10** | `feat/canvas-visuals-and-perf` | **Orchestrator (Neon)** | `REV-7`, `REV-8`, `REM-8` *(snap)* | 6.8, 6.9 | Configurable snapping (OFF default; `Alt` tap-toggle default, optional hold-invert in Settings), 4-part `showFlow` fix + link AABB culling + flow LOD, deterministic structural perf tests + 1k-node/2k-link benchmark |
| **Next** | `design/subgraphs` → `feat/subgraphs` | **Neon (XHigh)** design → **Orchestrator (Neon)** impl | `ADD-9` | 6.10 | Dedicated `docs/design/subgraphs.md`, solver-transparent `Subgraph` membership on flat `FactoryGraph` (`SUBGRAPH_ID_OFFSET`), derived proxy pins & boundary stubs, `ResetTransientState()` step-in + Breadcrumbs, `Ctrl+G` Group/Ungroup + solver-invariance test, Explorer tree, `Current Subgraph` Totals |

---

### Detailed Task Cards

#### Task 6.1 — `imgui-node-editor` Dead-Code Pruning & `stb_image` Relocation (`refactor/ne-prune`)
- **Model:** Hydrogen (High) · **Covers:** `REM-4`, `REM-5`, `REM-7`, `REM-8` *(grid skip)*
- **Scope:**
  - Remove Groups, `SizeAction`, `HintBuilder`, `Shift+Drag` group marquee, and `ShortcutAction` / `BeginShortcut` (`REM-4`, `REM-5`) from `external/imgui-node-editor/` (freeing `Space` and `Ctrl+D` before later tasks bind them). *(Leave `NodeSettings` and `crude_json` intact for one step — Task 6.2 removes them alongside `.fpp` v2.)*
  - Skip the background grid draw loop in `imgui_node_editor.cpp` completely when `showGrid == false` (`REM-8`).
  - Relocate `stb_image.h` (with license header intact) to `external/stb/stb_image.h`, update `src/common/TextureUtils.cpp:6`, delete `external/imgui-node-editor/{examples,docs,.github,misc,external}`, and clean `CMakeLists.txt` as needed; report net line-count reduction (`git diff --stat`).
- **Tests:** Full clean build (zero new warnings) and 100% `ctest` pass; verify `Space` and `Ctrl+D` are no longer captured inside `ed::End()`.

#### Task 6.2 — App-Owned Node State, Deterministic Layout Skeleton, `.fpp` v2 & `crude_json` Removal (`refactor/ne-prune`)
- **Model:** Opus or Neon (High) · **Covers:** `REV-6`, `REM-6`, `D-UI-14` *(core)*
- **Scope:**
  - Add GUI-free `Vec2 position, size` to `src/core/graph/Node.h` and introduce the headless `NodeLayout computeNodeLayout(const Node&, const GamePackage&, Density)` helper (`D-UI-14`, including `kOutsideLabelGutter`; finalized for the 3-column card in Task 6.9). Serialize `pos: [x, y]` in `FactoryGraph::serialize()` (**never** serialize `Node::size`).
  - Modify `external/imgui-node-editor` so `BeginNode` reads app position, `DragAction` reports live drag deltas + `dragFinished` batch via `QueryDraggedNodes` without storing `NodeSettings`, and `GetViewState`/`SetViewState`/`ResetTransientState()` expose camera & transient state cleanly. *(While legacy variable-width pin rates still exist inside nodes until Task 6.9, allow legacy content width to expand `Node::size` at runtime; Task 6.9 locks `BeginNode(id, pos, layout.size)` strictly to `computeNodeLayout()`.)* Replace linear `FindNode()` with $O(1)$ lookup.
  - Update `ProjectIo` to save/load camera JSON directly via `nlohmann::json`, bump `ProjectIO::kFormatVersion` from `1` → `2` (the only format bump in Step 6), and **delete `NodeSettings`, `Config` persistence callbacks, and `crude_json.{h,cpp}` + `.natvis`** (`REM-6`).
  - Remove `ed::GetNodePosition`/`SetNodePosition` from `UndoRedoSystem.cpp` and `CopyBuffer.h` so `MoveNodeCommand`, `AddNodeCommand`, `RemoveNodeCommand`, and `PasteCommand` operate purely on `Node::position`. Update quadtree rebuilds to read `Node::position`/`size` directly.
- **Tests:** Headless tests in `tests/test_undo_redo_system.cpp` and `tests/test_golden.cpp` verifying `MoveNodeCommand`, `AddNodeCommand`, `PasteCommand`, `computeNodeLayout()`, and `.fpp` v2 position round-trip without any GLFW/ImGui context; verify v1 `.fpp` files fail with a clear version error; verify `ResetTransientState()`.
- **Manual checks:** Drag single & multi-selected nodes, undo/redo moves, copy/paste across tabs, save/reopen verifying exact node positions & camera framing without spurious dirty flags.

#### Task 6.3 — GameData v4 UI Core Extensions (`feat/recipe-picker-and-math`)
- **Model:** Orchestrator (Neon) · **Covers:** `ADD-3` *(§1–§4, provisional schema)*
- **Scope:**
  - Extend `src/core/data/GameDataV4.h`, `GameDataLoader.cpp`, `NodeEvaluator.cpp`, and `src/core/expr/ExprEnv.h` with `icon_param`, `icon_badge`, `OptionDef::badge_color`/`badge_label`, `ResourceKindDef::color`, `Profile::node_view`, `GamePackage::recipe_picker`, and `ExprContext::RecipePickerFilter` (ensuring clean built-in defaults whenever a pack omits any UI block).
  - Add validation rules `V-UI-1` .. `V-UI-4`.
  - Add `IconRef::fallback_id` to `src/services/IconSourceResolver.{h,cpp}` (worker-thread local base-icon fallback *before* cross-pack fallback) and update `src/tools/gamedata_tool/IconToolUtils.*` + `check-icons`/`prune-icons`/`pack-icons`/`validate` to statically enumerate all `option_set` options as `optional = true` variants.
  - Document new keys in `docs/gamedata-v4.md` (embedded via `gamedata_tool guide`).
- **Tests:** Headless unit tests in `tests/test_gamedata_v4.cpp`, `tests/test_gamedata_tool.cpp`, `tests/test_gamedata_icons.cpp`, and `tests/test_lazy_icons.cpp` covering every new field, `V-UI-1..4`, `IconRef::fallback_id` precedence (primary variant → primary base → cross-pack), and `gamedata_tool` variant preservation; verify 50k load time stays unaffected.

#### Task 6.4 — GTNH-Grade Flexible Recipe Picker (`feat/recipe-picker-and-math`)
- **Model:** Orchestrator (Neon) · **Covers:** `REV-4`
- **Scope:**
  - Upgrade `src/core/data/RecipeSearchIndex.{h,cpp}`: multi-token AND search, explicit field prefixes (`in:`, `out:`, `m:`, `cat:`, `setup:`), precomputed machine/category posting lists, lazy-cached `recipe_picker` filters/sorts/custom tabs (with `recipe.attrs` fast-path), and visible-row-only `row_meta` evaluation inside `ImGuiListClipper`.
  - Replace the 3-column popup in `FactoryNodeEditor.cpp` with the GameData-driven Canvas Popup: left vertical scrollable Machine/Category rail (icons + names + live match counts, auto-hiding 0-match entries while searching), filter & sort bar, strictly Per-Craft rich clipped rows, full keyboard navigation (`Up`/`Down`/`Enter`/`Tab`/`Esc`), and `Space` trigger.
  - Wire existing `ChangeRecipeCommand` (`UndoRedoSystem.h:298`) so invoking "Change Recipe..." opens the picker in replace mode.
- **Tests:** Headless tests verifying multi-token & field-prefixed search, machine tab counts, lazy-cached filters/sorts, `ChangeRecipeCommand` integration, 0 `row_meta` evaluations at index-build time, and non-flaky benchmark logging on the synthetic 50k package (§7.3).
- **Manual checks:** Verify 150-machine rail scrolling, 0-match hiding, keyboard-only placement, `Space` popup, pin-drag auto-filter, and in-place recipe swap preserving matching wires.

#### Task 6.5 — Inline Math Expressions (Formula Source of Truth), Machine Constraints & Node Mute (`feat/recipe-picker-and-math`)
- **Model:** Orchestrator (Neon) · **Covers:** `ADD-4`, `ADD-5`, `D-UI-2`, `D-UI-8`, `D-UI-9`
- **Scope:**
  - Bundle `JetBrainsMono-Regular.ttf` + `JetBrainsMono-Italic.ttf` (with OFL license) under `data/assets/fonts/mono/` and add `FontRegistry` helpers (`uiFont`, `mathFont`, `mathItalicFont`).
  - Add `evalUserMathExpr()` in `src/core/expr/` (including decimal-comma hint) + reusable `MathInput` and `MathScalarWidget` (wrapping `input`, `drag`, `slider`, `stepper`; mouse-scrub commits one undoable formula replacement on release; `constraint_expr_unit` safe conversion preventing 60× rate-unit bugs).
  - Persist **only formula strings** (`Port::constraint_expr` + `constraint_expr_unit`, `Node::machine_constraint_expr` + `machine_constraint_mode`, `Node::param_exprs`, `FactoryGraph::global_exprs`) and `Node::muted` in `.fpp` v2 and Undo commands (`D-UI-8`); treat numeric fields as derived runtime caches; preserve invalid formulas loaded from disk and surface them in `Problems`.
  - Implement LP-linear machine-count constraints in `FactorySolver` following the full `ADD-5` spec ($\sigma_K$ inclusion of $g^{\text{ref}}_n$, exact `AUTO` resolution, Rule 3 no-overflow parity, multi-output `PUSH` seeding, no unrated node `PUSH`) + plain on/off muted-node exclusion (`M`), updating `docs/solver.md` per Hard Rule 3.
  - Add `SetNodeMachineConstraintCommand` and `ToggleNodeMutedCommand`, shortcut `M`, and wire `MathInput`/`MathScalarWidget` across pin constraints, machine constraints, numeric/int params, and project globals.
- **Tests:** Headless tests for `evalUserMathExpr` (precedence, functions, SI units, decimal-comma hint, invalid-on-load preservation), formula-only `.fpp` v2 round-trip & undo/redo symmetry, `constraint_expr_unit` conversion, `FactorySolver` machine-count `AUTO`/`LIMIT`/`TARGET`/`PUSH` + $\sigma_K$ conditioning + Rule 3 excess shedding, and the **mute invariant test** (muting node `n` produces the exact same solved state as deleting `n`).
- **Manual checks:** Type `144*16` in pin constraint / machine count / `Drag` clock speed → observe italic font + live preview → press `Enter` → switch `/min` → `/s` and re-edit to verify explicit `/60` safety; press `M` on selected nodes to verify on/off toggling without losing wires.

#### Task 6.6 — Clean VS Code Workbench Shell, Theme, HiDPI, Inspector, Problems & Explorer (`feat/workbench-ui`)
- **Model:** Orchestrator (Neon) · **Covers:** `REM-1`, `REM-2`, `REV-1`, `REV-2`, `REV-9`, `ADD-1`, `ADD-2`
- **Scope:**
  - Centralize VS Code Dark+/Light+ tokens in `ThemePalette` (`Theme.h`), wire HiDPI monitor content scaling (`glfwGetWindowContentScale` + callback, §7.2), switch default UI font to `NotoSans-Regular.ttf`, render numbers in `mathFont()`, and draw all UI/status symbols as `ImDrawList` vector glyphs (zero Unicode dingbats).
  - Delete hardcoded `##EditorSidePanel`; promote to separate dockable ImGui panels following `m_activeEditor` (calling `commitPendingEdits()` on active-tab switch and caching derived panel rows on `(solveGen, selectionGen)` per §7.1): **Inspector** (single-node: machine combo + star preferred toggle, Change Recipe button, machine constraint + mute, params, metrics; multi-node: bulk-edit shared machine/params), **Project Globals**, **Problems** (bottom dockable, including `INVALID FORMULA` entries, click-to-focus using `Node::position` from 6.2), **Graph Explorer** (`Ctrl+F` search & jump), and a dockable **Totals & Balance** shell (upgraded in 6.7).
  - Split `Application::handleShortcuts()` into **Active-Project** vs. **Canvas-Only** scopes so `Ctrl+Z`/`Y`/`S`/`F`/`Ctrl+/` keep working inside dockable panels.
  - Add thin **Status Bar** (with subgraph-ready breadcrumb slot, project `|` view divider, and undoable `Precision`), `View` menu panel toggles, deterministic `Reset Window Layout`, `Ctrl+D` duplicate, `Shift+F` Fit Selection, `Ctrl+0` Reset Zoom, and `Help > Keyboard Shortcuts` (`Ctrl+/`) modal.
- **Tests:** Headless tests for bulk-edit `CompositeCommand` undo/redo and pure `collectProblems()` helper; update `tests/test_application.cpp` for dockable shell lifecycle and active-project shortcut dispatch while panels are focused.
- **Manual checks:** Dock/undock panels, reset layout, test Dark & Light themes + HiDPI scale, edit a parameter in Inspector and immediately hit `Ctrl+Z` / `Ctrl+S`, verify multi-selection bulk parameter edit, press `Ctrl+/` for shortcuts, click Problems/Explorer rows to verify camera jump.

#### Task 6.7 — Scoped Totals, Resource I/O Balance & GameData Custom Panels (`feat/workbench-ui`)
- **Model:** Orchestrator (Neon) · **Covers:** `ADD-3` *(§5, provisional schema)*, `REV-3`
- **Scope:**
  - Extend `GameDataV4.h`, `GameDataLoader.cpp`, and `ExprEnv.h` with `totals_sections`, `panels[]`, `ExprContext::PanelNodeFilter` (cross-profile safe `param.*` returning unset/`null` when absent from a node's profile), and `V-UI-5`. Update `docs/gamedata-v4.md`.
  - Implement the headless, generation-cached (§7.1) scoped aggregation engine (`Project` | `Current Subgraph` *(slot)* | `Selection`):
    - **Metrics Summary** (`metrics_summary`),
    - **Resource I/O Balance** (`resource_balance`: Net Inputs, Net Outputs, Excess Byproducts),
    - **Flexible `group_breakdown`** (`group_by` multi-key bucketing, GameData-defined `count_rounding`: `sum_ceil` vs `ceil_sum`, grayed exact + rounded counts, cached rich hover tooltip aggregating all group metrics via `aggregateMetricTotals()` + parameter/node breakdown, click row to select group nodes),
    - **`globals_group`** and clickable **`node_list`**.
  - Render GameData `totals_sections` inside **Totals & Balance** (with built-in defaults when omitted) and register standalone dockable `panels[]` in the `View` menu using stable `"<Title>###pack_panel:<game_id>:<panel_id>"` window IDs.
- **Tests:** Headless tests for `PanelNodeFilter` cross-profile safety, `V-UI-5`, `computeScopedTotals()` Resource I/O Balance, `group_breakdown` (`sum_ceil` vs `ceil_sum`, multi-key `[machine.id, param.voltage_tier]`, group hover metric totals), cache-hit non-recomputation when `(solveGen, selectionGen)` is unchanged, and scope switching (`Project` vs `Selection`).
- **Manual checks:** Verify `group_by: [machine, voltage_tier]` breakdown + hover tooltip + click-to-select, verify Selection Totals stays 60 fps when selecting 500 nodes, toggle standalone pack custom panel in `View`.

#### Task 6.8 — Link Waypoints, Render Styles & Connection Flow Labels (`feat/canvas-visuals-and-perf`)
- **Model:** Orchestrator (Neon) · **Covers:** `ADD-7`, `ADD-8`
- **Scope:**
  - Add `std::vector<Vec2> waypoints` to `src/core/graph/Connection.h`, serialize in `.fpp` v2, copy/offset in `CopyBuffer`/`PasteCommand`, and add undoable `Add`/`Move`/`Remove`/`ClearWaypointCommand` + co-translation when dragging both endpoint nodes together.
  - Extend `imgui-node-editor` `Link` with multi-segment pure geometry helpers (`computeWirePath`, `computeFlowLabelAnchor`) for **`Bezier`** (smooth $C^1$ curve through waypoints), **`Straight`** (polyline + stubs), and **`RightAngle`** (orthogonal routed with rounded corners), including point & marquee `TestHit`, `GetBounds`, and interactive waypoint insert (double-click/context menu), drag, and delete (`Delete`/double-click/context menu).
  - Add `AppSettings::linkStyle` + Status Bar switcher.
  - Render crisp **Connection Flow Labels** on dedicated canvas channel `c_LinkChannel_Labels` (staggered on both fan-out splitters and parallel multi-wires between the same node pair, hidden when `zoom < 0.45` or screen wire length `< 24 px`, hover always shows full tooltip).
- **Tests:** Headless unit tests for waypoint serialization, undo/redo commands, co-translation, and pure geometry helpers (multi-segment Bezier/Straight/RightAngle bounds, fan-out & parallel-wire stagger anchors, and point/rect hit-testing).
- **Manual checks:** Insert, drag, undo/redo, and delete waypoints across all 3 link styles; verify flow labels stay legible on crossings, fan-out splitters, parallel wires, and tight `35–45 px` gaps, and disappear smoothly when zooming out.

#### Task 6.9 — Node Card Redesign, Deterministic `computeNodeLayout`, Opaque-Safe Pins, Compatible-Pin Dimming & Virtual Resource Source/Sink (`feat/canvas-visuals-and-perf`)
- **Model:** Orchestrator (Neon) · **Covers:** `REM-3`, `REV-5`, `ADD-6`, `ADD-10`, `D-UI-14` *(final)*
- **Scope:**
  - *(Note: Connection Flow Labels are already live from 6.8 and `Node::position` is already app-owned from 6.2 — zero blind `dev` window and zero layout rework!)*
  - Wire dynamic `icon_param` via `IconRef::fallback_id` (zero-flicker fallback to base machine icon) + corner `icon_badge` rendering.
  - Redesign `FactoryNodeEditor::drawNodes()` to draw strictly into `computeNodeLayout()` (`BeginNode(id, pos, layout.size)` with `EndNode` overflow debug check only): remove flow numbers from inside node pins, add compact header strip, render GameData `node_view` + user **View Density** (`Minimal` / `Default` / `Detailed`), **inline node-body editable machine count** (left-click focuses inline `MathInput` without a popover; `Enter`/left-click outside applies; `Esc`/right-click outside cancels; right-click on machine count/input clears constraint; explicit mode override in Inspector) with constraint glyph, and muted card visuals.
  - **Solver Bottleneck Root-Cause Attribution & `Auto` Parallel-Branch Refinement (update `docs/solver.md` + `tests/test_factory_solver.cpp` per Hard Rule 3):**
    - Extract exact binding causes for every bottlenecked goal directly from GLOP's Stage 1 optimal basis reduced costs / dual values (identifying binding `LIMIT`/`TARGET`/`PUSH` port or machine caps, no-overflow `E_p = 0` locks, or closed-cycle starvation when no caps bind), expose cause lists on `FactorySolver`, surface `"Limited by <Node> (<Port/Machines>)"` with jump-to-cause in `Problems` & tooltips, and visually highlight active/binding caps on the canvas (`#E5A93C` active cap glyph + cause highlight on hover).
    - Refine `AUTO` Step 1c node machine-constraint resolution to use directional downstream reachability (plus same-node port targets) so parallel non-upstream branches resolve to `TARGET` even when a sibling branch has a port `TARGET`.
  - Replace behind-icon `AddRectFilled` with **colorblind & opaque-icon-safe outer socket shapes + 2 px outer accent strips + framed icon slots** (`resolvePinVisualState()`); replace `[P]`/`[T]`/`[L]`/`[!*]` with `ImDrawList` **vector constraint glyphs** + bottlenecked saturation bars; draw **floating outside rates** beside unconnected pins, floating amber `+excess` outside wired outputs, and bottlenecked wired targets on a canvas overlay channel (`pillHeight <= rowHeight - 2 px`, quadtree query margin `160 px`, auto-hidden below `zoom < 0.45`).
  - Expose `ed::GetActiveCreatePin()` and implement **Compatible-Pin Dimming** during wire dragging (`ADD-6`).
  - Implement **Virtual Resource Source (Import) & Resource Sink (Export) Nodes (`ADD-10`):**
    - Add `NodeKind` (`Recipe` / `ResourceSource` / `ResourceSink`) + `virtual_resource_key` in `Node.h`, `FactoryGraph.*`, `.fpp` v2 (non-breaking), atomic `Shift+Drag` creation undo command, and `CopyBuffer`/`PasteCommand`.
    - Integrate into `FactorySolver` (zero machine weight $w_n = 0$; `ResourceSource` as Raw Source $\mathcal{B}^{\text{raw}}_K$; positively constrained `AUTO` `ResourceSink` resolving to Step-1 `TARGET` so it pulls side-exports alongside other targets; passive unconstrained absorption; mute == delete) and update `docs/solver.md` per Hard Rule 3.
    - Render compact deterministic terminal cards via `computeNodeLayout()` / `drawNodes()`, trigger on `Shift+Drag` from any pin onto empty canvas (opening & focusing its inline `MathInput` rate popover immediately) plus Pin Context Menu fallback, and hook into `computeScopedTotals()` (Net Inputs/Outputs, excluded from Machine BOM/metrics), `Inspector`, `Graph Explorer`, `Problems`, and `Ctrl+/` Shortcuts modal.
- **Tests:** Headless unit tests for `node_view` evaluation, `computeNodeLayout()` exact sizes & `kOutsideLabelGutter` across density modes (including compact `ResourceSource`/`ResourceSink` cards), `resolvePinVisualState()`, compatible-pin predicate logic, `.fpp` v2 round-trip + atomic undo/redo + `computeScopedTotals()` I/O Balance for virtual terminals, and dedicated `FactorySolver` tests in `tests/test_factory_solver.cpp` (Polyethylene + side Ethylene `ResourceSink` simultaneous targets, `ResourceSource` import cap/push, zero machine weight preference, unconstrained sink surplus absorption, and mute equivalence).
- **Manual checks:** Verify GTNH opaque icons (all pin states clearly distinguishable by both shape and color) and 12–16 pin Distillation Tower / Assembly Line vertical stacking without overlap; switch `voltage_tier` to confirm instant icon/badge update; verify changing targets never resizes node width; drag an `Oxygen` wire and confirm all non-`Oxygen` pins dim immediately; zoom out `< 0.45` to verify outside & wire labels hide cleanly together; `Shift+Drag` from an `Ethylene` output wired to `Polyethylene` onto empty canvas, enter a desired export amount (`50` or `144*16`) + `Enter`, verify both `Polyethylene` and extra `Ethylene` solve simultaneously and appear under Resource I/O Balance Exports (and test `Shift+Drag` from an input pin to create an Import source + `M` mute toggle).

#### Task 6.10 — Configurable Snapping (`Alt` Toggle), Viewport Link Culling & `showFlow` LOD (`feat/canvas-visuals-and-perf`)
- **Model:** Orchestrator (Neon) · **Covers:** `REV-7`, `REV-8`, `REM-8` *(snapping)*
- **Scope:**
  - Add `snapToGrid` (default `false`), `gridSnapSize` (default `16.0f`), and `snapModifierMode` (default `SnapModifierMode::TapToggle`, optional `HoldInvert`) to `AppSettings`, Settings UI, Status Bar, and `ed::Config`; replace hardcoded pin-pivot snapping in `DragAction` with clean top-left/waypoint grid snap driven by pure `shouldSnap` / clean-tap `Alt` detection (ignoring `Alt+Click` and `Alt+Drag` chords).
  - Fix all 4 `showFlow` bottlenecks in `FlowAnimationController` / `FlowAnimation` ($O(1)$ map lookup, real cleanup/pooling in `Release()`, $O(M)$ monotonic `SamplePath()`, zoom-adaptive LOD at `< 0.35` and `< 0.15`).
  - Viewport-cull links in `FactoryNodeEditor::drawConnections()` and `showFlow()` against `viewRect` using endpoint + waypoint AABBs.
- **Tests:** Deterministic `ctest` assertions on a 1,000-node / 2,000-link scene (0 leaked animations post-`FlowDuration`, culled link count == visible links) + logged benchmark timings (§7.3); unit tests for `TapToggle` vs. `HoldInvert` `Alt` state machine (verifying `Alt+Click` / `Alt+Drag` never toggle snap) and link AABB culling with waypoints.
- **Manual checks:** Trigger `Z` (`Show Flow`) on a 1,000+ node graph at `1.0×`, `0.3×`, and `0.1×` zoom — confirm smooth FPS; tap `Alt` to toggle snap on/off cleanly and verify `Alt+Click` link deletion does not toggle snap.

#### Follow-On Dedicated Milestone (Post-Step 6, Pre-Step 7) — Solver-Transparent Subgraphs (`design/subgraphs` → `feat/subgraphs`)
- **Model:** Neon (`XHigh`) for `docs/design/subgraphs.md`, then Orchestrator (Neon) for implementation · **Covers:** `ADD-9`
- **Scope:** Dedicated UI/serialization spec followed by solver-transparent `Subgraph` containers over the single flat `FactoryGraph` (`Node::subgraph_id`, `SUBGRAPH_ID_OFFSET` in `IdUtils.h`), derived proxy pins & inner boundary stubs, `ed::ResetTransientState()` step-in/out + Breadcrumb bar navigation, `Ctrl+G` Group/Ungroup Selection with automated solver-invariance tests, Graph Explorer hierarchy tree, and `Current Subgraph` Totals scope.

---

## 7. Cross-Cutting Engineering & Quality Guardrails

Every Step 6 task must adhere to these four cross-cutting rules so UI complexity never regresses frame rate, HiDPI sharpness, or CI reliability:

1. **Generation-Counter Caching for Derived Panel Views:**
   - Maintain monotonic `graphTopologyGen`, `solveGen`, and `selectionGen` counters on the active graph/editor.
   - `Totals & Balance` (`Project`, `Subgraph`, and `Selection` scopes, `resource_balance`, and `group_breakdown` expressions), `Problems`, and `Graph Explorer` recompute their row models **only when `(solveGen, selectionGen, activeScope, filterQuery)` changes** — never scanning 1,000+ nodes or evaluating `PanelNodeFilter` on every 60 Hz frame. `group_breakdown` hover tooltips cache for the currently hovered bucket key.
2. **HiDPI / Content Scale & Vector-Only UI Symbols:**
   - Query `glfwGetWindowContentScale()` at startup and via `glfwSetWindowContentScaleCallback()`: rasterize `FontRegistry` (`uiFont`, `mathFont`, `mathItalicFont`) at `round(settings.fontSize * dpiScale)` and scale `ImGuiStyle` (`ScaleAllSizes`) cleanly for crisp 4K and fractional-scaled Linux/Windows displays.
   - Keep all stored and computed graph coordinates (`Node::position`, `Node::size`, `Connection::waypoints`, `kLayoutEm = 16.0f`) in **DPI-independent logical canvas units** so layouts and `.fpp` files behave identically on every monitor.
   - Draw all chrome, status, socket, and constraint symbols (`✓`, `⚠`, `★`, `×`, `⊤`, `»`, chevrons) via `ImDrawList` vector helpers — never rely on Unicode symbol coverage in prose fonts.
3. **Non-Flaky Performance Testing in `ctest` (`AGENTS.md` §5 Compliance):**
   - Never fail normal `ctest` runs on tight wall-clock millisecond thresholds (e.g., `< 5 ms`) that can flake on shared or slow Windows/Linux CI runners.
   - Assert **deterministic structural complexity invariants** in `ctest` (0 leaked `FlowAnimation` entries after `FlowDuration`; 0 `row_meta` evaluations during `RecipeSearchIndex` construction and `<= visibleRows` per frame; culled link submission count == visible AABB hits; panel cache hit count on idle frames).
   - Log wall-clock timings via `LOG(INFO)` with generous catastrophic-regression bounds in `ctest`, and gate strict target budgets (`< 5 ms` 50k search in Release) behind an opt-in `FP_STRICT_PERF=1` environment variable for local benchmarking.
4. **Pure Headless Helpers for UI Geometry & State:**
   - Extract non-trivial UI logic into ImGui-free, unit-tested C++ functions: `computeNodeLayout()`, `resolvePinVisualState()`, `computeWirePath()`, `computeFlowLabelAnchor()`, `updateSnapModifierState()`, `collectProblems()`, and `computeScopedTotals()`.
