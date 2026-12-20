# Factory Planner — UI & Interaction Inventory

> **Scope:** Read-only inventory of every user-facing feature, interaction, shortcut, menu, window, popup, setting, and enabled `imgui-node-editor` library behaviour in the application, with `file:line` references.
> **Purpose:** Raw input for the Step 5 Whole-App UI/UX Audit (`docs/design/ui-decisions.md`).

---

## 1. Application Shell, Startup & CLI

| Feature | Behaviour | Implementation |
|---|---|---|
| CLI override `--game_data_dir` | Session-only override for the game data packs directory (does not overwrite `app_settings.json`). | `src/app/main.cpp:32-33`, `src/app/main.cpp:118-128`, `src/services/SettingsManager.cpp:91-104` |
| Main OS window | GLFW OpenGL 3.2 Core window titled `"Factory Planner"`. Restores persisted `windowWidth`, `windowHeight`, and `windowMaximized` on startup and saves them on shutdown. | `src/app/main.cpp:130-158`, `src/app/main.cpp:305-318` |
| Log file rotation | Rotates `factory_planner.log` → `factory_planner.previous.log` in the executable directory and redirects `stderr` there. | `src/app/main.cpp:96-112` |
| ImGui docking & keyboard navigation | Enables `ImGuiConfigFlags_NavEnableKeyboard` and `ImGuiConfigFlags_DockingEnable`. Persists docking layout to `<exe_dir>/docking_layout.ini`. | `src/app/main.cpp:204-208` |
| Idle frame throttling & Wayland pacing | Drops to idle polling (`0.1 s` timeout) after `0.5 s` without mouse/keyboard input or active animations (flow, camera navigation, toast notifications, async icon decoding). On Wayland, disables EGL vsync and uses `FramePacer` matched to primary monitor refresh rate (fallback 60 Hz). | `src/app/main.cpp:29-30`, `src/app/main.cpp:72-88`, `src/app/main.cpp:169-191`, `src/app/main.cpp:237-298`, `src/app/Application.cpp:1988-2001` |
| Close-window interception | Clicking the OS window close button cancels immediate close and runs `requestQuit()` (checks for running native file dialogs, prompts to save dirty tabs). | `src/app/main.cpp:231-235`, `src/app/Application.cpp:1416-1441` |
| Custom fonts loading | Scans `<exe_dir>/assets/fonts` recursively for `.ttf`/`.otf`, registers all fonts with ImGui, and applies `settings.fontName` and `settings.fontSize`. | `src/app/Application.cpp:99-155` |
| Session restore on startup | If `restorePreviousSession` is true, loads `session.json`, reopens existing `.fpp` files, and restores the previously focused tab index. | `src/app/Application.cpp:95-97`, `src/app/Application.cpp:1519-1534` |
| Alt-key menu-bar lock | Locks `ImGuiKey_LeftAlt` every frame to prevent pressing `Alt` (used in canvas interactions) from focusing the main menu bar. | `src/app/Application.cpp:213-214` |
| Root dockspace | Full-viewport borderless host window `"Root"` with `ImGuiDockNodeFlags_PassthruCentralNode`. | `src/app/Application.cpp:224-250` |

---

## 2. Main Menu Bar

Implemented in `Application::drawMenuBar()` (`src/app/Application.cpp:566-739`).

### File (`src/app/Application.cpp:569-685`)
| Menu Item | Displayed Shortcut | Enabled Condition | Action | Implementation |
|---|---|---|---|---|
| `New` | `Ctrl+N` | Always | Opens `"New Project"` dialog. | `src/app/Application.cpp:570-573` |
| `Open` | `Ctrl+O` | Always | Opens native file dialog filtered to `*.fpp`. | `src/app/Application.cpp:574-577` |
| `Open Recent` (submenu) | — | Always (`"No recent files"` if empty) | Lists recent `.fpp` files with disambiguated parent-folder suffixes for colliding stems. Missing files are greyed out with `" (Missing)"` and show a warning toast on click. | `src/app/Application.cpp:578-634` |
| `Reopen Last Closed Editor` | `Ctrl+Shift+T` | Always (no-op if history empty) | Reopens most recently closed saved project from `m_closedEditorHistory`; warns via toast if missing on disk. | `src/app/Application.cpp:635-638`, `src/app/Application.cpp:1536-1552` |
| `Save` | `Ctrl+S` | `hasOpenProjects` | Saves active tab (or opens Save As dialog if untitled). | `src/app/Application.cpp:640-643`, `src/app/Application.cpp:1651-1670` |
| `Save As...` | `Ctrl+Shift+S` | `hasOpenProjects` | Opens native Save dialog; switches tab to new path (`SaveAsMode::SwitchToNewFile`). | `src/app/Application.cpp:644-650`, `src/app/Application.cpp:1239-1398` |
| `Save a Copy` | — | `hasOpenProjects` | Opens native Save dialog; keeps current tab path (`SaveAsMode::KeepCurrentFile`). | `src/app/Application.cpp:651-657`, `src/app/Application.cpp:1306-1308` |
| `Save All` | — | `hasOpenProjects` | Calls `save()` on all open editors. | `src/app/Application.cpp:658-661`, `src/app/Application.cpp:1691-1697` |
| `Close Active` | `Ctrl+W` | `hasOpenProjects` | Closes active tab (prompts if dirty). | `src/app/Application.cpp:663-666`, `src/app/Application.cpp:1931-1940` |
| `Close All` | — | `hasOpenProjects` | Closes all clean tabs immediately and queues dirty tabs for `"Unsaved Changes"`. | `src/app/Application.cpp:667-672`, `src/app/Application.cpp:1870-1901` |
| `Settings` | — | Always | Opens `"Settings"` window. | `src/app/Application.cpp:674-677` |
| `Quit` | `Ctrl+Q` | Always | Starts quit workflow (blocks if native dialog open; prompts for dirty tabs). | `src/app/Application.cpp:679-682`, `src/app/Application.cpp:1416-1441` |

