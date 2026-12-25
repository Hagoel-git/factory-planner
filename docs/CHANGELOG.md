# Changelog

This document holds the user-facing changelog that is also used in release notes.

## Unreleased

### Added
- **Production Generator (`View → Generator`):** Added an OR-Tools LP + discrete MILP (`SCIP`/`CBC`) production-line synthesizer and dockable per-tab **Generator** workbench panel supporting GameData v4 packs up to 50k–200k+ recipes (via lazy cached catalog incidence indexing, bidirectional cone pruning, and off-thread generation with atomic cancellation). Configure desired outputs and available inputs with formula-aware `MathInput` fields (**Auto Raw Resources** on by default with optional caps/`0`-disables, prioritized ready intermediate inputs, or strict listed-only whitelist mode), choose objective presets (**Minimize Raw Inputs**, discrete built-machine **Minimize Machines**, discrete **Minimize Nodes**, pack linear metrics such as **Power**/**EU/t**, **Minimize Byproducts**, or **Custom Weights** with automatic fluid/item scale normalization), tune the **Simplicity Tolerance** slider (default `5%`, `0%–25%`, with power-user MILP overrides under **Advanced Weights & Solver** and 1-click **Reset Solver Defaults**) to trade a bounded primary-cost slack for cleaner, fewer-node factories, automatically right-size under-utilized (`< 1` machine) recipes to smaller proportional-stoichiometry compatible machines closest to `1.0` utilization (when not minimizing effective machine count or violating metric caps), apply pack **Recipe Picker Filters** and **Node Parameter Defaults**, inspect generated chains in an interactive pan/zoom **Preview Graph** (WYSIWYG-verified against the main solver and arranged via Auto-Layout, with honest **`R recipes · B built (E eff.)`** status readouts, direct click/Shift+Click node blacklisting, inline `[Undo]` banner, alternate-recipe browser, and input cap/disable popovers), review **Summary** BOM/I/O/metrics (with 1-click machine **Disable** and input **Cap**/**Disable** actions) and the reverse-chronological **Blacklist (N)** tab (`+ Disable Machine...` search picker, `Restore`, `Undo Last`, `Clear All`), resolve infeasible setups via 3-tier diagnostics with 1-click fix buttons, and place generated lines as a single undoable action either wrapped inside a smart-named **Subgraph Card** or flat on the active canvas (immediately in free space or interactively via translucent **Stamp with Cursor** ghost placement with `Shift+Click` multi-stamp and `Esc`/right-click cancel).
- **Auto-Arrange Layout (`Ctrl+L` / `Ctrl+Shift+L`):** Added deterministic, layered Sugiyama-style auto-layout via **Edit → Auto-Arrange Selection** (`Ctrl+L`, requires 2+ selected items), **Edit → Auto-Arrange Whole Canvas** (`Ctrl+Shift+L`), and selection context menus. Handles production cycles and self-loops (keeping constrained primary inputs on the left without forcing unconstrained makeup reagent loops to the far left, while preserving main forward flow direction), minimizes edge span via Network Simplex while pinning Subgraph Boundary Portals to left/right borders and keeping virtual Import/Export terminals adjacent to their connected nodes, reduces port-level wire crossings, aligns straight single-wire chains pin-to-pin using real density-aware card sizes and outside label gutters, widens column spacing adaptively for tall columns and steep vertical wire spans, routes feedback loops through open interior corridors when available, generates style-aware waypoints (skipping redundant waypoints on unobstructed Bezier curves while keeping clean corridor/channel tracks for Straight and Right-Angle routing, feedback return loops, and self-loops), respects Snap to Grid, offers a configurable **Settings → Editor → Auto-Layout → Spacing Preset** (`Compact` / `Standard` / `Spacious`), and commits every move and waypoint update as a single undoable action.

### Changed
- **Fast Incremental Solver Setup & Linear Graph Evaluation:** Eliminated quadratic $O(N \cdot E)$ full-graph wire scans and $O(N \cdot G)$ redundant project-global re-evaluations during full graph evaluation and bulk paste/undo, switched per-node edits, mutes, and connection restores to $O(1)$/incident-wire updates, replaced $O(E \cdot C)$ linear component scanning in `FactorySolver::partitionComponents()` with $O(1)$ node-to-component indexing, and added dirty-node tracking so solving only evaluates modified or un-evaluated nodes instead of re-evaluating the entire factory on every edit.
- **Extended Overview Zoom-Out (4%) & Zoom-Adaptive Canvas LOD:** Extended scroll-wheel zoom-out smoothly down to `4%` visual scale so large 200–500+ node factories fit cleanly on screen, cached per-node evaluated views, resolved icons, layouts, and pin anchors across static, pan, zoom, and drag frames, and added zoom-adaptive Level of Detail (skipping outside pin pills and connection label formatting below `45%`, omitting unreadable interactive card body parameter widgets below `35%`, rendering lightweight silhouette cards for recipe nodes, virtual terminals, Subgraph Cards, and Boundary Portals below `22%` with card icons omitted below `12%`, and simplifying wire tessellation below `20%`) while preserving exact pin socket anchors and hover/selection/drag behavior.
- **Pin-Proximate Connection Flow Labels & Tighter Bezier Loop Curves:** Connection flow-rate pills now anchor close to their owning node pin (near the output pin by default, near the input pin on fan-out splitter branches, and alternating ends on parallel multi-wires) while sliding clear of endpoint node cards and waypoint handles instead of floating in mid-channel wire crossings, and Bezier waypoint curves cap perpendicular corner overshoot so long feedback loops stay compact and smooth.

### Fixed
- **Status Bar Zoom Percentage:** Fixed the bottom Status Bar displaying the inverted zoom factor (e.g. `1000%` when zoomed out to `10%`) so it now shows the true visual zoom percentage (`4%`–`800%`).
- **Large Subgraph Selection Performance:** Fixed severe FPS drops when selecting large subgraphs by grouping Inspector **Boundary Ports** into collapsible per-resource sections (auto-collapsed with scrollable `ImGuiListClipper` virtualization on large subgraphs) and caching the expanded selected node count used by the **Totals & Balance** scope bar and multi-selection **Inspector**.

