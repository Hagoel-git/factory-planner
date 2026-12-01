# Factory Planner — Whole-App UI/UX Audit & Design Decisions

**Status:** Approved design specification (Step 5 audit, locked across three alignment reviews).  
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
| **D-UI-8** | Inline math inputs | **Every calculation-related numeric input** (pin constraints, machine constraints, numeric/int node params & project globals) evaluates math expressions (`144*16`, `780*2`, `100/3`) via existing `src/core/expr/`, rendered in **italic/cursive** while editing with live preview, persisting both evaluated value and formula string so re-editing recalls the italic expression. |
| **D-UI-9** | Machine constraints & node mute | Add LP-linear **Machine-Count Constraints** directly on node machine count text (`Limit`/`Target`/`Push`) and **Node Mute / Disable** (`M` shortcut + right-click/Inspector) to A/B test alternate branches without deleting wires. |
| **D-UI-10** | Dynamic tier/parameter icons | Profile/Machine `"icon_param"` convention (`machines/<id>_<opt>.png` → fallback `machines/<id>.png`) + optional corner tier/option badge (`options/<set>/<key>.png` or colored `label` pill). Statically enumerable by `gamedata_tool` (`check-icons`, `prune-icons`, `pack-icons`, `validate`). |
| **D-UI-11** | Node-editor rework | App-owned `Node::position`/`size` (GUI-free `Vec2` in `core/graph/Node.h`), undoable/serialized `Connection::waypoints`, `Bezier`/`Straight`/`Right-Angle` link styles, configurable snapping (OFF by default, `Alt` inverts), 4-part `showFlow` + link-culling performance fix, and aggressive pruning of dead vendored code. |
| **D-UI-12** | Subgraphs scheduling | Step 6 keeps the architecture **subgraph-ready** (app-owned `Node` state, scoped Totals, Breadcrumb bar slot, Graph Explorer panel, removal of `imgui-node-editor` Groups). **Subgraphs** (hierarchical step-in factory nodes with Flattened Global LP solving) ships as its own dedicated step immediately after Step 6, before Step 7 (Auto-Layout + Generate). |

### Deliberate Non-Goals (Explicitly Excluded from Step 6)
To keep the app clean, fast, and focused, the following ideas were evaluated and **intentionally excluded**:
- **VS Code Activity Bar & Command Palette** — Native Dear ImGui Docking + `View` menu toggles + `Ctrl+F` Graph Explorer cover layout switching and navigation with less visual clutter.
- **Canvas Minimap** — Overkill given fast `Fit View` (`F`), `Shift+F` (Fit Selection), Graph Explorer jump-to-node, and upcoming Subgraphs.
- **Upstream/Downstream Chain Highlight & Drop-Node-Onto-Wire Insertion** — Unnecessary interaction complexity for Step 6.
- **Align / Distribute Selected Nodes** — Skipped in favor of Step 7 Auto-Layout.
- **Recipe Picker Per-Rate-Unit Toggle** — Picker stays strictly **Per Craft** (plus craft time) to keep recipe comparisons simple and faithful to in-game recipes.

---

## 1. Competitive UX Comparison

Comparing Factory Planner against the four strongest factory-planning tools clarifies where Factory Planner already excels and which proven UX ergonomics we should adopt or surpass:

| Dimension | Factory Planner (Current v0.12) | Satisfactory Tools | Factorio's FactoryPlanner | YAFC (Yet Another Factorio Calculator) | Satisfactory Modeler | **Factory Planner (Target v0.13+)** |
|---|---|---|---|---|---|---|
| **Core Model** | Freeform directed graph + 4-stage lexicographic LP (`LIMIT`/`TARGET`/`PUSH`) | Black-box LP generator → static Sankey diagram | Hierarchical tabular subfloors + matrix/LP solver | Hierarchical tabular sheets + cost-weighted LP | Freeform node graph + local propagation | **Freeform + hierarchical Subgraph LP** (exact global cycles & multi-goal water-filling) |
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
- **Migration:** Remove all group types, APIs, style enums, `SizeAction`, and `HintBuilder` in Task 6.9 (`refactor/ne-prune`), simplifying z-order channel sorting and `Node` structs.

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
| `REV-5` | Node card redesign (zero internal rates, `node_view`, opaque-safe pins, vector constraint glyphs, outside tags) | `FactoryNodeEditor.cpp:1230-1575, 3389-3414` | **P0** | M |
| `REV-6` | App-owned node state (`Node::position` & `Node::size`, headless undo, indexed `FindNode`) | `Node.h`, `FactoryGraph.*`, `ProjectIo.*`, `UndoRedoSystem.*`, `CopyBuffer.h`, `imgui_node_editor.*` | **P0** | L |
| `REV-7` | Configurable grid snapping (OFF by default, `Alt` inverts) | `SettingsManager.h`, `SettingsEditor.cpp`, `imgui_node_editor.*` | **P1** | S |
| `REV-8` | `showFlow` & large-graph performance (4-part fix + viewport link culling + flow LOD) | `imgui_node_editor.cpp:3130-3335`, `FactoryNodeEditor.cpp:703-709, 1578-1588` | **P0** | M |
| `REV-9` | Discoverability & keyboard flow cleanup | `Application.cpp:566-836`, `FactoryNodeEditor.cpp:1737-2143` | **P1** | S |

---

### Detailed `REVISE` Items

