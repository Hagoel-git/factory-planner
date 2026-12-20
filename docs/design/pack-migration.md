# Game Data Pack Migration & Recipe Replacement — Design Spec

This document specifies in-app **Game Data Pack Migration** (switching or upgrading an existing `.fpp` project to a different GameData v4 package, e.g. `GTNH 2.9.2` → `2.9.3`) and the companion **"Replace Recipe..."** workflow for repairing unresolved or outdated recipe nodes.

---

## 0. Summary & Locked Decisions

| # | Topic | Decision |
|---|---|---|
| **M1** | Target pack filtering | Default to packs sharing the project's `game.id` (excluding the currently loaded manifest). Provide an opt-in **"Show packs from other games (different game ID)"** checkbox with an explicit warning when a different `game.id` is selected. |
| **M2** | Reordered recipe ports | Match stored ports by `slot_key` first. If the resource at a stored `slot_key` changed *and* the old resource appears at a **unique** unmatched new slot of the same direction on that recipe, remap the port ID (and its wires/constraints) to the matching slot and report it in the preview. Otherwise keep strict `slot_key` matching (mismatched wires remain visible as `INVALID`). |
| **M3** | File safety & Save behavior | Migrate **in-place** in the open tab, mark the project dirty, and **suspend autosave** until the first explicit user Save. Provide an optional **"Create backup before saving"** checkbox (`<stem>.<old_ver>.fpp.bak`, default ON when the project exists on disk) and a **"Migrate & Save Copy..."** action right next to **Migrate**. |
| **M4** | Undo / Redo | Clear the undo/redo stack on pack migration (avoiding cross-schema command replay hazards; recovery is via unsaved close or the `.bak` file). |
| **M5** | Upgrade discovery | Purely manual (`File → Migrate / Switch Game Data...` and clicking the Status Bar active-pack button). No automatic "newer version" badge, toast, or popup — `data_version` is free text and version ordering cannot be assumed. |
| **M6** | Post-migration repair | Include **"Replace Recipe..."** in the Inspector and node context menu (for both `UNRESOLVED` and normal recipe nodes), reusing the existing recipe picker while preserving matching ports/wires/constraints/compatible params and supporting full Undo/Redo. |
| **M7** | Preview loading | Explicit **"Analyze / Preview"** button (synchronous pack load + dry-run for now). Leaves the UI clean for the future app-wide async loader & activity-bar task system. |
| **M8** | CLI scope | App-only for now. Core migration and reporting live in a headless `ProjectMigrator` in `src/core/graph/` (no ImGui/GL dependency) so tests cover it directly and a future CLI command can reuse it unchanged. |

---

## 1. Scope & Non-Goals

### In scope
1. Headless `ProjectMigrator` (`src/core/graph/ProjectMigrator.{h,cpp}`) performing dry-run migration, M2 reordered-port rescue, alias resolution on `preferred_machines`, and structured impact reporting.
2. In-app **Migrate / Switch Game Data** modal reachable from `File → Migrate / Switch Game Data...` and the Status Bar pack button.
3. Safe in-place migration on `FactoryNodeEditor` (cache/index/icon/panel refresh, autosave suspension, first-save backup creation, and **Migrate & Save Copy...**).
4. Wire-preserving **Replace Recipe...** on both `UNRESOLVED` and normal recipe nodes (graph API, Undo/Redo symmetry, Inspector + context menu + Recipe Picker `ReplaceNode` mode).
5. Fixing an existing serialization bug discovered during design in `FactoryGraph::serialize()` where `"muted"` on unresolved non-`local_only` nodes is erroneously erased (`src/core/graph/FactoryGraph.cpp:2587-2595`).