## v0.13-alpha 2026-Dec-20

### Added
- **Asynchronous Project Loading & Shared Pack Cache:** Opening, creating, reopening, or restoring `.fpp` projects now runs off the UI thread while immediately opening a dockable placeholder tab (`<name> (Loading...)`) with live stage progress, spinner, progress bar, and **Cancel** button (or tab `×`), swapping seamlessly into the loaded graph in the exact same dock tab slot without freezing other tabs. Multiple tabs using the same game-data pack share a single cached `GameData` and `RecipeSearchIndex` (deduplicating concurrent loads during multi-tab session restore and freeing pack RAM automatically when the last tab closes; quitting mid-load preserves pending tabs in the saved session).
- **Notification Center, Progress Toasts & Status Bar Activity Indicator:** Reworked notifications into VS Code-style bottom-right toasts (capped stack of 4 with hover-to-pause, semantic accent strips and vector icons, tag-based deduplication, optional action buttons, and determinate/indeterminate progress bars) paired with a Status Bar live background-activity spinner and notification bell with unread badge that toggles a Notification Center popover (active tasks, scrollable session history with relative timestamps, per-item dismiss, and Clear All), plus immediate idle frame wakeup when notifications update.
- **Game Data Pack Migration (`File → Migrate / Switch Game Data...` & Status Bar):** Migrate open `.fpp` projects to another game data pack version (e.g. `GTNH 2.9.2` → `2.9.3`) with an asynchronous **Analyze / Preview** dry-run impact report (inline progress, **Cancel Analysis**, shared pack cache reuse, showing `id_aliases` resolutions, uniquely remapped reordered recipe ports, machine fallbacks, unresolved nodes, broken/inactive wires, and preserved unknown parameters/globals), opt-in cross-`game.id` switching, safe in-place migration with autosave suspended until the first explicit save, optional automatic `<name>.<old_ver>.fpp.bak` backup creation before overwriting, and a **Migrate & Save Copy...** option.
- **Replace Recipe on Existing & Unresolved Nodes:** Added **Replace Recipe...** in the **Inspector** and Node Context Menu (for both normal and `UNRESOLVED` recipe nodes), reusing the full Recipe Picker while preserving matching input/output ports, connected wires (inferring port resources from connected peers on unresolved nodes), constraints, custom node names, and compatible parameters with full Undo/Redo support.
- **Solver-Transparent Subgraphs:** Organize complex factories into arbitrarily nested subgraphs with zero effect on LP solver results. Group selections silently with smart auto-naming (`Ctrl+G`), ungroup (`Ctrl+Shift+G`), create empty subgraphs, move items between subgraphs (`Move to Subgraph...` / `Move to Parent`), delete subgraphs atomically (`Delete`), copy/cut/paste/duplicate nested subgraphs recursively (preserving internal wires, crossing waypoints, and `Ctrl+Shift+V` external connections), and mute entire subgraphs (`M`, inherited by descendants while preserving individual inner mute states and baking mute on ungroup). Subgraph Cards display rolled-up health badges, auto-inferred or user-overridden icons and 8-color theme-adaptive accents, grouped proxy pins (crossing wires, optional unwired ports with a `Hide unwired pins` toggle, and connected internal Import/Export virtual terminals exposed by default as replaceable stub pins with per-terminal `Local only` opt-out and automatic plug-in wire replacement — including Subgraph-to-Subgraph stub-pair replacement — plus one-click `Promote Terminals to Parent`, `Unplug Internal Terminals`, and `Detach to Local Import/Export` portal conversions), bundled parallel crossing links with per-canvas waypoints and per-wire context menus, smart card-body/proxy-pin wiring with a keyboard-navigable **Port Chooser** popup, 1:1/1:N proxy pin constraint popovers, and draggable inside-subgraph **Boundary Portal Cards**. Navigate effortlessly via `E`/`Enter`/double-click (step in / jump to portal peer), `Q`/`Backspace`/`Alt+Up` (step out), `Mouse4`/`Mouse5` (`Alt+Left`/`Alt+Right`) Back/Forward history, per-subgraph saved cameras with first-entry auto-fit, and clickable bottom **Status Bar** breadcrumbs with overflow dropdown and inherited `[MUTED]` pill. Fully integrated with the **Inspector** (rename via `F2`, color/icon pickers, Boundary Ports table, collapsible **Inner Nodes Bulk Edit**, multi-select recursive BulkEdit expansion, Boundary Portal Inspector, and parent-muted inner node banners), **Totals & Balance** (`Subgraph` scope and recursive `Selection` expansion), hierarchical **Graph Explorer** with cross-scope search and jump, **Problems** subgraph path prefixes and cross-scope **Go to Cause**, and additive `.fpp` v2 persistence.
- **Configurable Grid Snapping (`Alt` Toggle):** Grid snapping is now off by default for free placement and configurable under **Settings → Editor → Grid Snapping** (on/off toggle, `4–128 px` snap size, and `Alt` modifier mode: **Tap to Toggle** default or **Hold to Invert**), with quick toggles in the bottom **Status Bar** (`Snap: Off` / `Snap: 16px`) and **View → Snap to Grid**. Tapping `Alt` cleanly on the canvas toggles snapping without interfering with `Alt+Click` link deletion or `Alt+Drag` link marquee, and dragging nodes or link waypoints snaps cleanly to the grid without legacy pin-pivot alignment stickiness.
- **Virtual Resource Source (Import) & Resource Sink (Export) Terminals:** Hold `Shift` while dragging from any pin onto empty canvas (or choose **Create Connected Import / Export** in the Pin Context Menu) to spawn a compact, wired resource terminal (double-click the card, right-click its pin, or use the **Inspector** to set a rate constraint). Terminals integrate natively with the LP solver (zero machine weight so limited imports are prioritized before real extraction machines, positively constrained `Auto` exports pull as `TARGET` alongside main products, unconstrained sinks absorb byproduct surplus cleanly, and muting matches deletion), report in **Resource I/O Balance** without inflating machine counts or metrics, and persist in `.fpp` v2 with full undo/redo, copy/paste, Inspector, and Graph Explorer support.
- **Bottleneck Root-Cause Attribution & Active Cap Highlighting:** Bottlenecked port and machine-count goals now identify the exact binding cause (`Limited by <Node> (<Port/Machines>)`, `no-overflow` constraint, or `closed-cycle starvation`) from the LP solver basis. Causes appear in tooltips, pin/machine constraint popovers, the **Inspector**, and **Problems** rows with a clickable **Go to Cause** jump button; hovering any bottlenecked goal highlights its binding cap pins/machines on the canvas in amber (`#E5A93C`).
- **Compatible-Pin Dimming:** Dragging a wire from any pin keeps compatible opposite-direction pins at full opacity with a glowing socket ring, dims incompatible pins (`25%`), and softly dims nodes with no compatible pins (`55%`).
- **Link Waypoints, Render Styles & Connection Flow Labels:** Added interactive per-link waypoints and draggable flow labels — drag any connection flow label pill directly to bend and route a wire through it, double-click a link segment or use **Add Waypoint Here** in the Link Context Menu to insert extra waypoints, drag handles or the label pill to reposition, and double-click, press `Delete` while selected, or use the context menu to remove waypoints (**Clear All Waypoints**, full `.fpp` v2 persistence, copy/paste translation, undo/redo, and automatic co-translation when dragging both endpoint nodes together). Added three wire render styles (**Bezier** smooth $C^1$ curves through waypoints, **Straight** polylines with pin stubs and subtle corner rounding, and **Right-Angle** orthogonal routing with rounded 90° corners), live-switchable from **Settings → Appearance**, **View → Link Style**, and the bottom **Status Bar**. Connection flow labels render on a dedicated canvas draw channel above wires and below nodes with fan-out splitter and parallel-wire staggering (when unrouted), automatic hiding when zoomed out (`< 45%`) or on short screen wires (`< 24 px`), and hover tooltips showing full resource name and flow rate at any zoom level.
- **Scoped Totals, Resource I/O Balance & GameData Custom Panels:** Upgraded **Totals & Balance** with a **Project** / **Subgraph** / **Selection (N)** scope switcher, generation-cached **Metrics Summary**, **Resource I/O Balance** (Inputs/Imports, Outputs/Exports, and amber-highlighted Excess byproducts with click-to-select and double-click-to-fit), and flexible **Machine / Group Breakdown** (supporting multi-key `group_by` such as `machine + voltage_tier`, dynamic icons & colored tier badges, `sum_ceil` vs. `ceil_sum` count rounding, muted exact + rounded counts, optional inline metrics, and cached hover tooltips summarizing all group metrics, shared parameters, and contributing nodes). Added declarative `totals_sections`, standalone dockable `panels[]` registered in the `View` menu (persisted across sessions with stable pack-namespaced dock IDs), global-driven `visible_if` expressions (`game.*`, `global.*`) for panels and sections, `"param.<id>"` columns in `node_list` blocks, cross-profile safe `PanelNodeFilter` expressions, and `V-UI-5` validation.
- **Dockable Workbench Shell:** Added standalone dockable **Inspector** (with machine selector, preferred-machine star toggle, machine-count constraints, mute toggle, schema parameters, node metrics, and single-undo multi-node bulk editing), **Totals & Balance**, **Project Globals**, **Graph Explorer** (`Ctrl+F` live search and jump-to-node), and **Problems** (errors, warnings, invalid formulas, and bottlenecks with click-to-focus) panels that follow the active project tab, plus `View` menu panel toggles (persisted across sessions) and deterministic **Window → Reset Window Layout**.
- **Status Bar:** Added a bottom Status Bar showing the active game pack, subgraph breadcrumb scope, clickable solver status/time/problems toggle (toggling the **Problems** panel open/closed with active highlight), selection count, undoable project **Rate Unit** and **Precision** selectors, and view controls (**Node Density**, **Grid** toggle, and clickable **Zoom %** reset).
- **Workbench shortcuts & pin quick-edit:** Added **Duplicate** (`Ctrl+D`), **Fit Selection** (`Shift+F`), **Reset Zoom** (`Ctrl+0`), **Find Node** (`Ctrl+F`), a **Help → Keyboard Shortcuts** (`Ctrl+/`) modal, and double-clicking any pin to open its rate constraint popover.
- **Inline math expressions (formula as source of truth):** Pin constraints, machine-count constraints, numeric/integer node parameters, and project globals now accept arithmetic expressions (e.g. `144*16`, `100/3`, `min(10, 20)`, `2 * 512 kW`), displaying a live evaluated preview while editing in italic monospace (`JetBrainsMono-Italic`) and a subtle `fx` indicator when unfocused. Formulas are stored as the single source of truth in `.fpp` v2 projects and undo history, safely rewrite across project rate-unit switches (e.g. `(144*16)/60`) so pressing `Enter` never silently rescales by 60×, and preserve invalid hand-edited formulas with diagnostics.
- **Node machine-count constraints:** Right-click or double-click a node's machine count on the card body to open the **Machine Constraint Popover** (matching pin constraint UX, with hover highlight and tooltip hint), or set explicit `Auto`, `Limit`, `Target`, or `Push` modes in the **Inspector** or Node Context Menu, with full LP solver integration (including bottleneck saturation badges) and undo/redo support.
- **Node Mute (`M`):** Toggle selected nodes on or off with `M` (or via the Node Context Menu, `Edit` menu, or Inspector) to temporarily exclude them from solving and totals while keeping their wires (dimmed), parameters, and constraints intact.
- **Tabular monospace math typography:** Bundled `JetBrains Mono` Regular and Italic (`data/assets/fonts/mono/`) for crisp tabular numbers across rates, machine counts, metrics, and active formula inputs.
- **GameData v4 UI schema extensions, `id_aliases` & `gamedata_tool` support:** Added declarative `icon_param`, multi-corner `icon_badge` arrays (with `visible_if`, `icon_only`, and tooltips), standalone `"ui_icons"` (`icons/ui/<id>.png`), option `badge_color`/`badge_label`, `resource_kinds.<kind>.color`, `Profile::node_view` (with partial inheritance across `extends` and `icon`/`color`/`tooltip` on `header_badges`), `recipe_picker` (tabs, filters, row metadata, and custom sorts), and top-level `"id_aliases"` migration maps, with `V-UI-1..4` validation rules and local base-icon fallback before cross-pack fallback. Extended `gamedata_tool` with fast metadata-only loading for `check-icons`/`pack-icons`/`prune-icons`, `eval --cases` `expect.icon`/`expect.node_view` assertions, `stats` UI/variant coverage reporting, and updated embedded `guide reference`.