### Edit (`src/app/Application.cpp:686-718`)
| Menu Item | Displayed Shortcut | Enabled Condition | Action | Implementation |
|---|---|---|---|---|
| `Undo` | `Ctrl+Z` | `hasOpenProjects` | Undoes last command in active editor and re-solves if flagged. | `src/app/Application.cpp:687-690`, `src/editor/factory_planner/FactoryNodeEditor.cpp:768-792` |
| `Redo` | `Ctrl+Y` | `hasOpenProjects` | Redoes last undone command in active editor and re-solves if flagged. | `src/app/Application.cpp:691-694`, `src/editor/factory_planner/FactoryNodeEditor.cpp:794-818` |
| `Cut` | `Ctrl+X` | `hasOpenProjects` | Copies selected nodes/ports/connections to `CopyBuffer` and removes them. | `src/app/Application.cpp:696-699`, `src/editor/factory_planner/FactoryNodeEditor.cpp:582-596` |
| `Copy` | `Ctrl+C` | `hasOpenProjects` | Copies selected nodes, their ports, and incident connections to `CopyBuffer`. | `src/app/Application.cpp:700-703`, `src/editor/factory_planner/FactoryNodeEditor.cpp:530-580` |
| `Paste` | `Ctrl+V` | `hasOpenProjects` | Pastes nodes and internal connections from `CopyBuffer` (`mapExternalConnections = false`). | `src/app/Application.cpp:704-707`, `src/editor/factory_planner/FactoryNodeEditor.cpp:598-693` |
| `Paste Special` | `Ctrl+Shift+V` | `hasOpenProjects` | Pastes nodes and also maps external connections back to existing ports when pasting in the same editor (`mapExternalConnections = true`). | `src/app/Application.cpp:708-711`, `src/editor/factory_planner/FactoryNodeEditor.cpp:598-693` |
| `Select All` | `Ctrl+A` | `hasOpenProjects` | Selects all nodes in the active editor. | `src/app/Application.cpp:713-716`, `src/editor/factory_planner/FactoryNodeEditor.cpp:695-701` |

### View (`src/app/Application.cpp:719-729`)
| Menu Item | Displayed Shortcut | Enabled Condition | Action | Implementation |
|---|---|---|---|---|
| `Show Flow` | `Z` | `hasOpenProjects` | Triggers `ed::Flow()` animation on all connections for `FlowDuration` (`6.0 s`). | `src/app/Application.cpp:720-723`, `src/editor/factory_planner/FactoryNodeEditor.cpp:703-709` |
| `Fit View` | `F` | `hasOpenProjects` | Navigates camera to fit all nodes (+100 px padding); prompts `"Confirm Fit View"` if > 1000 nodes. | `src/app/Application.cpp:724-727`, `src/editor/factory_planner/FactoryNodeEditor.cpp:711-766` |

### Window (`src/app/Application.cpp:730-736`)
| Menu Item | Displayed Shortcut | Enabled Condition | Action | Implementation |
|---|---|---|---|---|
| `Reset Window Layout` | — | Always | Clears ImGui INI settings, deletes `docking_layout.ini`, rebuilds root dockspace, and re-docks all open editor tabs into it. | `src/app/Application.cpp:731-734`, `src/app/Application.cpp:239-249`, `src/app/Application.cpp:1903-1909` |

---

## 3. Keyboard Shortcuts

### Application-level (`Application::handleShortcuts()`, `src/app/Application.cpp:741-836`)
| Shortcut | Scope / Guard | Action | Implementation |
|---|---|---|---|
| `Escape` | Global | Closes `"New Project"` dialog (`m_showNewProjectDialog = false`). (ImGui popups also close on `Escape` via built-in ImGui behaviour.) | `src/app/Application.cpp:744-747` |
| `F3` | Global | Toggles `"Debug Window"`. | `src/app/Application.cpp:748-751` |
| `Ctrl+N` | Global | Opens `"New Project"` dialog. | `src/app/Application.cpp:756-759` |
| `Ctrl+O` | Global | Opens native Open Project dialog. | `src/app/Application.cpp:760-763` |
| `Ctrl+Q` | Global | Requests application quit. | `src/app/Application.cpp:764-767` |
| `Ctrl+Shift+T` | Global | Reopens last closed editor. | `src/app/Application.cpp:768-773` |
| `Ctrl+W` | Active editor focused | Closes active editor. | `src/app/Application.cpp:775-778` |
| `Ctrl+S` | Active editor focused | Saves active editor. | `src/app/Application.cpp:779-790` |
| `Ctrl+Shift+S` | Active editor focused | Opens Save As dialog for active editor. | `src/app/Application.cpp:779-786` |
| `Ctrl+Z` | Active editor focused & `!io.WantTextInput` | Undo. | `src/app/Application.cpp:796-804` |
| `Ctrl+Shift+Z` | Active editor focused & `!io.WantTextInput` | Redo (not shown in menu label, which shows `Ctrl+Y`). | `src/app/Application.cpp:796-800` |
| `Ctrl+Y` | Active editor focused & `!io.WantTextInput` | Redo. | `src/app/Application.cpp:792-795` |
| `Ctrl+X` | Active editor focused & `!io.WantTextInput` | Cut selection. | `src/app/Application.cpp:805-808` |
| `Ctrl+C` | Active editor focused & `!io.WantTextInput` | Copy selection. | `src/app/Application.cpp:809-812` |
| `Ctrl+V` | Active editor focused & `!io.WantTextInput` | Paste. | `src/app/Application.cpp:813-816` |
| `Ctrl+Shift+V` | Active editor focused & `!io.WantTextInput` | Paste Special (map external connections in same editor). | `src/app/Application.cpp:813-816` |
| `Ctrl+A` | Active editor focused & `!io.WantTextInput` | Select all nodes. | `src/app/Application.cpp:817-820` |
| `F` | Active editor focused & `!io.WantTextInput` | Fit View. | `src/app/Application.cpp:826-829` |
| `Z` | Active editor focused & `!io.WantTextInput` | Show Flow. | `src/app/Application.cpp:830-833` |