### Non-goals (for this task)
- Background/async pack loading or progress bars (deferred to the app-wide async task runner).
- Automatic version comparison (`2.9.2 < 2.9.3`) or startup "upgrade available" notifications (M5).
- Fuzzy/heuristic cross-pack recipe matching beyond `GameData::id_aliases` (manual repair uses **Replace Recipe...**).
- Batch CLI migration in `gamedata_tool` (M8).
- Migrating `CopyBuffer` contents across incompatible packs (clipboard paste continues to resolve against the target editor's active pack).

---

## 2. Headless Migration Engine (`src/core/graph/ProjectMigrator.{h,cpp}`)

`ProjectMigrator` operates purely on `FactoryGraph` and `std::shared_ptr<const GameData>`, with zero UI or OpenGL dependencies.

### 2.1 Data Structures

```cpp
struct MigrationOptions {
    bool allow_different_game_id = false; // M1: permit migrating when target.game.id != source.game.id
    bool remap_reordered_ports = true;    // M2: rescue ports when recipe I/O slot order changed
};

struct MigrationNodeRef {
    uint64_t node_id = 0;
    uint64_t subgraph_id = kRootSubgraphId;
    std::string node_name;
    std::string subgraph_path; // e.g. "Root / Petrochem"
};

struct UnresolvedNodeInfo {
    MigrationNodeRef node;
    NodeKind kind = NodeKind::Recipe;
    std::string recipe_key;
    std::string machine_key;
    std::string resource_key; // For virtual terminals
    bool was_already_unresolved = false;
};

struct RemappedPortInfo {
    MigrationNodeRef node;
    uint64_t port_id = 0;
    std::string old_slot_key;
    std::string new_slot_key;
    std::string resource_key;
};

struct MachineFallbackInfo {
    MigrationNodeRef node;
    std::string old_machine_key;
    std::string new_machine_key;
};

struct WireImpactInfo {
    uint64_t connection_id = 0;
    uint64_t from_node_id = 0;
    uint64_t to_node_id = 0;
    WireState state = WireState::OK; // Invalid or Inactive
    std::string from_resource;
    std::string to_resource;
};

struct MigrationReport {
    std::string source_game_id;
    std::string source_game_name;
    std::string source_data_version;
    std::string target_game_id;
    std::string target_game_name;
    std::string target_data_version;
    bool game_id_changed = false;

    // Summary counts
    size_t total_nodes = 0;
    size_t resolved_unchanged = 0;
    size_t resolved_via_alias = 0;       // Recipe, machine, or virtual resource resolved through id_aliases
    size_t newly_resolved_nodes = 0;     // Previously is_unresolved, now resolved in target pack
    size_t newly_unresolved_nodes = 0;   // Previously resolved, now is_unresolved
    size_t still_unresolved_nodes = 0;   // Unresolved in both source and target
    size_t removed_port_slots = 0;       // Stored slots that became inactive unresolved ports
    size_t added_port_slots = 0;         // New slots present in target recipe/profile
    size_t unknown_params_preserved = 0;
    size_t unknown_globals_preserved = 0;
    size_t preferred_machines_aliased = 0;
    size_t preferred_machines_dropped = 0;

    // Detailed lists for collapsible preview sections
    std::vector<UnresolvedNodeInfo> unresolved_nodes;
    std::vector<RemappedPortInfo> remapped_ports;
    std::vector<MachineFallbackInfo> machine_fallbacks;
    std::vector<WireImpactInfo> broken_wires; // INVALID or INACTIVE wires after migration
    std::vector<std::string> warnings;        // Load warnings from deserialization
    std::vector<GraphProblem> problems;       // Full GraphDiagnostics on the migrated graph

    bool hasErrors() const;   // newly_unresolved_nodes > 0 || any INVALID wire || any Error problem
    bool hasWarnings() const; // machine_fallbacks, remapped_ports, unknown params/globals, warnings, etc.
};

struct MigrationResult {
    bool ok = false;
    std::string error;
    std::unique_ptr<FactoryGraph> migrated_graph; // Ready to swap into editor on Apply
    MigrationReport report;
};
```

### 2.2 Dry-Run / Preview Pipeline (`ProjectMigrator::migrate`)

```cpp
MigrationResult migrate(const FactoryGraph& source,
                        std::shared_ptr<const GameData> targetGameData,
                        const MigrationOptions& options = {});
```

1. **Validate inputs:**
   - Reject null/empty `targetGameData`.
   - If `source.getGameData().game.id != targetGameData->game.id`:
     - If `!options.allow_different_game_id`, return `{ok = false, error = ...}`.
     - Otherwise set `report.game_id_changed = true`.
2. **Capture source metadata before serialization:**
   - Record per-node baseline: `is_unresolved`, `selected_recipe_key`, `machine_key`, `virtual_resource_key`, `subgraph_id`, `name`, and per-port map `{slot_key -> (port_id, effective_resource_key, is_input)}`.
   - For any unresolved source port whose `port.resource_key` is empty, infer its effective resource from attached peer ports or `Connection::resource_key` (if unambiguous).
   - Record `source.getPreferredMachines()`.
3. **Serialize source graph:**
   - `nlohmann::json graphJson = source.serialize();`
   - If `options.allow_different_game_id && report.game_id_changed`, rewrite `graphJson["game"]["id"] = targetGameData->game.id` so `FactoryGraph::deserialize()` accepts it.
   - Resolve `graphJson["preferred_machines"]` through `targetGameData->resolveMachineId(...)`:
     - Keep resolved machines that exist in `targetGameData` (deduplicated, order preserved).
     - Increment `preferred_machines_aliased` when `resolved != raw`, and `preferred_machines_dropped` when not found in `targetGameData`.
4. **M2 Reordered-Port Pre-Pass (on `graphJson["nodes"]` before deserializing):**
   - When `options.remap_reordered_ports` is enabled, for each Recipe node JSON in `graphJson["nodes"]` whose recipe resolves in `targetGameData` to `targetRecipe`:
     - Determine the node's target machine & profile (same logic as `deserializeNode`) and build the target `expectedSlots` list: `(slot_key, target_resource_key, is_input)`.
     - Only inspect slots that actually exist in `node_json["ports"]` and have a known non-empty source resource `oldRes` (resolved via `targetGameData->resolveResourceId(oldRes)`).
     - Classify each stored slot `(oldSlot, portId, oldRes, isInput)`:
       - **Anchored:** `oldSlot` exists in `expectedSlots` with the same direction and (`targetRes == oldRes` or `targetRes.empty()`). Mark both `oldSlot` and that expected slot as claimed.
       - **Candidate for rescue:** `oldSlot` either no longer exists in `expectedSlots` OR `expectedSlots[oldSlot].targetRes != oldRes`.
     - For each candidate `(oldSlot, portId, oldRes, isInput)`:
       - Find all **unclaimed** target slots in `expectedSlots` with the same direction and `targetRes == oldRes`.
       - If there is **exactly one** such unclaimed target slot `newSlot` (and no other candidate competes for `oldRes` in the same direction — i.e., a **unique** 1-to-1 match):
         - Move `portId` in `node_json["ports"]` from `oldSlot` to `newSlot`.
         - Record a `RemappedPortInfo` entry in `report.remapped_ports`.
         - Mark `newSlot` as claimed.
       - Otherwise leave `oldSlot` untouched in `node_json["ports"]` so `deserializeNode` falls back to strict `slot_key` matching (producing an `INVALID` wire or unresolved port rather than guessing ambiguously).
   - Because `node_json["ports"]` stores `{slot_key -> port_id}` and `port_constraints` / `connections` are keyed by `port_id`, moving `port_id` to `newSlot` automatically preserves every wire, crossing waypoint, portal position, and port constraint without touching `connections`!
5. **Deserialize into fresh `FactoryGraph`:**
   - Create `auto migrated = std::make_unique<FactoryGraph>(targetGameData);`
   - Call `migrated->deserialize(graphJson, targetGameData);`
   - `deserialize()` automatically runs `evaluateAllNodes()`, `deserializeCrossingWaypoints()`, and `pruneOrphanedRoutingData()`.
6. **Build `MigrationReport`:**
   - Diff every node in `migrated` against the source baseline to classify `resolved_unchanged`, `resolved_via_alias`, `newly_resolved_nodes`, `newly_unresolved_nodes`, `still_unresolved_nodes`, `unresolved_nodes`, `machine_fallbacks`, `added_port_slots`, `removed_port_slots`, `unknown_params_preserved`, `unknown_globals_preserved`.
   - Scan connections in `migrated` for `WireState::INVALID` or `WireState::INACTIVE` to populate `broken_wires`.
   - Run `collectGraphDiagnostics(*migrated, nullptr)` to populate `report.problems`.
   - Copy `migrated->getLoadWarnings()` into `report.warnings`.
   - Return `MigrationResult{true, "", std::move(migrated), std::move(report)}`.

> **Key property:** `MigrationResult` owns the already-migrated `FactoryGraph` (which shares `targetGameData`). Clicking **Migrate** in the modal simply moves `migrated_graph` into the active `FactoryNodeEditor` — no duplicate load or deserialize!

### 2.3 Serialization Bug Fix (`FactoryGraph::serialize`)

In [FactoryGraph.cpp](file:///home/hagoel/Projects/factory-planner/src/core/graph/FactoryGraph.cpp#L2587-L2595):
```cpp
if (node.muted) {
    node_json["muted"] = true;
} else {
    node_json.erase("muted");
}
if (node.local_only) {
    node_json["local_only"] = true;
} else {
    node_json.erase("local_only");
}
```
(Fixes the misplaced `else { node_json.erase("muted"); }` currently attached to `if (node.local_only)`.)

---

## 3. Editor & Application Integration

### 3.1 Entry Points (Decision M5 — Purely Manual)

1. **Menu bar (`Application.cpp`):**
   - Under `File`, between `Save All` and `Close Active` (or right after `Open`):
     `Migrate / Switch Game Data...` (enabled iff `hasOpenProjects`).
2. **Status Bar (`Application.cpp:789-796`):**
   - Replace the static `ImGui::TextUnformatted(packLabel.c_str())` with a subtle clickable status-bar button (matching the existing rate-unit / precision / zoom status-bar buttons).
   - Tooltip:
     ```
     Active pack: <Name> (<data_version>)
     ID: <game.id>
     Click to switch or migrate game data pack
     ```
   - Clicking opens the Migrate / Switch Game Data modal for the active editor.
   - No automatic version comparison, no "update available" icon, no popup on project open.

### 3.2 Migration Modal UX (`Application::drawMigratePackModal`)

Modal title: **`Migrate / Switch Game Data`** (centered, resizable, ~680×560 scaled by DPI).

When opened:
- Call `activeEd->commitPendingEdits()` so any in-progress numeric/formula edit is captured.
- Re-scan `SettingsManager::instance().getSettings().gameDataPath` (`scanForGameData`) so newly added packs (e.g. `GTNH-2.9.3`) appear immediately without restarting the app.
- Reset modal state: clear any prior preview result, default `createBackupBeforeSave = !activeEd->getProjectFilePath().empty()`, `showOtherGames = false`, `remapReorderedPorts = true`.

Layout top-to-bottom:
1. **Current Project & Pack Header:**
   - `Project:` `<editor name>` (`<file path>` or *(unsaved)*)
   - `Current pack:` `<game.name> <data_version>` (`id: <game.id>`)
2. **Target Pack Selector:**
   - Filter checkbox: `Show packs from other games (different game ID)` (default OFF, Decision M1).
   - Scrollable list (`ImGui::BeginChild`, ~140 px tall) of candidate packs:
     - Excludes the exact currently loaded manifest path (`weakly_canonical` match).
     - When `showOtherGames == false`, shows only packs with `pkg.uuid == currentGameId` (sorted naturally as returned by `scanForGameData`). If none exist, shows a clear hint: *"No other packs found for '<game.id>' in <gameDataPath>. Place the new pack there and click Rescan, or enable 'Show packs from other games'."* + a **Rescan** button.
     - When `showOtherGames == true`, shows all scanned packs grouped by game name (same tree style as New Project), tagging different-`game.id` entries clearly.
   - If the selected target has a different `game.id`, show an inline warning banner:
     *"Warning: Target pack has a different game ID ('<target>' vs '<current>'). Recipes or resources that don't share IDs or aliases will become UNRESOLVED."*
   - Options row + action button (Decision M7):
     - Checkbox: `Remap reordered recipe ports by resource` (default ON, Decision M2).
     - Button: **`Analyze / Preview`** (enabled when a target pack is selected and not yet analyzed for the current `(targetPath, remapReorderedPorts)` pair).
     - Changing the selected pack or toggling `remapReorderedPorts` invalidates the cached preview so stale reports can never be applied.
3. **Impact Preview Pane (`ImGui::BeginChild`, flexible height):**
   - Before clicking **Analyze / Preview**: muted placeholder *"Select a target pack and click 'Analyze / Preview' to inspect how this project migrates before making changes."*
   - If target pack failed to load (`GameDataManager::loadFromFile` returned false): red error box showing the pack validation error(s).
   - Once analyzed, show:
     - **Status banner:**
       - Green: *"Clean migration — all N nodes and wires resolved cleanly."*
       - Yellow: *"Migration ready with warnings (M machine fallbacks, R remapped ports, P preserved params...)"*
       - Red/Orange: *"Migration has issues: U unresolved nodes, W broken wires (all preserved safely for manual repair)."*
     - **Summary metrics grid:** Resolved unchanged, Resolved via alias, Newly recovered, Unresolved (new / existing), Remapped ports, Machine fallbacks, Broken/inactive wires, Preserved unknown params/globals.
     - **Collapsible detail sections** (`ImGui::CollapsingHeader`, shown only when non-empty):
       - `Unresolved Nodes (N)` — table: Node, Subgraph, Missing Recipe / Machine / Resource, Status (`New` vs `Pre-existing`).
       - `Remapped Ports (N)` — table: Node, Old Slot → New Slot, Resource.
       - `Machine Fallbacks (N)` — table: Node, Old Machine → New Machine.
       - `Broken / Inactive Wires (N)` — table: Wire ID, State (`INVALID`/`INACTIVE`), From Resource → To Resource.
       - `Load Warnings (N)` — bullet list of `report.warnings`.
4. **Footer Controls (Decision M3):**
   - Checkbox (shown when the project has an existing file on disk):
     `Create backup (<stem>.<old_ver>.fpp.bak) before first save` (default ON).
   - Buttons (right-aligned):
     - **`Migrate`** — enabled only when a valid preview exists for the currently selected target. Applies in-place to the active tab and closes the modal.
     - **`Migrate & Save Copy...`** — enabled only when a valid preview exists. Opens the native Save File dialog pre-populated with `<stem>_<target_ver>.fpp` (sanitized), saves the migrated graph to the chosen path (using the active editor's current Root camera), and opens that saved copy in a new tab (or switches to it if user prefers — see §3.4 below), leaving the original tab and `.fpp` file completely untouched!
     - **`Cancel`** — discards the preview and closes the modal.

### 3.3 Applying In-Place Migration (`FactoryNodeEditor::applyMigration`)

```cpp
bool FactoryNodeEditor::applyMigration(
    MigrationResult&& result,
    bool createBackupBeforeFirstSave);
```

Steps executed on `Migrate`:
1. Commit pending edits and close transient editor popups (recipe picker, context menus, port chooser, proxy pin popover, rename popup).
2. Capture `oldIconPackageId = m_iconPackageId` and `oldVersion = m_graph->getGameData().game.data_version` and `oldGameId = m_graph->getGameData().game.id`.
3. Clear editor interaction state:
   - `m_undoRedoManager.clear()` (Decision M4).
   - Clear selection (`m_selectedNodeIds`, `m_selectedSubgraphIds`, `m_selectedPortalIds`, `m_selectedLinkIds`), pending edit buffers, drag state, and `ed::ClearSelection()`.
4. Swap graph:
   - `m_graph = std::move(result.migrated_graph);`
   - Preserve `m_rootCamera`.
   - Validate `m_activeSubgraphId` (keep if Root or still exists in `m_graph`, else reset to Root) and sanitize `m_navHistory` / `refreshAncestorFallbackChain()`.
5. Refresh pack-derived subsystems:
   - `m_iconPackageId = IconCache::instance().registerPackage(m_graph->getGameData());`
   - `m_resolvedTotalsSectionDefs = resolveTotalsSections(m_graph->getGameData());`
   - `m_customPanelCaches.assign(m_graph->getGameData().panels.size(), CachedScopedPanel{});`
   - Rebuild `m_recipeSearchIndex = gamedata::RecipeSearchIndex::build(m_graph->getGameData());`
   - Invalidate cached canvas view / totals / explorer / problems, rebuild quadtree (`m_quadtreeNeedsRebuild = true`), and call `runSolve(true)`.
6. File safety & autosave (Decision M3):
   - Set `m_isDirty = true`.
   - Set `m_autosaveSuspended = true` (prevents autosave from silently overwriting the pre-migration `.fpp` on disk while the user inspects/repairs the migrated graph).
   - If `createBackupBeforeFirstSave && !m_projectFilePath.empty() && std::filesystem::exists(m_projectFilePath)`:
     - Record `m_pendingBackupSourceVersion = oldVersion` (sanitized for filenames) and `m_pendingMigrationBackup = true`.
7. Application-level cleanup after `applyMigration()` returns:
   - If `!oldIconPackageId.empty() && oldIconPackageId != newIconPackageId`, invalidate `oldIconPackageId` in `IconCache` if no other open tab uses it.
   - Reconcile `m_packPanelOpen` for the new `GameData::panels` (initialize `default_open` for any newly introduced panels).
   - If `report.hasErrors() || report.hasWarnings()`, automatically open the **Problems** dock panel (`m_showProblems = true`) when `report.problems` is non-empty, and post a summary `NotificationManager` toast (`Info` if clean, `Warning` if problems remain).

### 3.4 First-Save Backup & Autosave Resume Behavior

When `FactoryNodeEditor::save()` runs and `m_pendingMigrationBackup` is true:
1. Build backup path in the same directory as `m_projectFilePath`:
   - `<stem>.<sanitized_old_ver>.fpp.bak` (if `old_ver` is empty, `<stem>.fpp.bak`).
   - If that file already exists, append `.1`, `.2`, ... so an earlier backup is never clobbered.
2. Copy `m_projectFilePath` → backup path (`std::filesystem::copy_file`).
   - If backup creation fails, log an error, notify the user, and abort the save so the original file is not overwritten without the requested backup.
3. Proceed with normal atomic `ProjectIO::saveProject(...)`.
4. On successful save:
   - Clear `m_pendingMigrationBackup = false`.
   - Resume autosave: `m_autosaveSuspended = false` and reset `m_nextAutosaveTime`.
   - Notify user of both save and backup path.

When `saveAs(newPath, mode)` runs:
- If `newPath` resolves to the *same* canonical path as `m_projectFilePath`, perform the backup step above before overwriting.
- If `newPath` is a *different* file:
  - In `SaveAsMode::SwitchToNewFile`: original file is untouched, so clear `m_pendingMigrationBackup = false` and resume autosave for the new file.
  - In `SaveAsMode::KeepCurrentFile` (Save a Copy): leave `m_pendingMigrationBackup` and `m_autosaveSuspended` intact for the original tab.

When **`Migrate & Save Copy...`** runs from the modal:
1. Open NFD Save Dialog with default filename `<stem>_<sanitized_target_ver>.fpp` in the original project's directory.
2. Save `result.migrated_graph` directly to the chosen path via `ProjectIO::saveProject(chosenPath, *result.migrated_graph, nullptr, &currentRootCamera)`.
3. Open `chosenPath` in a new editor tab via `createNewEditor(targetManifestPath, chosenPath, chosenPath.stem().string())` (keeping the original tab completely untouched).
   - Edge case: if the user overwrites an already-open tab's path, reject with an error notification (consistent with `validateNewEditor`).

---

## 4. Companion Feature: "Replace Recipe..." (Decision M6)

### 4.1 Graph-Level Port-Preserving Replacement

Add a dedicated method (or upgrade `FactoryGraph::setNodeRecipe` with a `preserve_matching_ports` mode; adding `FactoryGraph::replaceNodeRecipe(...)` keeps existing `addNode()` callers simple and explicit):

```cpp
struct ReplaceRecipeResult {
    bool ok = false;
    size_t preserved_ports = 0;
    size_t preserved_connections = 0;
    size_t dropped_connections = 0;
};

ReplaceRecipeResult replaceNodeRecipe(
    uint64_t node_id,
    const std::string& recipe_key,
    const std::unordered_map<std::string, uint64_t>& preassigned_port_ids = {},
    std::string preferred_machine_key = "");
```

Behavior on `node_id` (allowed on **both** normal recipe nodes and `is_unresolved == true` recipe nodes; rejected on virtual terminals):
1. Validate target `recipe = m_gameData->findRecipe(recipe_key)` exists.
2. Snapshot old node info:
   - Determine whether `node->name` should auto-update: `shouldAutoRename` is true iff `node->name` is empty, equals `"Unresolved"`, equals `oldRecipeKey`, or equals `oldRecipe->name` (when `oldRecipe` exists). If the user gave the node a custom name (e.g. `"Sulfuric Acid Stage 2"`), preserve it!
   - For every old input port and old output port, compute its **effective resource**:
     1. `m_gameData->resolveResourceId(port.resource_key)` if `port.resource_key` is non-empty;
     2. Otherwise (typical for `UNRESOLVED` nodes where `port.resource_key` is empty), inspect all connections attached to `port.id`: take the non-empty resolved `resource_key` from the peer port on the other end of the wire, falling back to `m_gameData->resolveResourceId(conn.resource_key)`. (If multiple wires disagree on resource, pick the first valid peer port resource; any mismatched wire will still be dropped or marked invalid cleanly.)
3. Select machine:
   - If `preferred_machine_key` is non-empty and compatible with `recipe_key`, use it.
   - Else if `oldMachineKey` (resolved via `resolveMachineId`) is compatible with `recipe_key`, keep it.
   - Else use `resolvePreferredMachine(visibleOrCompatibleMachines)` (same logic as `setNodeRecipe`).
4. Migrate params:
   - Call `migrateNodeParams(*node, oldMachineKey, oldRecipeKey, node->machine_key, recipe_key)`.
   - Clear `node->is_unresolved = false` and `node->unresolved_json = nlohmann::json::object()`.
5. Build new expected slots `(slot_key, resource_key, is_input)` from `recipe->in`, `profile->extra_ports (in)`, `recipe->out`, `profile->extra_ports (out)`.
6. **Port matching & reuse** (separately for inputs and outputs):
   - **Pass 1 (Exact slot + resource):** Match an old port to a new slot if `old.slot_key == new.slot_key` and `old.effective_res == new.resource_key` (and `new.resource_key` is non-empty).
   - **Pass 2 (Resource match):** For remaining unmatched old ports with non-empty `old.effective_res`, match to the first unclaimed new slot in the same direction with `new.resource_key == old.effective_res`.
   - **For every matched pair `(oldPortId -> newSlot)`:**
     - Reuse `oldPortId` in place! Update `port->slot_key = newSlot.slot_key`, `port->resource_key = newSlot.resource_key`, `port->is_unresolved = false`, `port->active = true`.
     - Existing `user_constraint`, `constraint_mode`, attached `Connection`s (updating `conn.resource_key = newSlot.resource_key` on output connections), crossing waypoints, and portal positions remain intact.
     - Validate each attached connection on that reused port: if its peer port has a non-empty, *different* `resource_key` (could happen if an unresolved port had conflicting wires), remove that incompatible wire and count it in `dropped_connections`.
   - **For every unmatched new slot:**
     - Create a new port via `addPort(newSlot.resource_key, node_id, newSlot.slot_key, findPreassigned(newSlot.slot_key))`.
   - **For every unmatched old port:**
     - Remove it via `removePort(oldPortId)` (which cleanly removes its attached connections).
7. Rebuild `node->input_ports` and `node->output_ports` in new slot order, update `node->name` if `shouldAutoRename`, call `evaluateNode(node_id)`, `updateWireStates()`, `pruneOrphanedRoutingData()`, and bump `m_topologyGen`.

### 4.2 Undo / Redo Symmetry (`ChangeRecipeCommand`)

Update `ChangeRecipeCommand` and `restoreNodeSnapshot` in [UndoRedoSystem.h](file:///home/hagoel/Projects/factory-planner/src/services/UndoRedoSystem.h#L945-L968) / [UndoRedoSystem.cpp](file:///home/hagoel/Projects/factory-planner/src/services/UndoRedoSystem.cpp#L1300-L1443):
1. In `restoreNodeSnapshot`: also restore `node->name = beforeNode.name;` (currently omitted!).
2. In `ChangeRecipeCommand`:
   - Add optional `std::string preferredMachine` constructor parameter (so picking a specific machine in the recipe picker during replacement is preserved on Redo).
   - Capture any `CrossingWaypoint` entries referencing dropped connections before executing `replaceNodeRecipe(...)`, and restore them on `undo()` so cross-subgraph wires round-trip with zero waypoint loss.
   - Record only **newly created** port IDs (not reused old port IDs) in `m_addedPortIds`, matching `ChangeMachineCommand`'s pattern so Redo assigns identical port IDs.
   - Call `graph.replaceNodeRecipe(nodeId, newRecipe, m_addedPortIds, preferredMachine)` in `execute()`.

### 4.3 UI Wiring (`FactoryNodeEditor`)

1. **Inspector panel:**
   - For an **`UNRESOLVED` recipe node**: render an inline error callout showing the missing recipe/machine key(s) and a prominent **`Replace Recipe...`** button right under the header.
   - For a **normal recipe node**: render a compact **`Replace...`** button on the Recipe row (alongside the recipe name & craft time).
   - Not shown for virtual terminals (`ResourceSource` / `ResourceSink`).
2. **Node right-click context menu:**
   - Add **`Replace Recipe...`** menu item for recipe nodes (both resolved and unresolved).
3. **Recipe Picker `ReplaceNode` mode:**
   - Add `std::optional<uint64_t> m_recipePickerReplaceNodeId` to `FactoryNodeEditor`.
   - When opening the Recipe Picker in Replace mode:
     - Clear `m_selectedPortId` and `m_recipePickerProxyContext` (so pin-drag context doesn't interfere).
     - Show a compact header strip at the top of the picker: `Replacing recipe for: <node name>` (with the unresolved recipe ID shown muted if unresolved).
     - Hide the virtual-terminal `Import` / `Export` creation buttons.
     - Pre-populate search? Leave search empty (focused immediately so the user can type right away), OR offer a small clickable chip to search by the old node name / first connected resource.
   - When the user selects a recipe (and optional machine badge/click) in Replace mode:
     - Execute `ChangeRecipeCommand(targetNodeId, oldRecipeKey, selectedRecipeKey, selectedMachineKey)`.
     - Close the picker and reset `m_recipePickerReplaceNodeId.reset()`.
     - Show a subtle toast only if connections were dropped (e.g. `"Replaced recipe (kept 3 wires, removed 1 incompatible wire)"`), or silently succeed if all wires matched.
   - Closing/cancelling the picker resets `m_recipePickerReplaceNodeId.reset()`.

---

## 5. Verification & Test Plan

### 5.1 Headless Unit Tests (`tests/test_pack_migration.cpp`)
1. **Clean version bump (`1.0` → `2.0`):** all nodes, ports, connections, constraints, subgraphs, crossing waypoints, globals, and params survive identically; `report.hasErrors() == false && !report.hasWarnings()`.
2. **ID alias resolution:** renamed recipes (`rec@`), machines (`mac@`), resources (`res@`), `preferred_machines`, virtual terminals, subgraph icons, and proxy-pin crossing waypoints resolve cleanly; `resolved_via_alias` and `preferred_machines_aliased` match expected counts.
3. **M2 reordered-port rescue:**
   - Recipe inputs swapped (`[A, B]` → `[B, A]`): wires, port IDs, and constraints remap cleanly to the new slots; `remapped_ports` reports both remaps; all wires stay `WireState::OK`.
   - Ambiguous duplicate resources (`[A, A]`): does *not* guess ambiguously; falls back safely.
   - Truly changed resource (`[A]` → `[C]`): does not remap; wire becomes `INVALID` and appears in `broken_wires`.
4. **Unresolved node lifecycle:**
   - Missing recipe/machine/virtual-resource in target pack → preserved as `UNRESOLVED` with verbatim JSON, counted in `newly_unresolved_nodes` & `unresolved_nodes`.
   - Re-migrating back (or to a pack that re-adds/aliases the recipe) → node recovers (`newly_resolved_nodes == 1`), wires reconnect cleanly.
   - Regression test for unresolved node `muted == true` serialization fix.
5. **Machine fallback & param/global preservation:** incompatible machine falls back to preferred/first compatible machine (`machine_fallbacks`); unknown params/globals preserved in `unresolved_params`/`unresolved_globals`; new params receive defaults.
6. **Cross-`game.id` guard (M1):** rejected when `allow_different_game_id == false`; permitted with `game_id_changed == true` when `allow_different_game_id == true`.
7. **Recipe replacement (`replaceNodeRecipe`) + Undo/Redo (M6):**
   - Replacing a normal node's recipe preserves matching input/output ports, wires, constraints, and custom node name; auto-updates default node name; drops only incompatible wires.
   - Replacing an `UNRESOLVED` node's recipe infers resource from connected peer ports / `conn.resource_key`, reattaches matching wires, and clears `is_unresolved`.
   - `ChangeRecipeCommand` undo + redo restores exact node name, `is_unresolved` state, ports, constraints, connections, and crossing waypoints.

### 5.2 Application Lifecycle Tests (`tests/test_application.cpp`)
- In-place migration (`applyMigration`) marks editor dirty, clears undo stack, suspends autosave, updates `m_iconPackageId` and `RecipeSearchIndex`, writes `<stem>.<old_ver>.fpp.bak` on first explicit `save()`, and resumes autosave afterward.
- Closing without saving after migration does not overwrite the original `.fpp` or create a stale `.bak`.
- `Save As` to a new file clears the pending backup without touching the original `.fpp`.

### 5.3 Manual Checks
- Open `Factory_14.fpp` (`GTNH 2.9.2`), click `GTNH 2.9.2` in the Status Bar, select `GTNH 2.9.3`, click **Analyze / Preview**, inspect report, click **Migrate**, verify Problems panel, test **Replace Recipe...** on an unresolved node (plus `Ctrl+Z` / `Ctrl+Y`), and verify `.bak` creation on `Ctrl+S`.