### Changed
- **Viewport Link Culling & `showFlow` Performance / Zoom LOD:** Connections and **Show Flow** (`Z`) are now viewport-culled using cached endpoint + waypoint bounding boxes so only visible links are submitted and animated, and `showFlow` renders with zoom-adaptive level of detail (12-segment markers at `≥ 75%` zoom, 6-segment screen-bounded markers at `35%–75%`, wire glow only at `15%–35%`, and skipped below `15%`) backed by $O(1)$ animation indexing, zero-copy $O(M)$ path sampling, and automatic pooling after `FlowDuration` with zero leaked animations.
- **Redesigned Node Cards, View Density & Opaque-Icon-Safe Pin Visuals:** Replaced legacy flow-cluttered node cards with deterministic layout cards (`44×44` machine icons, `22×22` resource icons, `176 px` Default width, and a slim `20 px` single-line header whose dimensions never shift across parameter/badge edits) driven by **Node Density** (`Minimal` / `Default` / `Detailed`), GameData `node_view` (`header_badges` with progressive compacting and `+N` overflow tooltip pills, plus body `rows`), dynamic `icon_param` variants, and corner `icon_badge` overlays. Stripped redundant flow numbers from inside node pins and replaced behind-icon fills and `[T]`/`[L]`/`[P]` ASCII badges with colorblind-safe outer edge sockets (hollow diamond, hollow circle, double-ring circle, filled circle), `2 px` outer status accent strips, `1.5 px` framed icon slots, vector constraint glyphs, and a dedicated canvas overlay channel rendering floating outside rate pills (unconnected pins, amber `+excess`, and bottlenecked `actual / target` with saturation progress bars, auto-hidden below `45%` zoom).
- **VS Code Dark+ / Light+ themes, HiDPI scaling & vector chrome:** Replaced legacy ImGui color presets with centralized VS Code Dark+ and Light+ themes, enabled native HiDPI monitor content scaling with live scale-change updates, switched the default UI font to `NotoSans-Regular.ttf`, rendered numeric readouts in tabular `JetBrains Mono`, and replaced ASCII/Unicode chrome glyphs (such as `"P"` and `"X"` buttons) with vector icons.
- **Panel-aware keyboard shortcuts:** Split shortcuts into global, active-project (`Ctrl+S`, `Ctrl+Shift+S`, `Ctrl+W`, `Ctrl+F`, `Ctrl+Z`, `Ctrl+Y`/`Ctrl+Shift+Z`), and canvas-only scopes so undo, redo, save, and search work inside dockable panels without interfering with text inputs.
- **GTNH-grade Recipe Picker:** Replaced the 3-column icon-only popup with a resizable GameData-driven Canvas Popup featuring a collapsible vertical Machine/Category/Custom tab rail with live match counts (auto-hiding 0-match tabs while filtering), multi-token AND and field-prefixed search (`in:`, `out:`, `m:`, `cat:`, `setup:`), quick-scope chips, pack-defined filters and sorts, automatic **Quantity** descending sorting when dragging from a resource pin (ranking highest-yield producers or largest consumers first while preserving non-context sort preferences), strictly Per-Craft I/O amounts/chances/setup chips, compatible machine icons (placing nodes with the currently selected machine tab or unique `m:` machine filter match), craft time, visible-row metadata badges, and keyboard navigation (`Up`/`Down`/`PageUp`/`PageDown`/`Tab`/`Shift+Tab`/`Enter`/`Esc`).
- **Deterministic Game-Pack Discovery:** `scanForGameData()` now sorts discovered packs deterministically by game name, ID, and newest natural version first (improving New Project listing, version fallback, and icon fallback consistency).
- **Higher-Resolution Pack Icons (`V-ICON-1`):** Raised the `gamedata_tool` maximum square PNG icon dimension from `64×64` to `128×128`, enabling crisp `128×128` machine icons alongside compact `64×64` resource/option/UI icons.
- **Project format v2:** Bumped `.fpp` `format_version` from `1` to `2` to store node positions directly on graph nodes and camera scroll/zoom as clean JSON (replacing legacy `editor_settings`); older v1 `.fpp` files are now rejected with a version error.