### Input & Widget-level
| Shortcut | Scope | Action | Implementation |
|---|---|---|---|
| `Enter` / `KeypadEnter` | Pin Context Menu rate input | Commits pin constraint edit and closes `"Pin Context Menu"`. | `src/editor/factory_planner/FactoryNodeEditor.cpp:2026-2033` |
| `Enter` / `KeypadEnter` | Number / Int parameter widgets | Commits active continuous scalar edit as an undoable command. | `src/editor/factory_planner/FactoryNodeEditor.cpp:2930-2933` |

### Node-Editor Library Keys & Modifiers (enabled inside `imgui-node-editor`)
| Shortcut / Modifier | Scope | Action | Implementation |
|---|---|---|---|
| `Delete` | Canvas focused (`AreShortcutsEnabled()`) | Deletes all currently selected nodes and/or links via `DeleteItemsAction` → `BeginDelete()`. | `external/imgui-node-editor/imgui_node_editor.cpp:5021-5030`, `src/editor/factory_planner/FactoryNodeEditor.cpp:1657-1690` |
| `Alt + Left-Click` on a link | Canvas | Immediately deletes the clicked link via `DeleteItemsAction`. | `external/imgui-node-editor/imgui_node_editor.cpp:5031-5037` |
| `Alt` (held during node drag) | Canvas | Temporarily disables 16 px grid snapping while dragging nodes. | `external/imgui-node-editor/imgui_node_editor.cpp:4076-4077`, `external/imgui-node-editor/imgui_node_editor_internal.h:1496-1502` |
| `Ctrl + Left-Click` on node/link | Canvas | Toggles node/link membership in current selection (nodes and links remain mutually exclusive). | `external/imgui-node-editor/imgui_node_editor.cpp:4169-4180` |
| `Ctrl + Left-Drag` marquee | Canvas background | Adds marquee-captured items to the existing selection. | `external/imgui-node-editor/imgui_node_editor.cpp:4156-4157`, `external/imgui-node-editor/imgui_node_editor.cpp:4244-4246` |
| `Alt + Left-Drag` marquee | Canvas background | Switches marquee selection to **link selection mode** (selects links intersecting the box instead of nodes). | `external/imgui-node-editor/imgui_node_editor.cpp:4139`, `external/imgui-node-editor/imgui_node_editor.cpp:4222-4226` |
| `Shift + Left-Drag` marquee | Canvas background | Switches marquee selection to **group selection mode** (filters out regular nodes; since the app uses no groups, effectively selects nothing). | `external/imgui-node-editor/imgui_node_editor.cpp:4138`, `external/imgui-node-editor/imgui_node_editor.cpp:4232-4241` |
| `Ctrl+X/C/V/D`, `Space` *(library internal)* | Canvas focused | Accepted by `ShortcutAction::Accept()` internally for 1 frame, but **never consumed** because the app never calls `ed::BeginShortcut()`. (`Application::handleShortcuts()` runs earlier in the frame for `Ctrl+X/C/V`; `Ctrl+D` and `Space` are silently swallowed for 1 frame by `m_CurrentAction`.) | `external/imgui-node-editor/imgui_node_editor.cpp:1372-1373`, `external/imgui-node-editor/imgui_node_editor.cpp:4451-4558` |

---

## 4. Windows, Panels & Overlays

| Window / Panel | Type & Flags | Contents & Interactions | Implementation |
|---|---|---|---|
| **Project Editor Tab** (`<title>[ *]###...`) | Dockable ImGui window per open project; min size `640×480`; `NoCollapse \| NoScrollbar \| NoScrollWithMouse`; adds `UnsavedDocument` flag and `" *"` suffix when dirty; close `X` button. | Disambiguates duplicate project names with minimal parent-folder suffix. Contains the `imgui-node-editor` canvas on the left and the collapsible side panel on the right (when width > 360 px). | `src/app/Application.cpp:284-334`, `src/app/Application.cpp:1843-1868`, `src/editor/factory_planner/FactoryNodeEditor.cpp:418-490` |
| **No Game Data Notice** (`No game data found###NoGameDataNotice`) | Floating centered window (`520 px` wide, non-dockable, non-movable, auto-resize); shown only when 0 editors are open and 0 packs were found. | Displays searched `gameDataPath`, instructions (`--game_data_dir` or Settings), `"Open Settings"` button, and `"Rescan"` button. | `src/app/Application.cpp:56`, `src/app/Application.cpp:252-281` |
| **Summary & Inspector Side Panel** (`##EditorSidePanel`) | Bordered child panel inside each editor tab. Hidden automatically if tab width ≤ 360 px. Collapses to `30 px` strip (`<` button) or expands to `clamp(26% of width, 210, 265) px` (`>` button). | Contains: (1) **Rate unit** combo (`/t` if `ticks_per_second > 0`, `/s`, `/m`, `/h` — undoable `SetRateUnitCommand`), (2) **Precision** combo (`Auto`, `0`..`4` decimals — undoable `SetDisplayPrecisionCommand`, with tooltip), (3) Collapsible **Graph Totals** (metrics with `display: totals`, including split-sign `Consumed (+)` / `Generated (-)` / `Net` rows and hover tooltip showing aggregate kind & contributing node count), (4) Collapsible **Project Globals** (when `gameData.globals` non-empty; grouped parameter widgets, evaluation messages, `"Reset to Defaults"` button), (5) Collapsible **Node Properties** (empty state / multi-selection count / single-node inspector showing name, machine, count, eval status & messages, setup items, grouped parameters, and all enabled node metrics). | `src/editor/factory_planner/FactoryNodeEditor.cpp:418-423`, `src/editor/factory_planner/FactoryNodeEditor.cpp:484-489`, `src/editor/factory_planner/FactoryNodeEditor.cpp:3583-3937` |
| **Settings Window** (`Settings`) | Non-dockable, non-collapsible floating window, min size `800×600`. | Left navigation sidebar (`220 px`) with 3 categories (`General`, `Editor`, `Appearance`); right scrollable settings pane; bottom bar (`40 px`) with `"Apply"` (disabled until dirty) and `"Cancel"` (reverts and closes). | `src/editor/settings_editor/SettingsEditor.cpp:11-386` |
| **Debug Window** (`Debug Window`) | Non-dockable, `NoNav` floating window, min size `500×600`; toggled with `F3`. | **General:** FPS/ms, open editor count, active index, copy buffer counts, `IconCache` stats (resident/max, missing, pending, in-flight, ready, busy/idle). **Editor Specific:** focus state, project & game-data paths, total nodes/connections/ports, visible nodes, selection size, solver timings (total/setup/solve/update), last solver status, quadtree & view bounds, undo/redo stack sizes. **Notification Test** tree node: buttons to fire `Info`, `Success`, `Warning`, `Error`, and `Test Long Text Wrapping` toasts. | `src/app/Application.cpp:478-564` |
| **Toast Notifications** (`##Notify<id>`) | Stacked borderless non-dockable `360 px` wide cards anchored bottom-right (`16 px` padding). | Auto-fade in (first 10% of duration) and fade out (last 20%), theme-aware title color by `NotificationType` (`Info`, `Success`, `Warning`, `Error`), manual `"X"` dismiss button, wrapped message text. Triggered by file I/O errors, missing recent/reopen files, game-data load errors, paste mismatches/skips, solver exceptions, dialog-open quit guard, and Save As dirty-tab collision. | `src/services/NotificationManager.cpp:41-138` (call sites across `Application.cpp`, `FactoryNodeEditor.cpp`, `FactorySolver.cpp`, `ProjectIo.cpp`) |