#### `REV-1` — Clean VS Code Dockable Workbench, Theme & Dedicated Math/Number Font
- **Where:** `src/app/Application.cpp:99-160, 224-335, 436-476`, `src/editor/settings_editor/SettingsEditor.cpp`
- **Priority:** `P0` · **Effort:** `M`
- **Rationale:** Visual cleanliness and flexible docking are foundational to multi-panel factory engineering (GTNH / Factorio / Satisfactory).
- **Target Design:**
  - **Custom VS Code Dark+ & Light+ ImGui Theme** (no new dependencies):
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
      - **Right Dock (default):** `Inspector` (top) and `Totals & Balance` (bottom or tabbed with `Project Globals` + pack custom panels).
      - **Left Dock (default collapsed/tabbed):** `Graph Explorer` (`ADD-2`).
      - **Bottom Dock (default collapsed/auto-openable):** `Problems` (`ADD-2`).
    - `Window > Reset Window Layout` rebuilds this clean deterministic split via `ImGui::DockBuilderSplitNode`.
  - **Crisp Vector Chrome Icons:** Replace ASCII `<`, `>`, `P`, `X` with lightweight `ImDrawList` vector primitives (chevron, star/pin for preferred machine, close cross, filter funnel, warning/error badges).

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
    - Precompute per-recipe: lowered tokens for recipe name, input resource names/ids, output resource names/ids, compatible machine names/ids, category id, and setup item names/ids; plus per-machine/per-category inverted posting lists (`std::vector<uint32_t>`) and numeric attribute vectors for zero-allocation sorting/filtering.
    - Multi-token whitespace-split AND matching (`"poly eth chem"` matches any recipe containing all three tokens across fields; explicit prefixes `in:`, `out:`, `m:`, `cat:`, `setup:` narrow the match to that field).
    - Maintain `< 5 ms` filter budget on 50k–200k synthetic & GTNH packs (measured in automated tests).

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
         - Dynamic Machine Icon (`icon_param` resolved, `2 × fontSize` square, with optional corner tier/option badge from `ADD-3`).
         - **Clickable Machine Count** in `mathFont()` (e.g., `2.40`) + vector constraint glyph beside it if node has a Machine-Count Constraint (`ADD-5`). Clicking/right-clicking opens the quick Machine-Count Constraint popover with `MathInput`.
         - GameData `node_view.rows` (or fallback `ui.placement == Body` params, `display == Body` metrics, and `setup` chips) — hidden in `Minimal` density.
       - **Right Column (Output Pins):** Mirror of Left Column: `[Vector Constraint Glyph if constrained] [Framed Resource Icon] [2 px Status Accent] [Outer Edge Socket]`. **No rate text inside node.**
  - **Opaque-Icon-Safe Pin Status Indicators (`D-UI-5`):**
    - Remove `AddRectFilled` behind icons completely (`REM-3`).
    - Render a crisp **Pin Socket** (circle `r = 4 px` at outer edge of pin): **hollow ring** when unwired, **solid filled dot** when wired.
    - Render a **2 px outer vertical accent bar** on the card edge + **1.5 px outer frame** around a 1.5 px padded icon slot (always visible around 100% opaque 64×64 GTNH textures):
      - **Unconnected Input (Raw Import):** Soft red/rose (`#E05A5A` dark / `#D13438` light).
      - **Unconnected Output (Final Product):** Emerald green (`#3FB950` dark / `#107C10` light).
      - **Excess Output (`excess_rate > 1e-4`):** Amber (`#E5A93C` dark / `#C87A00` light) + floating outside `+excess` tag.
      - **Normal Wired Pin:** Neutral subtle border (or optional `resource_kinds.<kind>.color` tint on the socket if declared by pack).
      - **Bottlenecked Goal:** High-contrast crimson/orange (`#F97316` / `#EF4444`) double-ring around the constraint glyph + thin saturation progress bar (visually distinct from excess amber).
  - **Vector Constraint Glyphs (replacing `[P]`/`[T]`/`[L]`/`[!*]`):**
    - Drawn with `ImDrawList` at `0.85 × fontSize` (crisp at all zoom levels):
      - **Target (`T`, pull):** Bullseye / crosshair circle (`#3794FF` when met; `#F97316` when bottlenecked).
      - **Limit (`L`, cap):** Horizontal top bar with upward arrow (`⊤` cap glyph; `#94A3B8` normal, `#E5A93C` when active/binding).
      - **Push (`P`, force downstream):** Double forward chevron (`»`; `#A855F7` when met; `#F97316` when bottlenecked).
  - **Floating Outside Pin Labels (drawn on canvas draw list *outside* node bounds, zero impact on `Node::size`, auto-hidden when `zoom < 0.45`):**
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
    - `ed::BeginNode(NodeId id, const ImVec2& position)` positions the node from app state every frame (no internal `NodeSettings` lookup, no `SetNodePosition()`).
    - `ed::EndNode(ImVec2* outSize = nullptr)` writes back the measured layout size into `node->size` immediately.
    - During active node drag, `ed::DragAction` reports the live drag delta / new position via a small query API (`ed::QueryDraggedNode(NodeId* id, ImVec2* newPos, bool* finished)` or writing through registered `ImVec2*` pointers per frame) so `FactoryNodeEditor` updates `Node::position` smoothly during drag and commits a single `MoveNodeCommand` on drag end—eliminating `FactoryNodeEditor`'s fragile external `ImGui::IsMouseDragging()` shadow tracking (`FactoryNodeEditor.cpp:1692-1734`)!
    - Expose `ed::GetViewState(ImVec2* scroll, float* zoom)` and `ed::SetViewState(ImVec2 scroll, float zoom)` so `ProjectIo` serializes camera view cleanly in `nlohmann::json` without `crude_json`.
  - **Serialization & Format Version Bump:**
    - `FactoryGraph::serialize()` writes `pos: [x, y]` per node (and `waypoints` per connection in `ADD-7`, `machine_constraint`/`muted`/math exprs in `ADD-4`/`ADD-5`).
    - Bump `ProjectIO::kFormatVersion` (`src/services/ProjectIo.h:17`) from `1` → `2` (per Roadmap Decision D4, clean break with clear version error on older files).
  - **Headless Undo/Redo & CopyBuffer:**
    - `AddNodeCommand`, `RemoveNodeCommand`, `MoveNodeCommand`, and `PasteCommand` read/write `Node::position` directly on `FactoryGraph` with zero `ed::GetNodePosition` / `ed::SetNodePosition` calls (drop `CopyBuffer::nodePositions` since `CopyBuffer::nodes` already carries `Node::position`!). All position undo/redo becomes 100% unit-testable in headless `ctest`!
  - **Indexed `FindNode()`:** Replace `FindItemInLinear` (`imgui_node_editor.cpp:2119`) with an `std::unordered_map<uintptr_t, Node*>` (or sorted vector + separate z-order array) so node lookup inside `BeginNode`/`End` is $O(1)$ instead of $O(N)$.

#### `REV-7` — Configurable Grid Snapping (Off by Default)
- **Where:** `src/services/SettingsManager.h`, `src/editor/settings_editor/SettingsEditor.cpp`, `external/imgui-node-editor/imgui_node_editor.{h,cpp}`
- **Priority:** `P1` · **Effort:** `S`
- **Rationale:** Always-on 16 px pin-pivot snapping makes free placement feel sticky and surprises users.
- **Target Design:**
  - Add `bool snapToGrid = false;` and `float gridSnapSize = 16.0f;` (clamped `4–128 px` in Settings) to `AppSettings` and `ed::Config`.
  - Quick toggle in the Status Bar (`Snap: Off` / `Snap: 16px`) synced live to all open editors.
  - Inside `DragAction::Process()`: remove the pin-pivot alignment loop (`REM-8`); compute `const bool snap = config.SnapToGrid ^ ImGui::GetIO().KeyAlt;` (so holding `Alt` **temporarily snaps** when snapping is OFF, and **temporarily free-drags** when snapping is ON!). Apply cleanly to node top-left and dragged link waypoints (`ADD-7`).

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
  5. Verify with an automated stress benchmark (1,000 nodes / 2,000 links at `1.0×` and `0.1×` zoom) asserting frame update/draw work stays well under budget and zero animations leak after `FlowDuration`.