### Removed
- Removed the hardcoded per-tab `Summary & Inspector` side panel in favor of the dockable workbench panels.
- Removed the redundant **Show Resource Names in Node Editor** toggle from **Settings → Appearance** (now controlled by **Node Density → Detailed**).

### Fixed
- **Crisp Canvas Fonts at Close Zoom:** Dynamic font rasterizer density now scales in quantized steps (`1.5×`–`8×`) with the node-editor canvas zoom level (for both active and explicitly drawn fonts, restoring base density during popups/tooltips), eliminating blurry or pixelated text when zoomed in.
- **Phantom Numerical Flow into Suboptimal Parallel Branches:** Fixed tiny residual flow (e.g. `~1e-8/s` or `~0.03 W`) leaking into unused, strictly less-efficient parallel branches when combining a `PUSH` supply with a bottlenecked downstream `TARGET`, by pinning strictly suboptimal zero-flow branches on Stage 1's optimal face via reduced-cost zero-fixing (while keeping equal-efficiency branches balanced in Stage 4).
- **Recipe Picker `extra_ports` Lookup & Display:** Dragging from a resource pin, searching with `in:`/`out:` or general queries, sorting by pin-context quantity, and rendering recipe picker row port chips now include active profile `extra_ports` (such as fuel and nuclear generators emitting `power` when `power_mode` is `resource` or `both`, or burner fuel inputs), automatically selecting a compatible machine that exposes the matching extra port when placing multi-machine recipes.
- **Icon Pack Hot-Reload:** Repacking or replacing a game pack's `icons.pak` while the app is open now automatically invalidates cached pak readers and stale textures when opening/reloading projects or clicking **Settings → Appearance → Icons → Rescan**.
- **Hide Inactive Summary Metrics:** Disabled or unused `sum`-aggregated metrics (0 contributing nodes, such as GTNH Pollution when turned off or unused Computation) are now omitted from Subgraph Cards, Totals `metrics_summary` blocks, and Machine Breakdown hover tooltips until at least one active node contributes.
- **GameData v4 Member Attributes (`V-ATTR-2`):** Allowed built-in function names (such as `count`, `min`, `max`, and `sum`) as member attributes on options, recipes, machines, ports, resources, and `game.attrs` (e.g. `param.somersloops.count`), while continuing to reject built-in entity fields, lexer keywords (`true`/`false`), and reserved `let` names.
- Fixed middle-clicking on a node or link unintentionally selecting it (or deleting a link when holding `Alt`) instead of restricting selection clicks to the configured select mouse button.