---

## 5. Popups, Context Menus & Native File Dialogs

### Modals & App Dialogs
| Dialog / Popup | Trigger | Contents & Behaviour | Implementation |
|---|---|---|---|
| **New Project** (`New Project`) | `File > New` or `Ctrl+N` | Non-resizable, non-dockable `800×650` window. Auto-suggests `Factory_<N>` name and `defaultProjectPath`; sanitizes `/` `\` `:` and trailing `.fpp` from name; Location input + `"Browse..."` (async NFD folder picker); live full-path preview; Game Configuration list (`180 px` scroll box, groups multi-pack games under `TreeNode`, single-pack games as `Game - Pack`); inline red validation messages (empty name, already open, file exists on disk, no pack selected); `"Create"` (creates directories & initializes `.fpp` on disk) and `"Cancel"`. | `src/app/Application.cpp:838-1141`, `src/app/Application.cpp:1943-1986` |
| **Open Project** (Native NFD) | `File > Open` or `Ctrl+O` | Async `NFD_OpenDialogU8_With` filtered to `Factory Planner Project (*.fpp)`. | `src/app/Application.cpp:1143-1237` |
| **Save As / Save a Copy** (Native NFD) | `File > Save As...`, `Ctrl+Shift+S`, `File > Save a Copy`, or saving an untitled tab | Async `NFD_SaveDialogU8_With` filtered to `*.fpp`. Appends `.fpp` if omitted. Blocks overwriting a file open with unsaved changes in another tab (Error toast); closes clean colliding tab when switching. | `src/app/Application.cpp:1239-1398` |
| **Unsaved Changes** (`Unsaved Changes`) | Closing a dirty tab, `Close All`, or quitting with dirty tabs | Modal popup: `"Save changes to \"<tab>\"?"`, optional `"Apply to all remaining files"` checkbox when > 1 dirty tab is queued, `"Save"`, `"Discard"`, `"Cancel"` buttons. Suspends autosave on queued tabs while open. | `src/app/Application.cpp:287-288`, `src/app/Application.cpp:361-428`, `src/app/Application.cpp:1400-1510` |
| **File Already Open** (`FileAlreadyOpen`) | Opening or creating a project whose canonical path is already open in a tab | Modal popup: `"An editor for this file is already open."` + `"OK"`. | `src/app/Application.cpp:346-359`, `src/app/Application.cpp:1577-1589` |
| **Confirm Fit View** (`Confirm Fit View`) | `Fit View` (`F` or menu) when graph has > 1000 nodes | Modal popup warning about potential freeze/low FPS with `"Yes"` (forces fit view) and `"No"`. | `src/editor/factory_planner/FactoryNodeEditor.cpp:714-717`, `src/editor/factory_planner/FactoryNodeEditor.cpp:1768-1792` |

### Canvas Context Menus & Pickers
| Popup | Trigger | Contents & Behaviour | Implementation |
|---|---|---|---|
| **Node Context Menu** (`Node Context Menu`) | Right-click on a node | Machine icon + node name + optional status badge (`[UNRESOLVED]`/`[BLOCKED]`/`[ERROR]`/`[WARN]`); evaluation & metric messages; **Change Machine** clipped combo (shown when > 1 compatible visible machine or current machine invalid, with speed tooltip `"Speed: %.2fx"`) + **`P`** button to toggle preferred default machine (gold when active); grouped profile **Node Parameters** (`200 px` width); `"Delete Node"` menu item; optional **Debug Info** (Node ID, Recipe Key, Machine Key, Machine Count) when `showDebugInfo` is enabled. Commits active param edit on close. | `src/editor/factory_planner/FactoryNodeEditor.cpp:1739-1743`, `src/editor/factory_planner/FactoryNodeEditor.cpp:1797-1952` |
| **Pin Context Menu** (`Pin Context Menu`) | Right-click on an input or output pin | Resource icon + name + `(Input)`/`(Output)` tag; auto-focused **Flow Rate Limit** text input (`ImGuiInputTextFlags_AutoSelectAll`, empty = unconstrained, supports SI suffixes like `500 kW`/`40 MW`/`1.2 GW` for rate-invariant SI resources with hover hint, live-solves on graphs < 1000 nodes, commits on deactivate/`Enter`/close); **Constraint Mode** radio buttons (`Auto (<resolved>)`, `Limit (Cap)`, `Target (Pull)`, `Push (Force Downstream)`); Current Actual Flow; Goal Saturation % (green or orange if bottlenecked); Excess (Unconsumed) for outputs; optional **Debug Info** (Port ID, Node ID, Constraint Val, Constraint Mode & Resolved). | `src/editor/factory_planner/FactoryNodeEditor.cpp:1744-1750`, `src/editor/factory_planner/FactoryNodeEditor.cpp:1953-2105` |
| **Link Context Menu** (`Link Context Menu`) | Right-click on a link | Resource icon + `"<Resource> Flow"`, formatted `"Current Rate: ..."`, `"Delete Link"` menu item, optional **Debug Info** (Link ID, From Port, To Port). | `src/editor/factory_planner/FactoryNodeEditor.cpp:1751-1753`, `src/editor/factory_planner/FactoryNodeEditor.cpp:2107-2143` |
| **Recipe Picker** (`Create new node`) | Right-click on canvas background, OR drag a wire from a pin and drop on empty canvas | Auto-focused search box (`"Search Recipe..."`, 128-char buffer) backed by `RecipeSearchIndex` (respects entity visibility & filters to producing/consuming recipes when triggered from a pin). Clipped 3-column scrollable table (`640×480`, `ImGuiListClipper`): `Inputs` (`158 px`, resource icons with name tooltips) \| `Name` (stretch, centered `Selectable` spanning all columns) \| `Outputs` (`158 px`, right-aligned resource icons with name tooltips). Clicking a recipe creates the node (and connects it if dragged from a pin, offsetting node position to align the matched port) via `AddNodeCommand`. | `src/editor/factory_planner/FactoryNodeEditor.cpp:1643-1652`, `src/editor/factory_planner/FactoryNodeEditor.cpp:1756-1762`, `src/editor/factory_planner/FactoryNodeEditor.cpp:2145-2342` |
| **Body Enum / Resource / Slot Popup** (`##body_param_popup`) | Clicking an Enum, ResourceChoice, or Slot button rendered inside a node body | Suspended out of canvas transform (`ed::Suspend()`) and anchored below the clicked button; renders clipped option/resource/slot list (`ImGuiListClipper`, width `180..420`, max height `360`), option icons & tooltips, optional `(None)`/`(Empty)` entry. | `src/editor/factory_planner/FactoryNodeEditor.cpp:1544-1552`, `src/editor/factory_planner/FactoryNodeEditor.cpp:3173-3188`, `src/editor/factory_planner/FactoryNodeEditor.cpp:3270-3278`, `src/editor/factory_planner/FactoryNodeEditor.cpp:3301-3353` |
| **Inspector / Context-Menu Slot Picker** (`##slot_picker`) | Clicking a slot chip button in the Side Panel or Node Context Menu | Clipped popup (`180..420 × ≤360`) listing `(Empty)` (if `allow_empty`) and allowed options with icons and tooltips. | `src/editor/factory_planner/FactoryNodeEditor.cpp:3270-3291` |