#### `REV-9` — Discoverability & Keyboard Flow Cleanup
- **Where:** `src/app/Application.cpp:566-836`, `src/editor/factory_planner/FactoryNodeEditor.cpp:1737-2143`
- **Priority:** `P1` · **Effort:** `S`
- **Rationale:** Key interactions (`Alt+Click` delete link, `Alt+Drag` link marquee, `Ctrl+Shift+Z` redo, `Ctrl+Shift+V` paste special, `F3` debug) are currently invisible in the UI, and common workflows lack direct shortcuts.
- **Target Design:**
  - Add **`Space`** (reclaimed via `REM-5`) → Quick Add Recipe popup at cursor.
  - Add **`Ctrl+D`** (reclaimed via `REM-5`) → Duplicate selected nodes & internal wires with a small `(+32, +32)` offset (undoable `PasteCommand` or `DuplicateCommand`).
  - Add **`M`** → Toggle Mute/Unmute on selected node(s) (`ADD-5`).
  - Add **`Ctrl+F`** → Focus **Graph Explorer** search box (`ADD-2`).
  - Add **`Shift+F`** → Fit camera to current selection (`F` remains Fit All).
  - Add **`Ctrl+0`** → Reset zoom to `100%`.
  - Unify Redo menu label (`Ctrl+Y / Ctrl+Shift+Z`) and add `View` panel toggles + `Help > Keyboard Shortcuts` (`?`) modal listing all shortcuts and mouse modifiers cleanly.
  - Add **quick-click popovers**: left-clicking/double-clicking a node's machine count opens the inline Machine-Count Constraint popover; double-clicking a pin opens the Pin Constraint popover (right-click context menus remain available too).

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
| `ADD-9` | Subgraphs Architectural Blueprint *(Dedicated Post-Step 6 Milestone)* | `FactoryGraph`, `FactorySolver`, `ProjectIo`, `UndoRedoSystem`, `FactoryNodeEditor` | **P1** | XL |

---

### Detailed `ADD` Items

#### `ADD-1` — Thin Status Bar & Subgraph-Ready Breadcrumb Bar
- **Priority:** `P0` · **Effort:** `S`
- **Rationale:** Moves high-frequency controls (`Rate Unit`, `Precision`, `Grid`, `Snap`, `Link Style`, `Density`) out of cramped sidebars into a persistent `24 px` VS Code-style footer always visible regardless of panel layout, while reserving the Subgraph navigation header.
- **Specification:**
  - **Bottom Status Bar** (`ImGuiViewport` bottom strip, `24 px` high, non-dockable):
    - *Left cluster:* Active Game Pack (`"GTNH 2.7.2"`) · Clickable **Solver Status & Time** (`"✓ 1.4 ms"` or `"⚠ 3 problems"` → opens/focuses `Problems` panel) · Selection count (`"3 selected"`).
    - *Right cluster (all compact clickable segments opening crisp popups or toggling immediately):* **Rate Unit** (`/s`, `/m`, `/h`, `/t`) · **Precision** (`Auto`, `.0`–`.4`) · **Density** (`Min` / `Std` / `Det`) · **Link Style** (`Bezier` / `Straight` / `Ortho`) · **Snap** (`Off` / `16px`) · **Grid** (`Off` / `On`) · **Zoom %** (`100%` in `mathFont()`, click to reset 100% / right-click Fit View).
  - **Canvas Breadcrumb Bar** (`24 px` thin header strip at top of each project tab):
    - In Step 6, displays compact project root path (or hides cleanly until Subgraphs exist) plus quick right-aligned canvas buttons (`Fit View`, `Show Flow`, `?` Shortcuts).
    - Ready for **Subgraphs** (`ADD-9`) to render clickable `Root > Petrochem > Polyethylene` segments without re-architecting tab layout.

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
      - **Bottlenecked Goals** (`isGoalBottlenecked()` pins or machine constraints showing `%` saturation).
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
- **Runtime resolution order (`IconCache`):**
  1. When a node's active profile/machine has `icon_param` resolving to option key `<opt>`: request `machines/<machine.id>_<opt>.png`.
  2. If that variant icon is absent, fall back seamlessly to `machines/<machine.id>.png` (and still render `icon_badge` if declared, so packs work gracefully even without 500 per-tier PNGs!).
- **`gamedata_tool` static enumeration (`IconToolUtils.h:18-28`):**
  - Add `bool optional = false;` to `ReferencedIcon`.
  - For every machine whose effective profile/machine specifies `icon_param`, `collectReferencedIcons()` statically enumerates `machines/<machine.id>_<opt.key>` for every option in that parameter's `option_set` (respecting static `allowed_if` if literal or machine-only, or all options in the set) with `optional = true`.
  - Behavior across commands:
    - `pack-icons`: packs every present variant PNG into `icons.pak`.
    - `prune-icons`: treats `optional` keys as referenced — **never deletes** variant PNGs.
    - `check-icons` / `validate`: validates `V-ICON-1` (valid square PNG ≤ 64×64) on every *present* variant PNG; skips `V-W-1` missing-icon warnings for `optional` variants when base `machines/<machine.id>.png` exists.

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
- `tabs`: `{ "by": "machine" }` | `{ "by": "category" }` | `{ "custom": [ { "id", "label", "icon_machine"?, "match": "<recipe-bool-expr>" } ] }`.
- `filters`: `enum` (option set + `match` expr over `recipe.*` and `option.*`), `tristate` (Any / Yes / No over bool `recipe.*` expr), or `range` (min/max over numeric `recipe.*` expr).
- `row_meta`: compact badges computed once per recipe (static `recipe.*` context — zero runtime cost on 50k+ rows!).
- **Fallback:** When omitted, the picker defaults to `tabs: { "by": "machine" }` (when >1 machine exists), universal multi-field search (`in:`, `out:`, `m:`, `cat:`, `setup:`), and standard sorts (`Relevance`, `Name`, `Craft Time`, `Inputs`).