## v0.12.1-alpha 2026-Nov-30

### Fixed
- Fixed Linux release binaries failing to locate bundled shared libraries via $ORIGIN/lib

## v0.12-alpha 2026-Nov-29

### Added
- **GameData v4 engine & dynamic UI:** Replaced the static game-data format with the formula-driven GameData v4 schema supporting schema-defined node parameters (`Number`, `Int`, `Bool`, `Enum`, `ResourceChoice`, `Slots` with option icons and tooltips), **Project Globals** (with global-driven recipe/machine visibility), post-solve node & graph metrics (including `split_sign` `+`/`-`/`Net` breakdowns), node evaluation status borders/badges/tooltips (`WARNING`, `BLOCKED`, `ERROR`, `UNRESOLVED`), recipe setup items, and connection state coloring (`INVALID`, `INACTIVE`).
- **New official game packs:** Bundled validated GameData v4 packs for **Factorio (`2.1.25`)**, **Mindustry (`160.8`)**, **Minecraft: GregTech New Horizons (`2.9.2`)**, and **Satisfactory (`1.2.4.0`)** from `factory-planner-packs`.
- **Summary & Inspector side panel:** Added a collapsible side panel with **Graph Totals**, **Node Properties**, **Project Globals** (with undoable **Reset to Defaults**), a project **Rate Unit** selector (`/tick`, `/s`, `/min`, `/h`), and a per-project **Precision** selector (`Auto`, `0–4` decimals, saved in `.fpp` and undoable).
- **Automatic SI unit scaling:** Power/energy metrics and rate-invariant resources automatically scale across SI prefixes (`W`–`TW`, `J`–`TJ`) on pins, links, and totals, with optional SI suffix input (e.g. `500 kW`, `1.2 GW`) in the Pin Context Menu.
- **Asynchronous lazy icon loading & `icons.pak`:** Replaced eager startup texture loading with background-decoded lazy icon loading, packed `icons.pak` containers, "no icons" mode, capped per-frame GPU texture uploads, and LRU texture eviction.
- **Cross-pack icon fallback:** Added an opt-in setting under **Appearance → Icons** to resolve missing icons from other installed game packs by exact ID or display name in a user-ordered priority list.
- **`gamedata_tool` CLI:** Bundled the standalone `gamedata_tool` CLI (`init`, `validate`, `eval`, `stats`, `check-icons`, `prune-icons`, `pack-icons`, `guide`) in release archives for authoring, validating, evaluating, and packing GameData v4 packages.
- **`--game_data_dir` flag & empty-pack notice:** Added a session-only `--game_data_dir` command-line flag (without modifying `app_settings.json`) and a **No game data found** notice with quick **Open Settings** and **Rescan** actions when no packs are available.
- **Project format versioning:** Added an explicit `format_version` (`1`) to `.fpp` project files and reject missing, unknown, or newer format versions with a clear error notification.

### Changed
- **High-scale pickers (50k+ recipes):** Indexed recipe search and virtualized the recipe, machine, resource-choice, enum, and slot pickers for smooth scrolling and fast filtering on large game packs.
- **Dynamic node controls & rate units:** Replaced hardcoded clock speed and production multiplier controls with schema-driven profile parameters, and updated pin/link rate labels, tooltips, and Pin Context Menu inputs to display and parse in the active project rate unit.
- **External game-data packs:** Split official game-data packs into the separate `factory-planner-packs` repository and switched releases to validated all-in-one archives with packed `icons.pak` files.

### Fixed
- Fixed shared upstream producers feeding a `TARGET` branch starving connected multi-input consumers of other `TARGET`s (instead of automatically supplying both in `Auto` mode) and leaking `~1e-6` phantom flow into idle branches via lexicographic stage-lock tolerances.
- Fixed a GLOP numerical stability issue where high-rate constraints (`>= 1,200/s` or `>= 1 GW`), multi-output raw sources, or bottlenecked goals at large/small scales could fail with a solver error (`ABNORMAL`/`INFEASIBLE`) or silently solve to zero flow.
- Fixed the Link Context Menu reading deleted or swapped link debug info after clicking "Delete Link" when debug info is enabled.
- Fixed node-creation popup coordinates being captured in canvas space instead of screen space when opening the canvas context menu, preventing misaligned node placement.
- Fixed active Pin Context Menu constraint edits not marking the project dirty (bypassing unsaved-changes prompts) and not committing before Save, Save As, Copy, Undo, or Redo.