---

## 6. Node Canvas Visuals, Widgets & Tooltips

### Node Layout (`FactoryNodeEditor::drawNodes()`, `src/editor/factory_planner/FactoryNodeEditor.cpp:1230-1542`)
- **Status border color:** Overrides `StyleColor_NodeBorder` when `evalStatus != OK` (Warning = amber, Blocked = orange, Error / Unresolved = red). (`FactoryNodeEditor.cpp:280-288`, `1240-1249`)
- **3-column layout** (vertically centered):
  1. **Left column (Input pins):** Active input ports. Unconnected input icon gets a red tint background; bottlenecked goal gets an orange 2 px icon outline and orange rate text. Displays resource icon + formatted rate + constraint tag (`[L]`, `[T]`, `[P]`, or `[!L]`/`[!T]`/`[!P]` when bottlenecked) + optional resource name (`showResourceNames`). (`FactoryNodeEditor.cpp:1287-1337`, `3389-3414`)
  2. **Middle column (Machine & Body):** Machine icon (`2 × fontSize` square), centered machine count, optional status badge (`[UNRESOLVED]`/`[BLOCKED]`/`[ERROR]`/`[WARN]`), optional recipe `setup` items (`<Resource> x<amount>`), post-solve metrics with `display: body`, and profile parameters with `ui.placement == Body` (expands middle width to ≥ 128 px). (`FactoryNodeEditor.cpp:1341-1470`)
  3. **Right column (Output pins):** Active output ports. Displays rate text + resource icon + optional resource name. Output icon gets an orange background when `excess_rate > 1e-4`, or a green background when unconnected with no excess; bottlenecked goal gets orange border/text. (`FactoryNodeEditor.cpp:1473-1529`)

### Connections (`FactoryNodeEditor::drawConnections()`, `src/editor/factory_planner/FactoryNodeEditor.cpp:1578-1588`)
- Thickness `1.5f`.
- Color: white (Dark theme) or black (Light theme); red (`0.95, 0.25, 0.25`) for `WireState::INVALID`; 45% alpha for `WireState::INACTIVE`.

### Schema-Driven Parameter Widgets (`FactoryNodeEditor::drawParameterWidget()`, `src/editor/factory_planner/FactoryNodeEditor.cpp:2825-3299`)
Used identically for node body (`placement: body`), Node Context Menu, Side Panel Node Properties, and Side Panel Project Globals:
- **Number:** `Slider` (bounded only, else falls back to `Drag`), `Drag`, `Input`, or `Stepper` (`-` button, `DragScalar`, `+` button). Live-solves during drag on graphs < 1000 nodes; batches into a single undo command on deactivation or `Enter`. (`FactoryNodeEditor.cpp:218-232`, `2900-3033`)
- **Int:** `Slider` (bounded only, else `Stepper`), `Stepper` (default), `Drag`, or `Input`; supports both `S32` and `S64`. (`FactoryNodeEditor.cpp:233-242`, `3035-3122`)
- **Bool:** `Checkbox` (immediate undoable command). (`FactoryNodeEditor.cpp:3124-3132`)
- **Enum / ResourceChoice:** `Combo` (with clipped `ImGuiListClipper`, option/resource icons, option tooltips) outside node body, or a `Button` opening deferred `##body_param_popup` inside node body. (`FactoryNodeEditor.cpp:2521-2650`, `3134-3210`)
- **Slots:** Wrapping row of `[<Option>]` / `[Empty]` chip buttons with option icons, opening `##slot_picker` or `##body_param_popup`. (`FactoryNodeEditor.cpp:2652-2734`, `3212-3295`)