##### 5. Flexible Totals Sections & Standalone Custom Panels (`totals_sections` & `panels`)
- Optional top-level keys in `game.json`:
  - `"totals_sections": [ <Block>, ... ]` — customizes the sections inside the built-in **Totals & Balance** panel.
  - `"panels": [ { "id": "<slug>", "title": "<Title>", "default_open": false, "sections": [ <Block>, ... ] }, ... ]` — registers standalone dockable side panels in the `View` menu (like VS Code extension views).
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
  - **Visual & Editing Lifecycle:**
    1. **Plain number entered (e.g., `120`):** Displays `120` in `mathFont()` (Regular); clears any stored expression string.
    2. **Math expression typed (contains operators/parens/functions, e.g., `144*16`):**
       - While editing (active focus), input text switches to **`mathItalicFont()` (`JetBrainsMono-Italic.ttf`)** with a subtle accent border and a live non-intrusive preview hint right beside/under the field (`"= 2304"`, or red error text if incomplete/invalid).
       - On **`Enter`** or deactivation: evaluates the expression, commits the numeric value AND saves the raw formula string (`constraint_expr`, `machine_constraint_expr`, `node.param_exprs[id]`, `graph.global_exprs[id]`) inside the undo command and `.fpp` file.
       - When unfocused, displays the evaluated numeric result (`2304`) in `mathFont()` (Regular) with a subtle `fx` tint/micro-dot indicating an underlying formula exists (hover tooltip shows `"= 144*16"`).
    3. **Re-editing a formula-backed input:** Clicking/focusing the field automatically restores the saved formula (`144*16`) in **`mathItalicFont()`** (`AutoSelectAll`) so the user can edit `*16` → `*32` directly!
  - **Rate-unit interaction for Pin Constraints:** Pin constraint expressions are stored in the project's **display unit at entry time** (or stored with the display rate unit, converting cleanly on rate-unit change — simpler & rock-solid: store `constraint_expr` + `constraint_expr_unit`; when the user changes project rate unit, evaluate in `constraint_expr_unit` → convert to current display unit, or clear `constraint_expr` if edited in a new unit so `"144*16"` never silently changes meaning when switching `/s` ↔ `/m`!).