## v0.11-alpha 2026-Nov-1

### Added
- Added explicit port constraint modes (`Auto`, `Limit`, `Target`, `Push`) in the port context menu, with canvas badges (`[L]`, `[T]`, `[P]`) for explicit overrides and red outlines/tooltips for under-satisfied bottlenecks.

### Changed
- Reworked the production solver (v3): disconnected sub-factories are now solved independently per connected component, pure supply-push networks automatically drive constraints as targets when no downstream goals exist, and coproduct surplus is automatically routed into terminal byproduct sinks instead of backing up as port excess.

### Fixed
- Fixed "Save As..." and save operations failing to append the canonical ".fpp" extension when omitted in the file dialog or save path.
- Fixed canvas shortcuts (`Ctrl+Z`, `Ctrl+Y`, `Ctrl+X`, `Ctrl+C`, `Ctrl+V`, `Ctrl+A`) triggering graph modifications while typing in text input widgets (such as recipe search and rate constraint fields).
- Fixed cancelled "Save a Copy" dialog leaking state into subsequent "Save As..." operations and preventing the editor from switching to the newly chosen file path.
- Fixed "Save As..." saving whichever project tab was active when the file picker closed rather than the initiating tab if the user switched tabs during the operation.
- Fixed "Save As..." silently closing and destroying another open tab and its unsaved changes without confirmation when saving to a colliding file path.
- Fixed autosave firing on tabs awaiting user confirmation in the "Unsaved Changes" dialog, preventing discarded changes from being accidentally committed to disk.
- Fixed potential application crash when quitting while a native file dialog is open on a background thread.
- Improved tab and recent file disambiguation when multiple open projects share identical filenames and parent folder names by walking ancestor directory components up to the differing directory (e.g. `1 (instance1/projects/myproj)` vs `1 (instance2/projects/myproj)`).
- Fixed crash on application startup when `app_settings.json` contains non-positive window dimensions by enforcing minimum safe dimensions (640x480).
- Fixed crash (`std::length_error`) on project open when `maxRecentFiles` setting is negative.
- Fixed potential assertion and memory errors from out-of-bounds `navigationButtonIndex` in settings by validating to supported mouse buttons (Right or Middle).
- Fixed silent project file overwrite by autosave when opening JSON files missing `"graph_data"`.
- Fixed risk of project file truncation on full disk during save operations by flushing and closing output streams prior to atomic file replacement.
- Fixed session, recent files, and settings persistence failures when file paths contain non-ASCII or Unicode characters.
- Fixed project save and load failures on Windows when file paths contain Unicode characters outside the system ANSI code page.
- Fixed crash when undo/redo commands (`AddNodeCommand`, `RemoveNodeCommand`, `MoveNodeCommand`, `PasteCommand`) execute in headless mode or without an active canvas editor context.
- Fixed potential ID collisions and graph index corruption when restoring nodes by advancing next node and port ID counters in `FactoryGraph::restoreNode`.
- Fixed pasted nodes dropping ports on redo when a recipe has more ports than the clipboard source node.
- Fixed cut nodes remaining selected in the canvas, preventing subsequent delete operations from creating dummy undo entries.
- Fixed toggling preferred machines in the node context menu not marking the project dirty.
- Fixed false bottleneck classification in solver Phase 1 (Target Water-Filling) where competing targets sharing common upstream capacity were prematurely frozen at low throughput instead of receiving fair, proportional resource allocation.
- Fixed passive supply capacity limits (e.g. miners, resource wells) aggressively pushing maximum throughput and producing unwanted downstream product excess when active demand targets exist in the factory.
- Fixed nodes retaining stale, non-zero machine counts on the canvas after a failed solve.
- Fixed machine counts evaluating to zero for multi-input recipes where the first ingredient has zero consumption (such as non-consumed catalysts or auxiliary slots).
- Fixed solver masking Phase 1 and Phase 2 optimization failures (such as unbounded production cycles) and falsely reporting a successful solve.

### Removed
- Removed the in-app Game Data Editor and the "Game Data Manager" menu entry.

## v0.10-alpha - 2026-Oct-16
### Changed
- The "Open Recent" list is now updated when saving a file, ensuring the most recently active projects stay at the top.
- Improved Recent Files reliability by saving the list immediately upon modification.
- New projects are now saved to disk immediately upon creation.
- Added a safety confirmation dialog when closing tabs or quitting the application with unsaved changes.
- Added visual "unsaved changes" indicator (*) to editor tabs.
- Save loading now preserves original IDs for nodes and ports instead of remapping them.
- Constraints on raw producers (e.g. miners) are now treated as capacities, while constraints on any other port are treated as targets the solver tries to meet.
- Surplus production that nothing downstream consumes (e.g. byproducts) is now allowed and reported as excess instead of throttling the whole production line.
- Flow is now split evenly between otherwise unconstrained branches of a split or merge.
- Massively improved solver performance on large graphs by optimizing the Target Water-Filling algorithm (from $O(N^2)$ to $O(1)$ solves per iteration).
- Fixed "Waste Compression" in the solver where byproducts were unnecessarily processed into denser items (pulling in extra raw resources) to numerically minimize excess item counts. Excess now stops at the earliest possible unconstrained port.
- UI: Unconsumed byproducts now highlight their output port in orange and display the exact excess amount in tooltips and the right-click context menu.
- Enabled docking layout persistence across application restarts, saving window layouts to `docking_layout.ini`.
- Added a "Reset Window Layout" option under the `Window` menu to restore default docking and clear awkward window splits.
- Disambiguated open tabs sharing the same project name by appending their parent folder name in the tab header (e.g. `Project (dirA)`).
- Hardened autosave to only write dirty projects with valid filesystem paths, and bounded interval settings between 1 and 60 minutes.
- Refined unsaved changes dialog to automatically redirect untitled or pathless tabs to the native Save As dialog.