### Hover Tooltips (`FactoryNodeEditor.cpp:1554-1575`)
Deferred outside canvas transform (`ed::Suspend()`, positioned at `MousePos + (15, 15)`):
- **Pin tooltip:** Resource name, Excess rate (if > 1e-4), active Constraint mode + value + saturation % / Bottlenecked tag, or unrated Push mode. (`FactoryNodeEditor.cpp:3420-3451`)
- **Node tooltip:** Node name, machine name, machine count, non-OK status & unresolved keys, eval/metric messages, setup items, and all enabled post-solve metrics with `display: tooltip`. (`FactoryNodeEditor.cpp:3453-3535`)
- **Enum / Slot / Parameter tooltips:** Parameter tooltip combined with selected option's label & tooltip. (`FactoryNodeEditor.cpp:2497-2518`, `3551-3581`)
- **Graph Totals tooltip:** Aggregate type (`Sum`/`Max`/`Min`) and contributing active node count. (`FactoryNodeEditor.cpp:3618-3623`)

### Viewport Culling & Async Icons
- **Quadtree culling:** Queries visible nodes (+100 px padding), always keeps dragged/selected/active-link-drag/active-param-edit nodes, adds 1-hop connection partners, and checks segment-vs-AABB intersection for long wires crossing the viewport. (`FactoryNodeEditor.cpp:872-945`, `1069-1226`)
- **Lazy icon loading:** `IconCache` resolves icons from `icons.pak` or loose PNGs asynchronously with optional cross-pack fallback and LRU eviction; keeps frame pacer awake while decoding/uploading. (`src/app/Application.cpp:173-201`, `1988-1991`, `FactoryNodeEditor.cpp:339`)

---

## 7. Graph Interactions & Services

| Feature | Behaviour | Implementation |
|---|---|---|
| **Interactive link creation / toggle-delete** | Drag from any pin to a compatible pin: shows green preview + `"+ Create Link"` if new, or red preview + `"- Remove Link"` if the connection already exists; incompatible pins reject in red. Dropping toggles the connection via `AddConnectionCommand` / `RemoveConnectionCommand`. | `src/editor/factory_planner/FactoryNodeEditor.cpp:1609-1642` |
| **Drag pin to empty canvas** | Shows `"Create Node"` label; releasing opens `"Create new node"` recipe picker filtered to recipes producing/consuming that pin's resource and auto-connects on selection. | `src/editor/factory_planner/FactoryNodeEditor.cpp:1643-1652`, `2165-2291` |
| **Undoable node dragging** | Tracks left-mouse drag on a node (when not hovering a pin) and commits `MoveNodeCommand` (single or `CompositeCommand` for multi-selection) on release. | `src/editor/factory_planner/FactoryNodeEditor.cpp:1692-1734` |
| **Interactive deletion** | Pressing `Delete` (or `Alt+Click` on a link) deletes selected links and nodes in a single `CompositeCommand` (`RemoveConnectionCommand` + `RemoveNodeCommand`). | `src/editor/factory_planner/FactoryNodeEditor.cpp:1657-1690` |
| **Copy / Cut / Paste / Paste Special** | App-wide `CopyBuffer` works across tabs of the same game (checks `game.id` or `game.name`, warns on mismatch). Filters out missing recipes, resolves preferred machines if invalid, and warns on partial/failed paste. `Paste Special` (`Ctrl+Shift+V`) additionally reconnects external wires when pasting in the source tab. | `src/editor/factory_planner/FactoryNodeEditor.cpp:530-693` |
| **Undo / Redo** | Command-pattern stack bounded by `settings.maxUndoHistory` (default 100). Covers: `AddNode`, `RemoveNode`, `AddConnection`, `RemoveConnection`, `Paste`, `ChangeNodeParam`, `SetPortConstraint`, `SetPortConstraintMode`, `MoveNode`, `ChangeMachine`, `ChangeRecipe`, `SetGlobalParam`, `SetRateUnit`, `SetDisplayPrecision`, and `CompositeCommand`. | `src/services/UndoRedoSystem.h:32-445`, `src/editor/factory_planner/FactoryNodeEditor.cpp:768-843` |
| **Background Auto-Save** | Periodically saves dirty editors that have a file path every `autoSaveIntervalMinutes` (clamped 1–60 min) when `autoSaveEnabled` is true; suspended while tab is in `"Unsaved Changes"` queue. | `src/editor/factory_planner/FactoryNodeEditor.cpp:404-411`, `src/app/Application.cpp:287-288` |
| **Live Solving** | Solves immediately after every graph/constraint/parameter edit; defers live-typing solves in pin/param inputs until commit when graph has ≥ 1000 nodes. | `src/editor/factory_planner/FactoryNodeEditor.cpp:833-841`, `1991`, `2013-2016`, `2428-2441` |

---

## 8. Enabled `imgui-node-editor` Library Behaviours