#### `ADD-5` — Node Machine-Count Constraints & Node Mute (`M`)
- **Priority:** `P0` · **Effort:** `M`
- **Rationale:** "I built 4 Macerators — how much do they produce?" and "What happens if I mute this alternate line?" are top daily planning operations in Factorio, Satisfactory, and GTNH. Both are 100% LP-linear.
- **Specification (must update `docs/solver.md` and add dedicated solver tests per `AGENTS.md` Hard Rule 3):**
  - **Data Model (`src/core/graph/Node.h`):**
    - `double machine_constraint = -1.0;` (`< 0` = unconstrained)
    - `ConstraintMode machine_constraint_mode = ConstraintMode::AUTO;` (`AUTO` resolves to `LIMIT` when the node has downstream wired outputs or upstream wired inputs with another goal, or `TARGET` on standalone/sink-free chains — exact rule documented in `docs/solver.md`!)
    - `std::string machine_constraint_expr;` (for `ADD-4` italic math recall)
    - `bool muted = false;`
  - **Solver Integration (`src/core/graph/FactorySolver.cpp`):**
    - **Muted node (`node.muted == true`):** Treated identically to `BLOCKED` inside `isNodeActiveInSolver()` — excluded from LP topology, all ports/machine_count/crafts solved to `0`, all incident wires marked `WireState::INACTIVE` (never deleted!), and excluded from metric totals (and NOT reported as an Error/Warning in Problems!).
    - **Machine-Count Constraint (`node.machine_constraint >= 0`):** Since $M_n = \frac{t'_n}{a_p} R_p$ for the node's reference port $p$ (`findReferencePort`), $M_n$ is already a single scalar linear term in the LP!
      - `LIMIT`: adds hard linear cap $M_n \le g_n$.
      - `TARGET` / `PUSH`: participates directly in Stage 1 max-min water-filling (`G_K`) alongside port goals, with saturation ratio $M_n / g_n$ exposed via `isNodeGoalBottlenecked(node_id)` and `getNodeGoalSaturation(node_id)`.
      - Note: `machine_constraint == 0` with `LIMIT` cleanly caps the node to `0` machines without muting its wires.
  - **Undo & Persistence:** `SetNodeMachineConstraintCommand` and `ToggleNodeMutedCommand` (composite for multi-selection when pressing `M`); serialized on `Node` in `FactoryGraph::serialize()`.
  - **UI:** Clicking/right-clicking the machine count text on a node opens a tiny anchored popover (`MathInput` + `Auto / Limit / Target / Push` + current actual/saturation); `M` toggles mute on selected node(s).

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
    - **Select & Drag:** Hovering or selecting a link displays subtle circular waypoint handles (`r = 4.5 px`); dragging a handle moves the waypoint live (respecting grid snapping + `Alt` invert from `REV-7`) and commits `MoveWaypointCommand` on release.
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
    - Every visible live `OK` connection renders a compact rounded pill at its **visual midpoint** (arc-length 50% on Bezier, or midpoint of the longest segment on Straight/RightAngle — automatically shifted slightly if near a waypoint handle) displaying the formatted flow rate in `mathFont()` (e.g., `60/m`, `2.5 L/s`).
    - Styled with theme-matched dark/light translucent pill bg + crisp 1 px subtle border so the number stays 100% legible over crossing wires or grid lines.
    - **Zoom LOD:** Automatically hidden when `zoom < 0.45` (matching outside pin rates) and skipped when the link is shorter than `48 px` in screen space (unless hovered), preventing overlapping label clutter on tight links or zoomed-out overviews.
    - Hovering a link highlights the link + its flow pill and shows full resource name + flow rate tooltip.

#### `ADD-9` — Subgraphs Architectural Blueprint *(Dedicated Post-Step 6 Milestone)*
- **Priority:** `P1` · **Effort:** `XL` *(scheduled right after Step 6, before Step 7 Auto-Layout/Generate)*
- **Rationale:** Hierarchical step-in Subgraphs ("factory inside a node") are the single biggest scalability feature for GTNH megabases (equivalent to Factorio FactoryPlanner subfloors / Satisfactory Modeler outposts). Designing Step 6 against this contract avoids any rework when Subgraphs land.
- **Architectural Contract (preserved throughout Step 6):**
  1. **Graph Model:** A Subgraph node is a composite `Node` owning a child `FactoryGraph` (or hierarchical node/port/connection container) with internal **Interface Input** and **Interface Output** boundary nodes whose ports mirror 1-to-1 as external pins on the parent Subgraph node.
  2. **Solver Semantics — Flattened Global LP:** Before solving, `FactorySolver` flattens the active project hierarchy into a single unified LP where each subgraph boundary port is an **exact zero-loss linear equality pass-through** ($R_{\text{parent}} = R_{\text{inner}}$). This preserves 100% exactness across arbitrary nesting depths, cross-boundary feedback cycles, coupled byproducts, and constraints set either outside or inside a subgraph.
  3. **Navigation & Editing UI:**
     - Double-click a Subgraph node (or select it in `Graph Explorer`) to **step into** its canvas (swapping the active `FactoryGraph*` + saved per-subgraph camera view; effortless once `Node` owns `position`/`size` via `REV-6`!).
     - **Breadcrumb Bar** (`ADD-1`) shows clickable hierarchy (`Root > Petrochem > Polyethylene`).
     - **`Ctrl+G` — Collapse Selection into Subgraph:** Detects all wires crossing the selection boundary, auto-creates internal Interface Input/Output nodes, replaces selected nodes with one Subgraph node, and preserves exact solved flows (undoable). Right-click → **Ungroup / Expand Subgraph** reverses it.
  4. **Scoped Totals:** Switching `Totals & Balance` (`REV-3`) to **`Current Subgraph`** aggregates metrics, Resource I/O Balance, and GameData `group_breakdown` recursively over all leaf nodes inside the active subgraph (and selecting a Subgraph node in parent view aggregates its contents under **`Selection`**!).

---

## 5. Discoverability, Keyboard Flow & Large-Graph Readability

### 5.1 Unified Keyboard & Mouse Reference (surfaced in `Help > Keyboard Shortcuts`, `?`)

| Shortcut / Interaction | Scope | Action | Status |
|---|---|---|---|
| `Space` | Canvas focused (`!WantTextInput`) | Open Recipe Picker at cursor | **New (`REV-9`, freed by `REM-5`)** |
| `Ctrl+D` | Canvas focused (`!WantTextInput`) | Duplicate selection (+offset) | **New (`REV-9`, freed by `REM-5`)** |
| `M` | Canvas focused (`!WantTextInput`) | Mute / Unmute selected node(s) | **New (`ADD-5`)** |
| `Ctrl+F` | Editor active | Focus Graph Explorer search box | **New (`ADD-2`)** |
| `F` / `Shift+F` | Canvas focused (`!WantTextInput`) | Fit All / Fit Selection | `F` existing, `Shift+F` **New** |
| `Ctrl+0` | Canvas focused | Reset zoom to 100% | **New (`REV-9`)** |
| `Z` | Canvas focused (`!WantTextInput`) | Show Flow animation (viewport-culled + LOD) | **Revised (`REV-8`)** |
| `Delete` | Canvas focused (`!WantTextInput`) | Delete selected nodes, links, or waypoint | **Revised (`ADD-7`)** |
| `Ctrl+Z` / `Ctrl+Y` (`Ctrl+Shift+Z`) | Active editor (`!WantTextInput`) | Undo / Redo | Existing (menu label unified) |
| `Ctrl+X` / `Ctrl+C` / `Ctrl+V` / `Ctrl+Shift+V` | Active editor (`!WantTextInput`) | Cut / Copy / Paste / Paste Special | Existing |
| `Ctrl+A` | Canvas focused (`!WantTextInput`) | Select All nodes | Existing |
| `Ctrl+N` / `Ctrl+O` / `Ctrl+S` / `Ctrl+Shift+S` / `Ctrl+W` / `Ctrl+Shift+T` / `Ctrl+Q` | Global / Editor | File & tab lifecycle | Existing |
| `F3` / `?` | Global (`!WantTextInput`) | Toggle Debug Window / Keyboard Shortcuts overlay | `F3` existing, `?` **New** |
| `Alt` (held during drag) | Canvas | Temporarily **invert** grid snapping (snap when off, free when on) | **Revised (`REV-7`)** |
| `Alt + Click` on link | Canvas | Delete clicked link immediately | Existing (now documented in `?`) |
| `Alt + Drag` marquee | Canvas background | Select links inside marquee | Existing (now documented in `?`) |
| `Double-Click` on link / waypoint | Canvas | Insert waypoint on link / Delete clicked waypoint | **New (`ADD-7`)** |
| `Double-Click` on pin / machine count | Canvas | Open quick inline Pin / Machine-Count Constraint popover | **New (`REV-9`, `ADD-5`)** |
| `Up`/`Down`/`Enter`/`Tab`/`Esc` | Recipe Picker popup | Navigate rows / Place recipe / Cycle filters / Close | **New (`REV-4`)** |
| `Enter` | Any `MathInput` field | Evaluate math expression (`144*16`) and commit | **New (`ADD-4`)** |

### 5.2 Large-Graph Readability & Zoom LOD Matrix

| Canvas Zoom (`ViewScale`) | Background Grid | Node Cards | Connection & Outside Flow Labels | `showFlow` Animation | Viewport Culling |
|---|---|---|---|---|---|
| **`>= 0.75`** | Full grid (if `showGrid` on) | Full active Density (`Minimal` / `Default` / `Detailed`) | Shown (skipped only if wire < 48 px on screen) | Wire glow + markers (12-seg circles, spacing `max(30, 24/zoom)`) | Nodes (quadtree) + Links (AABB) |
| **`0.45 – 0.75`** | Faded grid (`zoom²` alpha) | Full active Density | Shown (skipped if wire < 48 px on screen) | Wire glow + low-poly markers (6-seg, screen-bounded spacing) | Nodes + Links |
| **`0.35 – 0.45`** | Faded grid | Full active Density | **Hidden** (shown on hover only) | Wire glow + low-poly markers (screen-bounded spacing) | Nodes + Links |
| **`0.15 – 0.35`** | Skipped (alpha negligible) | Auto-simplified card (body widgets non-interactive/compact) | **Hidden** (hover only) | **Wire glow only** (zero marker circles) | Nodes + Links |
| **`< 0.15`** | Skipped | Simplified silhouette (icon + count + border) | **Hidden** | **Skipped completely** | Nodes + Links |

---

## 6. Proposed Sequential Split of Step 6 (and Follow-On Subgraphs Step)

Following Roadmap Decision **D1** (strictly sequential, one merged branch at a time), Step 6 is split into **9 tightly scoped sequential tasks (`6.1`–`6.9`)** ordered by architectural dependency and daily usability impact, followed by the dedicated **Subgraphs** step before Step 7:

```mermaid
flowchart TD
    S61["6.1 GameData v4 UI Ext (icons, node_view, picker, panels)"] --> S62["6.2 GTNH Flexible Recipe Picker (rail, filters, ChangeRecipe)"]
    S62 --> S63["6.3 Math Inputs, Machine Constraints & Node Mute"]
    S63 --> S64["6.4 Dockable Workbench, Scoped Totals & Custom Panels"]
    S64 --> S65["6.5 Node Card Redesign, Tier Icons, Opaque Pins & Drag Dimming"]
    S65 --> S66["6.6 App-Owned Node State (Node pos/size + headless undo)"]
    S66 --> S67["6.7 Link Waypoints, Styles & Connection Flow Labels"]
    S67 --> S68["6.8 Snapping, Link Culling & showFlow LOD"]
    S68 --> S69["6.9 imgui-node-editor Pruning & stb_image Relocation"]
    S69 --> SUB["Next Step: Subgraphs (spec + Flattened LP + step-in)"]
    SUB --> S7["Step 7: Auto-Layout & Generate"]
```

### Task Overview Table

| Task | Branch | Recommended Model | Covered IDs | Depends On | Primary Acceptance Criteria |
|---|---|---|---|---|---|
| **6.1** | `feat/gamedata-v4-ui-ext` | **Orchestrator (Neon)** | `ADD-3` | — | New schema keys parsed, validated (`V-UI-1..5`), `gamedata_tool` variant icons work, `docs/gamedata-v4.md` updated, all tests pass |
| **6.2** | `feat/recipe-picker-ux` | **Orchestrator (Neon)** | `REV-4` | 6.1 | Multi-token + field search (`< 5 ms` on 50k), vertical machine rail, Per-Craft rich rows, keyboard flow, `ChangeRecipeCommand` wired |
| **6.3** | `feat/math-inputs-machine-constraints` | **Orchestrator (Neon)** | `ADD-4`, `ADD-5` | — (or 6.2) | `evalUserMathExpr` + `MathInput` widget (italic recall), `JetBrainsMono` bundled, LP-linear machine constraints + Node Mute (`M`) with solver goldens & `docs/solver.md` |
| **6.4** | `feat/workbench-layout` | **Orchestrator (Neon)** | `REM-1`, `REM-2`, `REV-1`, `REV-2`, `REV-3`, `REV-9`, `ADD-1`, `ADD-2` | 6.1, 6.2, 6.3 | VS Code Dark+/Light+ theme, separate dockable panels (Inspector bulk-edit, Scoped Totals + flexible `group_breakdown` + hover tooltips, Globals, Problems, Explorer, pack `panels`), Status Bar, Breadcrumb slot, `?` shortcuts |
| **6.5** | `feat/node-visuals` | **Orchestrator (Neon)** | `REM-3`, `REV-5`, `ADD-6` | 6.1, 6.3, 6.4 | Zero internal pin rates, `node_view` + Density, dynamic `icon_param` + badges, opaque-safe sockets/accents, vector `T`/`L`/`P` glyphs, outside rates/excess, Compatible-Pin Dimming on wire drag |
| **6.6** | `feat/ne-owned-state` | **Opus** or **Neon (High)** | `REM-6` *(partial)*, `REV-6` | 6.5 | `Node::position`/`size` in `core/graph/Node.h`, `imgui-node-editor` keeps zero node state, `.fpp` v2, headless move/add/paste undo tests, $O(1)$ `FindNode()` |
| **6.7** | `feat/ne-waypoints` | **Orchestrator (Neon)** | `ADD-7`, `ADD-8` | 6.5, 6.6 | `Connection::waypoints` (insert/drag/delete/undo/serialize/co-translate), `Bezier`/`Straight`/`Right-Angle` styles, Connection Flow Labels with zoom LOD |
| **6.8** | `feat/ne-flow-lod` | **Orchestrator (Neon)** | `REM-8`, `REV-7`, `REV-8` | 6.6, 6.7 | Configurable snapping (OFF default, `Alt` inverts), grid skip when off, 4-part `showFlow` fix + link culling + flow LOD, 1k-node/2k-link stress test |
| **6.9** | `refactor/ne-prune` | **Hydrogen (High)** | `REM-4`, `REM-5`, `REM-6` *(final)*, `REM-7` | 6.6, 6.8 | Groups/`SizeAction`/`HintBuilder`, `ShortcutAction`, `Config` callbacks, `crude_json`, `examples/`, `docs/`, nested deps removed; `stb_image.h` moved to `external/stb/`; `Space`/`Ctrl+D` verified unswallowed |
| **Next** | `design/subgraphs` → `feat/subgraphs` | **Neon (XHigh)** design → **Orchestrator (Neon)** impl | `ADD-9` | 6.9 | Dedicated `docs/design/subgraphs.md`, Flattened Global LP solving + goldens, step-in Breadcrumbs, `Ctrl+G` Collapse/Expand, Explorer tree, `Current Subgraph` Totals |

---

### Detailed Task Cards

#### Task 6.1 — GameData v4 UI Schema Extensions (`feat/gamedata-v4-ui-ext`)
- **Model:** Orchestrator (Neon) · **Covers:** `ADD-3`
- **Scope:**
  - Extend `src/core/data/GameDataV4.h`, `GameDataLoader.cpp`, and `NodeEvaluator.cpp` with `icon_param`, `icon_badge`, `OptionDef::badge_color`/`badge_label`, `ResourceKindDef::color`, `Profile::node_view`, `GamePackage::recipe_picker`, `totals_sections`, and `panels` (all 5 block kinds).
  - Add validation rules `V-UI-1` .. `V-UI-5`.
  - Update `src/tools/gamedata_tool/IconToolUtils.*` and `CmdCheckIcons` / `CmdPruneIcons` / `CmdPackIcons` / `CmdValidate` to statically enumerate `optional = true` `icon_param` variants.
  - Update `docs/gamedata-v4.md` (embedded via `gamedata_tool guide`).
- **Tests:** Headless unit tests in `tests/test_gamedata_v4.cpp`, `tests/test_gamedata_tool.cpp`, and `tests/test_gamedata_icons.cpp` covering every new schema field, every `V-UI-*` failure, `icon_param` inheritance, and `check-icons`/`prune-icons`/`pack-icons` preservation of variant PNGs; verify 50k synthetic pack load budget stays unaffected.

#### Task 6.2 — GTNH-Grade Flexible Recipe Picker (`feat/recipe-picker-ux`)
- **Model:** Orchestrator (Neon) · **Covers:** `REV-4`
- **Scope:**
  - Upgrade `src/core/data/RecipeSearchIndex.{h,cpp}`: multi-token AND search, explicit field prefixes (`in:`, `out:`, `m:`, `cat:`, `setup:`), precomputed machine/category posting lists, static evaluation of `recipe_picker` tabs/filters/sorts/meta.
  - Replace the 3-column popup in `FactoryNodeEditor.cpp` with the GameData-driven Canvas Popup: left vertical scrollable Machine/Category rail (icons + names + live match counts, auto-hiding 0-match entries while searching), filter & sort bar, strictly Per-Craft rich clipped rows (`ImGuiListClipper`), full keyboard navigation (`Up`/`Down`/`Enter`/`Tab`/`Esc`), and `Space` trigger.
  - Wire existing `ChangeRecipeCommand` (`UndoRedoSystem.h:298`) so invoking "Change Recipe..." on an existing node opens the picker in replace mode.
- **Tests:** Headless unit tests in `tests/test_lazy_icons.cpp` (or new `tests/test_recipe_picker.cpp`) verifying multi-token & field-prefixed search, machine tab counts, custom filters/sorts, `ChangeRecipeCommand` integration, and `< 5 ms` filter timing on the synthetic 50k package.
- **Manual checks:** Verify on GTNH & Satisfactory packs (150-machine rail scrolling, 0-match hiding, keyboard-only placement, pin-drag auto-filter, in-place recipe swap preserving matching wires).

#### Task 6.3 — Inline Math Expressions, Machine-Count Constraints & Node Mute (`feat/math-inputs-machine-constraints`)
- **Model:** Orchestrator (Neon) · **Covers:** `ADD-4`, `ADD-5`
- **Scope:**
  - Bundle `JetBrainsMono-Regular.ttf` + `JetBrainsMono-Italic.ttf` (with OFL license) under `data/assets/fonts/mono/` and add `FontRegistry` helpers (`uiFont`, `mathFont`, `mathItalicFont`).
  - Add `evalUserMathExpr()` in `src/core/expr/` + reusable `MathInput` ImGui helper (italic display while editing, live `= <result>` preview, `Enter` evaluation, formula recall on re-edit, SI suffix support on rate-invariant SI resources).
  - Add `Node::machine_constraint`, `machine_constraint_mode`, `machine_constraint_expr`, `Node::muted`, `Port::constraint_expr`, `Node::param_exprs`, and `FactoryGraph::global_exprs`; wire LP-linear machine-count constraints and muted-node exclusion into `FactorySolver` (updating `docs/solver.md` per Hard Rule 3!).
  - Add `SetNodeMachineConstraintCommand` and `ToggleNodeMutedCommand`, keyboard shortcut `M`, and wire `MathInput` across pin constraints, machine constraints, numeric/int params, and project globals.
- **Tests:** Headless tests for `evalUserMathExpr` (valid math, precedence, functions, SI units, error cases), `FactorySolver` machine-count `LIMIT`/`TARGET`/`PUSH` + bottleneck saturation + muted node zeroing & inactive wires, undo/redo symmetry, and `.fpp` round-trip of stored expressions & muted flags.
- **Manual checks:** Type `144*16` in pin constraint / machine count / clock speed → observe italic font + live preview → press `Enter` → click back to verify italic `144*16` recall; press `M` on selected nodes to verify A/B toggling without losing wires.

#### Task 6.4 — Clean VS Code Dockable Workbench, Scoped Totals & Custom GameData Panels (`feat/workbench-layout`)
- **Model:** Orchestrator (Neon) · **Covers:** `REM-1`, `REM-2`, `REV-1`, `REV-2`, `REV-3`, `REV-9`, `ADD-1`, `ADD-2`
- **Scope:**
  - Implement VS Code Dark+/Light+ ImGui theme tokens, switch default UI font to `NotoSans-Regular.ttf`, render tabular numbers in `mathFont()`, add `ImDrawList` vector icons.
  - Delete hardcoded `##EditorSidePanel`; promote to separate dockable ImGui panels following the active tab: **Inspector** (single + multi-node bulk edit, machine combo + star preferred toggle, Change Recipe button, machine constraint + mute), **Totals & Balance** (Scope switcher `Project` / `Subgraph` slot / `Selection`, Metrics Summary, Resource I/O Balance, and GameData-driven `group_breakdown` with grayed exact + rounded counts, rich hover metric/param/node summary, and click-to-select), **Project Globals**, **Problems** (bottom dockable, click-to-focus), **Graph Explorer** (`Ctrl+F` search & jump), and standalone GameData `panels[]`.
  - Add thin **Status Bar**, subgraph-ready **Breadcrumb Bar** slot, `View` menu panel toggles, deterministic `Reset Window Layout`, `Ctrl+D` duplicate, `Shift+F` Fit Selection, `Ctrl+0` Reset Zoom, and `Help > Keyboard Shortcuts` (`?`) modal.
- **Tests:** Headless unit tests for scoped Resource I/O Balance computation, `group_breakdown` aggregation (`sum_ceil` vs `ceil_sum`, multi-key `group_by`, group hover metric totals), bulk-edit `CompositeCommand` undo/redo, and Problems collector; update `tests/test_application.cpp` for new dockable shell lifecycle.
- **Manual checks:** Drag/dock/undock panels, reset layout, test Dark & Light themes, verify multi-selection bulk parameter edit, verify GTNH `group_by: [machine, voltage_tier]` breakdown + hover tooltip, click Problems rows to verify camera jump.

#### Task 6.5 — Node Card Redesign, Dynamic Tier Icons, Opaque-Safe Pins & Compatible-Pin Dimming (`feat/node-visuals`)
- **Model:** Orchestrator (Neon) · **Covers:** `REM-3`, `REV-5`, `ADD-6`
- **Scope:**
  - Implement dynamic `icon_param` resolution in `IconCache` (`machines/<id>_<opt>.png` → fallback `machines/<id>.png`) + corner `icon_badge` rendering.
  - Redesign `FactoryNodeEditor::drawNodes()`: remove flow numbers from inside node pins, add compact header strip, render GameData `node_view` + user **View Density** (`Minimal` / `Default` / `Detailed`), clickable machine count with constraint glyph, and muted card visuals.
  - Replace behind-icon `AddRectFilled` with **opaque-icon-safe outer sockets + 2 px outer accent strips + framed icon slots**; replace `[P]`/`[T]`/`[L]`/`[!*]` with `ImDrawList` **vector constraint glyphs** + bottlenecked saturation bars; draw **floating outside rates** beside unconnected pins, floating amber `+excess` outside wired outputs, and bottlenecked wired targets (auto-hidden below `zoom < 0.45`).
  - Expose `ed::GetActiveCreatePin()` and implement **Compatible-Pin Dimming** during wire dragging (`ADD-6`).
- **Tests:** Headless unit tests for `IconSourceResolver` / `IconCache` `icon_param` fallback resolution, `node_view` evaluation, and compatible-pin predicate logic.
- **Manual checks:** Verify GTNH opaque icons (all 3 pin states clearly visible), switching `voltage_tier` updates machine icon/badge live, changing targets never resizes node width, dragging an `Oxygen` wire dims all non-`Oxygen` pins, zoom out `< 0.45` cleanly hides floating outside labels.

#### Task 6.6 — App-Owned Node State (`feat/ne-owned-state`)
- **Model:** Opus or Neon (High) · **Covers:** `REV-6`, `REM-6` *(node state portion)*
- **Scope:**
  - Add GUI-free `Vec2 position, size` to `src/core/graph/Node.h`; serialize `pos` in `FactoryGraph::serialize()`.
  - Modify `external/imgui-node-editor` so `BeginNode(id, pos)` reads app position, `EndNode(&size)` writes measured size back, `DragAction` exposes live dragged node deltas without storing `NodeSettings`, and `GetViewState`/`SetViewState` expose camera scroll/zoom directly. Replace `FindItemInLinear` in `FindNode()` with $O(1)$ lookup.
  - Update `ProjectIo` to save/load camera JSON directly via `nlohmann::json` (bump `ProjectIO::kFormatVersion` to `2`).
  - Remove `ed::GetNodePosition`/`SetNodePosition` from `UndoRedoSystem.cpp` and `CopyBuffer.h` so `MoveNodeCommand`, `AddNodeCommand`, `RemoveNodeCommand`, and `PasteCommand` operate purely on `Node::position`. Update quadtree rebuilds to read `Node::position`/`size` directly.
- **Tests:** Add headless tests in `tests/test_undo_redo_system.cpp` and `tests/test_golden.cpp` verifying `MoveNodeCommand`, `AddNodeCommand`, `PasteCommand`, and `.fpp` v2 position round-trip without any GLFW/ImGui context; verify v1 `.fpp` files fail with a clear version error.
- **Manual checks:** Drag single & multi-selected nodes, undo/redo moves, copy/paste across tabs, save/reopen verifying exact node positions & camera framing.

#### Task 6.7 — Link Waypoints, Render Styles & Connection Flow Labels (`feat/ne-waypoints`)
- **Model:** Orchestrator (Neon) · **Covers:** `ADD-7`, `ADD-8`
- **Scope:**
  - Add `std::vector<Vec2> waypoints` to `src/core/graph/Connection.h`, serialize in `FactoryGraph`, copy/offset in `CopyBuffer`/`PasteCommand`, and add undoable `Add`/`Move`/`Remove`/`ClearWaypointCommand` + co-translation when dragging both endpoint nodes.
  - Extend `imgui-node-editor` `Link` with multi-segment geometry for **`Bezier`** (smooth C¹ curve through waypoints), **`Straight`** (polyline + stubs), and **`RightAngle`** (orthogonal routed with rounded corners), including point & marquee `TestHit`, `GetBounds`, and interactive waypoint insert (double-click/context menu), drag, and delete (`Delete`/double-click/context menu).
  - Add `AppSettings::linkStyle` + Status Bar switcher.
  - Render crisp **Connection Flow Labels** on wire midpoints/longest segments (`mathFont()`), auto-hidden below `zoom < 0.45` or when screen wire length `< 48 px` (unless hovered).
- **Tests:** Headless unit tests for waypoint serialization, undo/redo commands, co-translation, and pure geometry helpers (multi-segment Bezier/Straight/RightAngle bounds, midpoint calculation, and point/rect hit-testing).
- **Manual checks:** Insert, drag, undo/redo, and delete waypoints across all 3 link styles; verify flow labels stay legible on crossings and disappear smoothly when zooming out.

#### Task 6.8 — Snapping, Viewport Link Culling & `showFlow` LOD (`feat/ne-flow-lod`)
- **Model:** Orchestrator (Neon) · **Covers:** `REM-8`, `REV-7`, `REV-8`
- **Scope:**
  - Add `snapToGrid` (default `false`) and `gridSnapSize` (default `16.0f`) to `AppSettings`, Settings UI, Status Bar, and `ed::Config`; replace hardcoded pin-pivot snapping in `DragAction` with clean top-left/waypoint grid snap inverted by `Alt`.
  - Skip background grid draw loop in `imgui_node_editor.cpp` when `showGrid == false`.
  - Fix all 4 `showFlow` bottlenecks in `FlowAnimationController` / `FlowAnimation` ($O(1)$ map lookup, real cleanup/pooling in `Release()`, $O(M)$ monotonic `SamplePath()`, zoom-adaptive LOD at `< 0.35` and `< 0.15`).
  - Viewport-cull links in `FactoryNodeEditor::drawConnections()` and `showFlow()` against `viewRect` using endpoint + waypoint AABBs.
- **Tests:** Automated 1,000-node / 2,000-link stress benchmark test measuring `showFlow` activation & frame update cost (and asserting 0 leaked animations post-expiry); unit tests for snap-invert math and link AABB culling with waypoints.
- **Manual checks:** Trigger `Z` (`Show Flow`) on a 1,000+ node graph at `1.0×`, `0.3×`, and `0.1×` zoom — confirm smooth FPS; verify free dragging by default and `Alt`-held snapping.

#### Task 6.9 — `imgui-node-editor` Pruning & `stb_image` Relocation (`refactor/ne-prune`)
- **Model:** Hydrogen (High) · **Covers:** `REM-4`, `REM-5`, `REM-6` *(final cleanup)*, `REM-7`
- **Scope:**
  - Remove Groups, `SizeAction`, `HintBuilder`, `ShortcutAction`, `Config` persistence hooks, `NodeSettings`, and `crude_json.{h,cpp}` + `.natvis` from `external/imgui-node-editor/`.
  - Relocate `stb_image.h` to `external/stb/stb_image.h`, update `src/common/TextureUtils.cpp:6`, and delete `external/imgui-node-editor/{examples,docs,.github,misc,external}`.
  - Clean `CMakeLists.txt` if needed; report net line-count reduction (`git diff --stat`).
- **Tests:** Full clean build (zero new warnings) and 100% `ctest` pass; verify `Space` and `Ctrl+D` are never swallowed on canvas.

#### Follow-On Dedicated Milestone (Post-Step 6, Pre-Step 7) — Subgraphs (`design/subgraphs` → `feat/subgraphs`)
- **Model:** Neon (`XHigh`) for `docs/design/subgraphs.md`, then Orchestrator (Neon) for implementation · **Covers:** `ADD-9`
- **Scope:** Dedicated schema/solver/UI spec followed by hierarchical Subgraph nodes, Flattened Global LP pass-through solving with golden tests, Breadcrumb bar navigation, `Ctrl+G` Collapse/Expand Selection, Graph Explorer hierarchy tree, and `Current Subgraph` Totals scope.