### Fixed
- Fixed silent project file clobbering when loading corrupted or invalid project files; `FactoryNodeEditor` now verifies project loading status and prevents autosave or manual save from overwriting the file on disk.
- Fixed silent data loss when choosing "Apply to all remaining files" in the Unsaved Changes confirmation dialog: tabs that encounter save errors are preserved in the queue and application shutdown is safely aborted.
- Fixed modal deadlock when attempting to save untitled or pathless projects from the Unsaved Changes confirmation dialog by seamlessly redirecting to the native Save As dialog.
- Fixed `Application::saveActiveEditor()` silently failing on untitled projects without prompting, properly directing users to the Save As dialog.
- Fixed application crash (`std::out_of_range`) in node canvas rendering when encountering deleted or unrecognized resource keys on ports by safely using iterator lookups.
- Fixed application crash (`std::out_of_range`) and eliminated deep struct value copying in `FactoryGraph::changeMachine` when verifying recipe compatibility.
- Fixed spatial culling desynchronization where pending quadtree rebuild flags were overwritten rather than bitwise preserved across undo, redo, and command execution cycles.
- Fixed `GameDataEditor` new file dialog retaining stale error messages and dispatching duplicate error notifications upon successful file creation.
- Fixed layout distortion and misaligned chip wrapping in Game Data Editor recipe inputs/outputs when recipes have empty/blank ports.
- Fixed Debug Window displaying a blank "Last solver status:" and fixed 64-bit `printf` format specifier mismatch for copy buffer size.
- Pruned dead state, unused member variables, and dangling `<iostream>` headers across the codebase.
- Fixed frame rate throttling to 10 FPS (or 5 FPS on Wayland) during flow animations ("Z"), fit view navigation ("F"), and toast notification fades by tracking active animation timers and maintaining 60 FPS until animations complete.
- Fixed double-sleep frame pacing bug on Linux Wayland where `glfwWaitEventsTimeout(0.1)` and `std::this_thread::sleep_for(0.1s)` compounded to throttle idle frame rates down to 5 FPS.
- Improved idle power saving by immediately sleeping minimized (`GLFW_ICONIFIED`) windows and dropping back to idle mode the instant animations conclude.
- Fixed spurious "Warning Saving Project: Failed to parse editor settings" notification when saving newly created project files before their initial render frame.
- Fixed duplicate project name validation blocking opening or creating identically named project files located in different directories by comparing canonical filesystem paths.
- Fixed window ID collisions in Dear ImGui for tabs sharing identical project names by unique path-based window ID hashing.
- Fixed closing dock window groups ('X' button on docked tab group) only closing a single tab instead of all docked tabs in that window.
- Fixed potential data races and UI thread corruption from background native file dialog threads in `SettingsEditor` and `GameDataEditor`.
- Fixed cancelling icon file dialog wiping existing draft resource or machine icons.
- Fixed pasted nodes silently resetting machine selection, clock speed, and production multiplier to default values.
- Fixed solver Stage 3 waste minimization inadvertently preferring unconsumed output excess over routing flow to downstream links.
- Fixed solver allowing machines configured with 0% clock speed or 0% production multiplier to consume free input resources, and clamped production multiplier inputs to [0.0%, 10000.0%].
- Fixed Game Data Manager allowing resources, machines, or recipes to be renamed to empty slugs.
- Fixed pin flow rate limit input in node editor accepting non-finite (NaN/Inf) or negative values.
- Fixed 64-bit node ID truncation during project load and cleaned up dangling aliases when deleting renamed resources, machines, or recipes.
- Fixed crash (std::out_of_range) in node editor when pasting clipboard nodes lacking position entries.
- Fixed application crash (assertion failure in Quadtree) when placing or dragging nodes far from the canvas origin or when node positions are uninitialized.
- Fixed viewport drag freeze and view oscillation at extreme zoom-out caused by Dear ImGui local mouse coordinates breaching the internal -256,000 coordinate limit.
- Fixed outer editor window scrollbars erroneously appearing and conflicting with canvas navigation during extreme zoom-out.
- Fixed nodes disappearing and cancelling wire creation when dragging a new connection across the canvas.
- Fixed connecting wires disappearing when crossing the visible viewport between two off-screen nodes.
- Fixed ImGui style color stack underflow and table imbalance in Game Data Editor's recipe grid.
- Fixed uninitialized `ImTextureID` member variables in Resource and Machine definitions.
- Fixed typo in Game Data Editor machine creator calling `setResourceIcon` instead of `setMachineIcon`.
- Fixed an issue where tabs with unsaved changes failed to close from tab 'X', middle mouse click, or the dock node right-corner close button due to window focus stealing dismissing the unsaved changes modal dialog immediately upon appearance.
- Fixed context menu failing to open if the mouse moved slightly during a right-click, especially noticeable on high-DPI mice.
- Fixed the port context menu incorrectly displaying the constraint of a previously right-clicked port instead of the current one.
- Fixed the text input field in the port context menu failing to consistently auto-focus when opened for quick editing.
- Fixed high CPU usage when the application is running in the background.
- Fixed a bug where creating a new project would unintentionally clear the data in the Game Data Manager window.
- Fixed wrong tooltip styling when hovering over node icons in Light theme.
- Fixed potential crashes when loading save files containing invalid connections or duplicate IDs.
- Fixed the solver starving a constrained branch of a split (running it at 0) while sending all flow to an unconstrained sibling branch.
- Fixed application crashes when renaming machines or recipes that have historical aliases in the Game Data Manager.
- Fixed an unhandled filesystem exception when scanning for game data packages in missing or inaccessible directories.
- Fixed a file descriptor leak in texture loading when encountering invalid or empty files.
- Fixed crashes (`std::bad_optional_access`) on path resolution failures across settings, recent files, and session managers.
- Fixed container iterator invalidation causing port leaks and dangling connections when deleting nodes with multiple input or output ports.
- Fixed internal connection index corruption and accidental connection deletion when removing ports with duplicate or self-referential connections.
- Fixed application crashes caused by null pointer dereferences when invalid or rejected connections are created during node addition or pasting.
- Fixed duplicate connection restoration and graph corruption when undoing node deletions that have internal self-connections between input and output ports.
- Fixed pasted nodes losing their positions in the canvas editor when redoing a paste operation.
- Fixed game data parser silently failing without error details when encountering corrupted or invalid JSON in game data files.
- Fixed new editor creation proceeding with empty game data if loading the game data file failed.
- Fixed duplicated path prefixes when loading projects or creating new projects with scanned game data packages.
- Fixed immediate data loss when choosing "Close All" from the menu by safely checking for unsaved changes across all open editor tabs.
- Fixed leaked ports and orphaned connections when changing a node's recipe by cleaning up existing ports before creating new ones.
- Fixed broken resource and machine icons after moving a game data file to another package by copying associated icon assets to the destination package folder.
- Fixed empty resource key on connections deserialized from saved project files, ensuring correct link labels and flow displays.
- Improved connection removal performance from $O(E)$ to $O(1)$ by using an ID-based index lookup.
- Fixed crashes (null pointer dereference) in project saving and loading operations when executing in headless mode or without an active node editor context.
- Fixed Save As operations failing to register the newly saved project in the Recent Files history.
- Fixed premature teardown of the native file dialog system caused by background dialog threads, which caused subsequent file and folder pickers across the application to fail.
- Fixed window title collision in Settings Editor that conflicted with Game Data Manager.
- Fixed active editor tab desynchronization when closing a tab situated before the currently active tab.
- Fixed project-dependent menu items (Save, Save As, Undo, Redo, Cut, Copy, Paste, Select All, Show Flow, Fit View) remaining active when no projects are open.
- Removed debug crash button from the debug interface.
- Fixed potential crashes and out-of-bounds memory accesses in the solver when evaluating recipes with mismatched node port counts or missing recipe/machine definitions.
- Fixed division by zero when calculating node machine counts for nodes with zero or negative clock speed or recipes with zero execution time.
- Fixed stack overflow crashes on deep linear graph chains by converting recursive graph traversal and SCC depth analysis in the solver to an iterative stack algorithm.
- Improved connection validation performance by removing an unnecessary deep copy of the resource definition registry.
- Fixed index-skipping bug when deleting ports or machine definitions in Game Data Editor loops.
- Fixed redundant map lookups in Game Data Editor and Factory Node Editor by reusing iterators.
- Fixed `fontSize` setting discarded when specified as an integer in configuration JSON by accepting any valid number format.
- Hardened `SettingsManager`, `SessionManager`, and `RecentFiles` against corrupted files by implementing atomic file writes (temporary file and rename).
- Optimized missing texture handling in `TextureManager` by caching missing texture IDs to eliminate continuous per-frame disk polling.
- Cleaned up header hygiene by eliminating leaked global `using json` and `namespace ed` from `GameDataManager.h` and `ProjectIo.h`.
- Changed `scanForGameData` header function from `static` to `inline` in `GameDataScanner.h` to prevent duplicate instances across translation units.
- Fixed initial port context in `FactoryNodeEditor` incorrectly defaulting to `0` rather than unselected (`-1`), which erroneously scoped the recipe creation popup to port `0`.
- Fixed undefined behavior and MSVC debug assertions on non-ASCII characters in `naturalLess` by casting characters to `unsigned char` before passing to `std::isdigit` and `std::tolower`.
- Fixed hardcoded `/min` rate unit in output port excess rate tooltips by respecting the dataset's configured time unit.
- Fixed missing space in paste failure notification message when copied nodes contain invalid recipes or machines.
- Fixed platform-dependent 64-bit integer format specifiers (`%lu` instead of `PRIu64`) across `FactoryNodeEditor` debug overlays and `NotificationManager`.
- Removed redundant ternary operator in `FactoryNodeEditor::drawNodes` machine count formatting.
- Removed leftover debug newline output to standard console on node deletion.
- Cleaned up redundant double semicolon in `FactoryNodeEditor` node movement logic.
- Optimized canvas rendering performance by avoiding per-frame value copies of `Resource` objects during pin drawing in `FactoryNodeEditor`.
- Optimized `StringUtils::slugify` performance by declaring regular expressions as `static const` to eliminate repeated regex compilation.
- Optimized `TextureUtils::loadTextureFromFile` by streaming directly via `stbi_load`, eliminating manual file reading and redundant memory allocations, and hardened texture loading against null pointers, zero/negative dimensions, and OpenGL resource leaks.
- Fixed uninitialized primitive member fields in core graph primitives (`Port::id`, `Port::node_id`, `Node::id`, `Connection::id`, `Connection::from_port`, `Connection::to_port`) by adding in-class default member initializers.
- Improved header self-sufficiency across `Port.h` and `CopyBuffer.h` by adding missing required `#include` statements (`<string>`, `<functional>`, `<cstddef>`, `<imgui.h>`).
- Fixed state loss and ghost node corruption in `RemoveNodeCommand` by adding an execution guard and preserving snapshot memento data across repeated undo/redo cycles.
- Expanded test suite coverage with comprehensive automated unit tests for concrete commands (`AddNodeCommand`, `RemoveNodeCommand`, `PasteCommand`, `AddConnectionCommand`, `RemoveConnectionCommand`) across single and multiple undo/redo cycles in `test_undo_redo_system.cpp`, multi-port node removal with fan-out connections in `test_factory_graph.cpp`, and core primitive default initializers and texture loading edge cases.
- Fixed Wayland frame pacer accumulator drift and 100% CPU spinning caused by frame pacing latency backlog, resolved the 40 FPS frame cap by properly checking frame deadlines after advancing the pacing target, added dynamic monitor refresh rate detection for high-refresh displays on Wayland, corrected the idle-to-active wakeup state transition check, and hardened `FramePacer` against non-finite or invalid FPS inputs.

---

## v0.9-alpha - 2026-Jan-16
- Initial release