### Configuration & Style Overrides Applied by Factory Planner
- **Config (`src/editor/factory_planner/FactoryNodeEditor.cpp:305-315`, defaults in `external/imgui-node-editor/imgui_node_editor.h:115-139`):**
  - `DisableInternalFitView = true` (disables library's built-in `F` key; app handles `F` with >1000-node guard).
  - `AutoSaveEnabled = false`, `SettingsFile = nullptr`, all `Save*/Load*` callbacks `nullptr` (app persists camera & node positions inside `.fpp` via `SerializeSettingsToString()` / `ApplySettingsFromString()`).
  - `NavigateButtonIndex` = synced from `settings.navigationButtonIndex` (`1` = Right, `2` = Middle; default `2`).
  - Left at library defaults: `DragButtonIndex = 0` (Left), `SelectButtonIndex = 0` (Left), `ContextMenuButtonIndex = 1` (Right), `EnableSmoothZoom = false`, `CanvasSizeMode = FitVerticalView`.
- **Style (`src/editor/factory_planner/FactoryNodeEditor.cpp:318-330`, `src/app/Application.cpp:443-474`):**
  - `NodePadding = (2,6,2,6)`, `NodeRounding = 2.0f`, `PinRounding = 0.0f`, `NodeBorderWidth = 1.0f`, `HoveredNodeBorderWidth = 1.5f`, `SelectedNodeBorderWidth = 1.5f`, `PinRadius = 0.0f`, `PivotAlignment = (0.5, 0.5)`, `FlowDuration = 6.0f`.
  - Left at library defaults (`imgui_node_editor.h:233-287`): `LinkStrength = 100.0f`, `SourceDirection = (1,0)`, `TargetDirection = (-1,0)`, `ScrollDuration = 0.35f`, `FlowMarkerDistance = 30.0f`, `FlowSpeed = 150.0f`, `HighlightConnectedLinks = 0.0f`, `SnapLinkToPinDir = 0.0f`.
  - Theme colors applied for `"Dark"` and `"Light"`; when `showGrid == false`, `StyleColor_Grid` is set equal to `StyleColor_Bg`.

### Active Library Behaviours
| Behaviour | Details | Library Implementation |
|---|---|---|
| **Grid Snapping (Always On)** | Dragging nodes snaps to a hardcoded **16 px** grid (`p - fmod(p, 16.0f)`), using a pin-pivot alignment heuristic that picks the pin closest to a grid line on X and Y independently. Holding **`Alt`** temporarily disables snapping. No config toggle exists. | `external/imgui-node-editor/imgui_node_editor.cpp:4038-4080`, `external/imgui-node-editor/imgui_node_editor_internal.h:1496-1507` |
| **Selection (Click & Marquee)** | Left-click selects a node or link (nodes and links cannot be selected simultaneously). `Ctrl+Click` toggles membership. Left-drag on empty canvas draws a selection rectangle with `0.15 s` fade-out animation; `Ctrl+Drag` adds to selection; `Alt+Drag` selects links; `Shift+Drag` selects groups. Clicking background clears selection. Active node is brought to front in z-order. | `external/imgui-node-editor/imgui_node_editor.cpp:1399-1406`, `external/imgui-node-editor/imgui_node_editor.cpp:4119-4287` |
| **Node Dragging & Edge Auto-Pan** | Left-drag on a node moves it (and all other selected nodes if it is selected). While any drag action is active, moving the mouse outside the canvas rect auto-pans the viewport (`c_MaxMoveOverEdgeSpeed = 10.0f`, max distance `300.0f`). | `external/imgui-node-editor/imgui_node_editor.cpp:1187-1196`, `3612-3657`, `3953-4091` |
| **Link Dragging & Creation** | Left-drag starting on a pin clears selection and draws a live cubic Bezier preview from the pin to the mouse cursor (snapping endpoint to hovered pin when accepted). Hovering a pin triggers `QueryNewLink()`; hovering background triggers `QueryNewNode()`. | `external/imgui-node-editor/imgui_node_editor.cpp:4650-4968` |
| **Link Rendering** | All links are rendered as cubic Bezier curves using `LinkStrength = 100.0f` and horizontal pin tangents (`(1,0)` / `(-1,0)`). No waypoint support or alternative routing styles. | `external/imgui-node-editor/imgui_node_editor.h:244-246`, `external/imgui-node-editor/imgui_node_editor.cpp:898-936` |
| **Flow Animation** | `ed::Flow(linkId)` creates/reuses a `FlowAnimation` per link that samples the cubic Bezier at fixed arc-length steps (`max(FlowMarkerDistance * 0.5, 15.0)`), redraws the link with fading `StyleColor_Flow` (`2.0f` width), and draws filled circles (`radius 6→2`) spaced every `30 px` moving at `150 px/s` for `6.0 s`. Runs on every link with no zoom-out LOD culling. | `external/imgui-node-editor/imgui_node_editor.cpp:3130-3335` |
| **Camera Pan & Zoom** | Dragging with `NavigateButtonIndex` (Middle by default, or Right) pans the canvas. Mouse wheel zooms toward cursor across 18 discrete levels (`0.1, 0.15, 0.2, 0.25, 0.33, 0.5, 0.75, 1.0, 1.25, 1.5, 2.0, 2.5, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0`) with a `0.15 s` smooth animation (`EnableSmoothZoom` is `false`). `NavigateTo` animates over `ScrollDuration = 0.35 s`. | `external/imgui-node-editor/imgui_node_editor.cpp:3344-3544`, `3692-3769` |
| **Context Menus** | Right-click (`ContextMenuButtonIndex = 1`) press + release on the same target (Node, Pin, Link, or Background) triggers `Show*ContextMenu()`. Uses drag threshold `-1.0f` (ImGui default) when sharing Right button with navigation, or `1000.0f` when navigating with Middle button. | `external/imgui-node-editor/imgui_node_editor.cpp:4297-4432` |
| **Background Grid Drawing** | Draws 32 px canvas-space grid lines with alpha scaled by `zoom^2`. When `showGrid` is `false`, lines are still iterated and drawn in `StyleColor_Bg` color. | `external/imgui-node-editor/imgui_node_editor.cpp:1489-1510`, `src/app/Application.cpp:468-470` |
| **Deletion** | `Delete` key deletes selected objects; `Alt+Click` on a link deletes that link; deleting a node marks connected links as dead. | `external/imgui-node-editor/imgui_node_editor.cpp:4978-5059` |
| **Unused Library Subsystems *(still compiled/dispatched)*** | `ShortcutAction` (dispatched at `1372-1373`, never polled via `BeginShortcut()`), `SizeAction` & Groups (`1374-1375`, `3779-3949`, app never calls `ed::Group()`), `Config` file/callback persistence hooks (`SaveSettings`/`LoadSettings`/`SaveNodeSettings`/`LoadNodeSettings`), `crude_json` (only used by `SerializeSettingsToString`/`ApplySettingsFromString`), plus `examples/` and `docs/` directories. | `external/imgui-node-editor/imgui_node_editor.cpp:1370-1384`, `3779-3949`, `4442-4642` |

---

## 9. Settings Inventory

Persisted atomically in `<exe_dir>/app_settings.json` (`src/services/SettingsManager.h:25-47`, `src/services/SettingsManager.cpp:108-276`). Edited via `SettingsEditor` (`src/editor/settings_editor/SettingsEditor.cpp:73-355`).

### General (`SettingsEditor.cpp:73-176`)
| UI Label | JSON Key | Type & Default | Constraints / Control | Implementation |
|---|---|---|---|---|
| `Default Project Path` | `defaultProjectPath` | `path` (`<exe_dir>/projects`) | Text input (`1024` buffer) + async NFD `"Browse..."` folder picker. | `SettingsManager.h:29`, `SettingsManager.cpp:129-131`, `SettingsEditor.cpp:83-118` |
| `Game Data Path` | `gameDataPath` | `path` (`<exe_dir>/game_data`) | Text input + async NFD `"Browse..."` folder picker. Rescans packs for icon fallback on change. Overridden for session by `--game_data_dir` without clobbering saved value unless edited. | `SettingsManager.h:28`, `SettingsManager.cpp:81-104`, `126-128`, `SettingsEditor.cpp:122-156` |
| `Open previous projects on startup` | `restorePreviousSession` | `bool` (`true`) | Checkbox. | `SettingsManager.h:27`, `SettingsManager.cpp:132-134`, `SettingsEditor.cpp:160-163` |
| `Max Recent Files` | `maxRecentFiles` | `int` (`10`) | `InputInt`, UI clamped `1–50` (manager clamps `≥ 0`). | `SettingsManager.h:40`, `SettingsManager.cpp:77`, `173-175`, `SettingsEditor.cpp:167-173` |

### Editor (`SettingsEditor.cpp:177-232`)
| UI Label | JSON Key | Type & Default | Constraints / Control | Implementation |
|---|---|---|---|---|
| `Enable Auto-Save` | `autoSaveEnabled` | `bool` (`true`) | Checkbox. | `SettingsManager.h:36`, `SettingsManager.cpp:156-158`, `SettingsEditor.cpp:181-186` |
| `Auto-Save Interval (minutes)` | `autoSaveIntervalMinutes` | `int` (`5`) | `InputInt` (shown only when Auto-Save enabled), clamped `1–60`. | `SettingsManager.h:37`, `SettingsManager.cpp:74`, `159-161`, `SettingsEditor.cpp:189-200` |
| `Max Undo History` | `maxUndoHistory` | `int` (`100`) | `InputInt`, UI clamped `1–10000` (applies to newly opened editors). | `SettingsManager.h:39`, `SettingsManager.cpp:170-172`, `SettingsEditor.cpp:204-213` |
| `Navigate mouse button` | `navigationButtonIndex` | `int` (`2` = Middle) | Combo: `"Right"` (`1`) / `"Middle"` (`2`). Applied live to all open editors. | `SettingsManager.h:38`, `SettingsManager.cpp:78-80`, `162-169`, `SettingsEditor.cpp:217-223`, `Application.cpp:203-211`, `471-472` |
| `Show Debug Info` | `showDebug` | `bool` (`false`) | Checkbox; reveals extra ID/key debug sections in Node, Pin, and Link context menus. | `SettingsManager.h:35`, `SettingsManager.cpp:153-155`, `SettingsEditor.cpp:227-231`, `FactoryNodeEditor.cpp:1794`, `1939`, `2090`, `2134` |

### Appearance (`SettingsEditor.cpp:233-354`)
| UI Label | JSON Key | Type & Default | Constraints / Control | Implementation |
|---|---|---|---|---|
| `Theme` | `themeName` | `string` (`"Dark"`) | Combo: `"Dark"` / `"Light"`. Applied live to ImGui and all open node editors. | `SettingsManager.h:30`, `SettingsManager.cpp:135-137`, `SettingsEditor.cpp:237-248`, `Application.cpp:436-476` |
| `Show Grid in Node Editor` | `showGrid` | `bool` (`false`) | Checkbox. Applied live to all open node editors. | `SettingsManager.h:33`, `SettingsManager.cpp:147-149`, `SettingsEditor.cpp:251-254`, `Application.cpp:468-470` |
| `Show Resource Names in Node Editor` | `showResourceNames` | `bool` (`false`) | Checkbox; displays resource name text alongside pin icons/rates. | `SettingsManager.h:34`, `SettingsManager.cpp:150-152`, `SettingsEditor.cpp:256-260`, `FactoryNodeEditor.cpp:1329-1331`, `1520-1522` |
| `Fonts` (`Fonts###Selector`) | `fontName` | `string` (`"DroidSans.ttf"`) | Combo populated from loaded ImGui fonts (`assets/fonts/`). Applied on `Apply`. | `SettingsManager.h:31`, `SettingsManager.cpp:138-140`, `SettingsEditor.cpp:265-281`, `475-484` |
| `FontSizeBase` | `fontSize` | `float` (`18.0f`) | `SliderFloat` `8–32` (`%.0f`). Applied on `Apply` via `_NextFrameFontSizeBase`. | `SettingsManager.h:32`, `SettingsManager.cpp:141-146`, `SettingsEditor.cpp:283-288`, `485` |
| `Use icons from other game packs when missing` | `icon_fallback.enabled` | `bool` (`false`) | Checkbox; enables cross-pack icon lookup by exact ID then display name. | `SettingsManager.h:11-16`, `46`, `SettingsManager.cpp:185-189`, `SettingsEditor.cpp:293-300` |
| `Fallback game priority` + `Rescan` | `icon_fallback.order` | `string[]` (`[]`) | Scrollable list (`150 px`) of installed game IDs with `"Up"` / `"Down"` reorder buttons (disabled when fallback unchecked) and `"Rescan"` button. | `SettingsManager.cpp:11-48`, `190-201`, `SettingsEditor.cpp:303-353`, `389-416` |

### Non-UI Persisted Settings (automatically saved/restored)
| JSON Key | Type & Default | Purpose | Implementation |
|---|---|---|---|
| `windowWidth` | `int` (`1280`, min `640`) | Main OS window width (saved when not maximized). | `SettingsManager.h:42`, `SettingsManager.cpp:75`, `176-178`, `main.cpp:130`, `310-315` |
| `windowHeight` | `int` (`720`, min `480`) | Main OS window height (saved when not maximized). | `SettingsManager.h:43`, `SettingsManager.cpp:76`, `179-181`, `main.cpp:131`, `310-315` |
| `windowMaximized` | `bool` (`false`) | Main OS window maximized state. | `SettingsManager.h:44`, `SettingsManager.cpp:182-184`, `main.cpp:132`, `150-152`, `307-308` |
