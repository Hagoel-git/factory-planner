# Notifications Rework & Asynchronous Project / Pack Loading — Design Spec

This document specifies the **Notifications Center & Progress System** (Part 1) and **Asynchronous Project / GameData Loading with Shared Pack Caching** (Part 2) targeted for the upcoming release.

---

## 0. Summary & Locked Decisions

| # | Topic | Decision |
|---|---|---|
| **N1** | Notifications UX | **VS Code-style toasts + Status Bar bell & Notification Center popover.** Bottom-right toasts (capped visible stack, hover-to-pause, dedup/update by `tag`, optional action buttons, updatable progress bars) paired with a Status Bar activity spinner and bell icon that opens a Notification Center popover (active tasks + recent history + Clear All). While the Notification Center is open, floating toasts hide to avoid overlap. |
| **N2** | Thread-safety & idle wakeup | `NotificationManager` is fully thread-safe for enqueue/update/dismiss from any thread; ImGui rendering and action callbacks execute strictly on the UI thread. A pluggable wakeup callback (wired to `glfwPostEmptyEvent()` in `main.cpp`, no-op in headless tests) wakes idle frames immediately when notifications or background tasks update. |
| **N3** | Core / I/O decoupling | `ProjectIO::loadProject` gains a structured, side-effect-free path (`ProjectLoadResult` returning errors, warnings, and loaded camera without calling `NotificationManager` or `ed::SetViewState`) for worker-thread execution. Existing overloads remain source-compatible for synchronous callers and tests. |
| **N4** | Async project loading UX | Opening, creating, reopening, or restoring a project immediately opens a **placeholder tab** (`<name> (Loading…)`) showing a spinner, current stage (`Reading project…` → `Loading <pack>…` → `Building recipe index…` → `Solving…`), progress bar, and **Cancel** button (closing the tab via `×` also cancels). Using the same ImGui `###<canonicalPath>` window ID lets the finished `FactoryNodeEditor` replace the placeholder **in place** with zero dock/tab jump. |
| **N5** | Shared pack & search-index cache | A thread-safe `GameDataCache` caches `std::shared_ptr<const LoadedPack>` (`GameData` + `RecipeSearchIndex`) keyed by canonical manifest path + manifest mtime/size + cache epoch. Resident entries are stored as **`std::weak_ptr`** (RAM is freed immediately when the last tab referencing a pack closes), with **single-flight in-flight deduplication** so restoring multiple tabs of the same game loads the pack only once. Rescanning packs or changing `gameDataPath` bumps the epoch. |
| **N6** | Loader progress & cancellation | `gamedata::LoadOptions` gains optional `progress_cb` and `cancel_flag` (`const std::atomic<bool>*`) checked at stage boundaries (Stages 0–9) and inside heavy loops (Stage 0 shards, Stage 8 recipes). `RecipeSearchIndex::build` accepts the same optional hooks. Zero overhead when null (`gamedata_tool` unaffected). |
| **N7** | Session restore & tab integrity | `restoreSession()` spawns placeholder tabs in exact saved order so ImGui dock order is preserved regardless of completion order. `saveSession()` persists both loaded editors and active loading placeholders so quitting mid-restore never drops tabs. Duplicate-open validation checks both `m_editors` and in-flight placeholders. |
| **N8** | Migration preview & test determinism | **Migrate / Switch Game Data → Analyze / Preview** runs asynchronously using `GameDataCache` + `ProjectMigrator::migrate()` with inline progress & Cancel inside the modal. All async services expose a deterministic wait/pump API (and optional synchronous mode for tests) so `ctest` stays 100% deterministic with zero sleeps. |

---

## 1. Scope & Non-Goals

### In scope
1. **Thread-safe `NotificationManager`** with persistent/updatable progress entries, `tag`-based deduplication/replacement, hover-to-pause, action buttons, visible toast cap, unread counter, and history ring buffer.
2. **Vector UI chrome** (`drawBell`, `drawInfoCircle`, `drawSpinner`) in `src/editor/widgets/VectorIcons.{h,cpp}` and **Status Bar** activity spinner + bell button + **Notification Center** popover in `src/app/Application.cpp`.
3. **Idle frame wakeup** via `glfwPostEmptyEvent()` in `src/app/main.cpp` whenever notifications or background jobs change state.
4. **Cooperative progress & cancellation** in `GameDataLoader` and `RecipeSearchIndex::build`.
5. **Thread-safe `GameDataCache`** (`weak_ptr` + single-flight deduplication + epoch invalidation) shared across all tabs and pack migration previews, plus `FactoryNodeEditor` holding `std::shared_ptr<const gamedata::RecipeSearchIndex>`.
6. **Asynchronous project loading** (Open, New Project, Open Recent, Reopen Closed Tab, Session Restore) via placeholder tabs with seamless ImGui dock handoff, cancellation, and clean quit handling.
7. **Asynchronous Migration Analyze / Preview** inside `Application::drawMigratePackModal()`.
8. **Thread-safety cleanup in `FactorySolver`**: replace process-global `absl::SetStderrThreshold` toggling inside `FactorySolver::solve()` with per-instance `m_solver->SuppressOutput()` (or equivalent safe log control) so initial off-thread solves cannot race with main-thread logging.

### Non-goals (deferred to subsequent work)
- **Async project saving / autosave** (separate follow-up; saving remains synchronous in this update).
- **Async live-editing solver calls** during canvas edits (`executeCommand` / `undo` / `redo` / parameter scrubbing remain synchronous; only the initial solve inside a newly loading project runs on the load worker).
- **Parallel Stage 0 / Stage 8 internal pack loading** (`< 2 s` GTNH optimization remains tracked in `docs/ROADMAP.md` Step 8; this spec makes the load non-blocking and deduplicated across tabs).
- **Persistent notification log across restarts** (history is session-scoped in memory).

---

## 2. Part 1 — Notifications Rework & Notification Center

### 2.1 Data Model (`src/services/NotificationManager.h`)

```cpp
enum class NotificationType {
    Info,
    Success,
    Warning,
    Error,
    Progress
};

struct NotificationAction {
    std::string label;
    std::function<void()> onClick; // Always executed on the UI thread
    bool dismissOnClick = true;
    bool primary = false;
};

struct NotificationSpec {
    std::string title;
    std::string message;
    NotificationType type = NotificationType::Info;
    float durationSeconds = 5.0f;  // <= 0.0f => persistent toast until updated/dismissed
    std::string tag;               // Optional dedup/update key (replaces active entry with same tag)
    std::string source;            // Optional subtle origin label (e.g. "Project Loader")
    bool showToast = true;         // False => record in Notification Center history silently
    bool recordInHistory = true;   // False => ephemeral toast only (e.g. transient "Project Saved")
    float progress = -1.0f;        // For Progress: < 0 indeterminate, [0..1] determinate
    std::vector<NotificationAction> actions;
};

struct Notification {
    uint64_t id = 0;
    std::string tag;
    std::string source;
    std::string title;
    std::string message;
    NotificationType type = NotificationType::Info;

    std::chrono::steady_clock::time_point createdAt;
    std::chrono::steady_clock::time_point updatedAt;
    std::chrono::steady_clock::time_point toastStartTime;
    float durationMs = 5000.0f;
    float elapsedActiveMs = 0.0f;  // Advances only while not hovered and not persistent
    float alpha = 0.0f;

    // Progress fields (valid when type == NotificationType::Progress)
    float progress = -1.0f;        // < 0 => indeterminate, [0..1] => determinate

    std::vector<NotificationAction> actions;

    bool visibleAsToast = true;
    bool recordInHistory = true;
    bool read = false;
    bool hovered = false;
    bool dismiss = false;
};
```

### 2.2 Thread-Safe API & Lifecycle

`NotificationManager` protects all internal state with `mutable std::mutex m_mutex`.

- **Backward-compatible entry point** (preserves all existing callers and tests):
  ```cpp
  uint64_t addNotification(const std::string& title, const std::string& message,
                           NotificationType type = NotificationType::Info,
                           float durationSeconds = 5.0f);
  ```
- **Rich notification API:**
  ```cpp
  uint64_t notify(NotificationSpec spec);
  uint64_t beginProgress(const std::string& title, const std::string& message,
                         const std::string& tag = {},
                         std::function<void()> onCancel = {});
  bool updateProgress(uint64_t id, float progress, const std::string& message = {});
  bool completeProgress(uint64_t id,
                        const std::string& title,
                        const std::string& message,
                        NotificationType finalType = NotificationType::Success,
                        float lingerSeconds = 3.5f);
  void dismissToast(uint64_t id);     // Hides toast, keeps entry in history if recordInHistory
  void dismiss(uint64_t id);          // Removes from both toasts and history
  void markAllRead();
  void clearHistory();                // Clears non-Progress history entries
  void clearNotifications();          // Full reset (used by tests)
  ```
- **Tag deduplication / replacement:**
  - When `notify(spec)` is called with a non-empty `spec.tag` and an entry with that `tag` already exists, update that entry in place (resetting `elapsedActiveMs = 0`, `visibleAsToast = spec.showToast`, `read = false`, `updatedAt = now`) and move it to the top of history instead of spawning a duplicate toast.
- **Query API for Status Bar & FramePacer:**
  ```cpp
  struct NotificationSummary {
      size_t activeToastCount = 0;
      size_t activeProgressCount = 0;
      size_t unreadCount = 0;
      size_t historyCount = 0;
      bool hasUnreadError = false;
      bool hasUnreadWarning = false;
      std::string primaryProgressText; // Most recent active progress title/message
      float primaryProgressFraction = -1.0f;
  };
  NotificationSummary getSummary() const;
  bool hasActiveNotifications() const; // True if any visible toast or active progress task exists
  std::vector<Notification> getNotificationsSnapshot() const; // Thread-safe copy for tests/UI
  ```
- **Wakeup hook:**
  ```cpp
  void setWakeupCallback(std::function<void()> cb);
  ```
  Called **outside `m_mutex`** whenever an entry is added, updated, completed, or dismissed. In `src/app/main.cpp`, register `[]() { glfwPostEmptyEvent(); }` before the main loop and clear it on shutdown.
- **Action callback safety:**
  - During `draw()` / `drawNotificationCenter()`, clicked `NotificationAction::onClick` callbacks are collected into a local vector and invoked **after releasing `m_mutex`** on the UI thread (preventing deadlocks when a callback itself posts or updates notifications).
- **Limits & defaults:**
  - `kMaxVisibleToasts = 4` (active `Progress` toasts are prioritized; excess transient toasts remain accessible in the Notification Center with a subtle `"+N more"` link on the Status Bar bell).
  - `kMaxHistoryEntries = 50` (oldest non-`Progress` entries evicted when exceeded).
  - Fade timings: `150 ms` fade-in, `250 ms` fade-out.
  - **Hover-to-pause:** While a toast window is hovered (`ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)`), `elapsedActiveMs` does not advance; if the toast had entered its fade-out window, hovering snaps `alpha` back to `1.0f` and clamps remaining time to at least `1.5 s` after unhover.
  - **Toast auto-duration defaults:** `Info`/`Success` `4–5 s`, `Warning` `7 s`, `Error` `8 s` (or `0` when explicit user acknowledgement is desired), `Progress` `0` (persistent until `completeProgress` / `dismiss`).

### 2.3 Rendering & Status Bar Integration

1. **New vector icons (`src/editor/widgets/VectorIcons.{h,cpp}`):**
   - `drawInfoCircle(dl, center, size, color)` — circle with `i` stem/dot matching `drawErrorCircle`.
   - `drawBell(dl, center, size, color, filled)` — crisp notification bell silhouette for the Status Bar.
   - `drawSpinner(dl, center, radius, color, angleRad, thickness)` — 270° anti-aliased arc driven by `ImGui::GetTime()` (triggers `hasActiveNotifications() == true` so the spinner animates smoothly even when the user is idle).
2. **Toast rendering (`NotificationManager::draw(float bottomOffset, float dpiScale, bool suppressToasts)`):**
   - When `suppressToasts == true` (Notification Center popover is open), toasts are not drawn, and toast timers pause.
   - Layout per toast (`width = 360 * dpiScale`):
     - `3 px` left accent strip in semantic palette color (`statusInfo`, `statusOk`, `statusWarning`, `statusError`, or `accent` for `Progress`).
     - Header row: semantic vector icon (`14 * dpiScale`) + bold-feeling primary title + close `×` button (`ui_icons::closeIconButton`).
     - Body: wrapped `message` in `pal.textPrimary` / `pal.textMuted`.
     - If `type == Progress`: slim `4 px` themed progress bar (`pal.frameBg` track + `pal.accent` fill; indeterminate sliding segment when `progress < 0`).
     - If `!actions.empty()`: right-aligned compact buttons (`Cancel`, `Retry`, `Open Problems`, etc.).
3. **Status Bar right-most controls (`Application::drawStatusBar()`):**
   - Reserve space at the right edge of the Status Bar for:
     1. **Activity indicator** (shown only when `summary.activeProgressCount > 0`): `drawSpinner` + compact truncated `primaryProgressText` (e.g. `Loading GTNH 2.9.2… 64%`, capped at `220 * dpiScale`), clickable to open the Notification Center.
     2. **Notification bell button**: `drawBell` + unread badge dot/count (`pal.statusError` if `hasUnreadError`, `pal.statusWarning` if `hasUnreadWarning`, else `pal.accent`). Clicking toggles `m_showNotificationCenter`.
4. **Notification Center Popover (`NotificationManager::drawCenterPopover(...)`):**
   - Anchored right above the Status Bar on the bottom-right (`width = 400 * dpiScale`, `maxHeight = 460 * dpiScale`).
   - Header bar: `"Notifications"` + count badge, `"Clear All"` button, close `×`.
   - Active `Progress` tasks pinned in a top section with live progress bars and `Cancel` buttons.
   - Scrollable history list below (newest first), showing icon, title, relative timestamp (`"just now"`, `"1m ago"`, `"12m ago"`), wrapped message, optional action buttons, and per-item dismiss `×`.
   - Opening the popover calls `markAllRead()`. Clicking outside (when not interacting with a button inside) or pressing `Esc` closes it.
   - Empty state: muted `"No notifications"` text.

---

## 3. Part 2 — Cooperative Loader Progress, Shared Pack Cache & Async Project Loading

### 3.1 Loader Progress & Cancellation (`core_gamedata`)

Extend `gamedata::LoadOptions` in `src/core/data/GameDataLoader.h`:

```cpp
struct LoadProgress {
    std::string stage;  // e.g. "Parsing shards (3/8)", "Validating recipes"
    float fraction = -1.0f; // [0.0..1.0], or < 0 if indeterminate
};

struct LoadOptions {
    bool ignore_errors = false;
    bool skip_recipes = false;
    const std::atomic<bool>* cancel_flag = nullptr;
    std::function<void(const LoadProgress&)> progress_cb;
};
```

- **Stage progress mapping** inside `loadGamePackageImpl`:
  - Stage 0 (manifest & shards): `0.00 → 0.35` (updated per shard file read/parsed).
  - Stages 1–7 (metadata, resources, options, params, metrics, profiles, machines): `0.35 → 0.50`.
  - Stage 8 (recipes): `0.50 → 0.90` (updated every ~2,048 recipes so callback overhead is negligible even on 225k GTNH recipes).
  - Stages 8b, 8c, 9 (UI config, unused warnings, base `EvalEnv`): `0.90 → 1.00`.
- **Cancellation:** Check `cancel_flag && cancel_flag->load(std::memory_order_relaxed)` between every stage, before each shard in Stage 0, and every ~1,024 recipes in Stage 8. When cancelled:
  - Set `outReport.cancelled = true` (new `bool cancelled = false;` field on `LoadReport`), clear `outPackage`, and return `false`.
- **`RecipeSearchIndex::build`:**
  ```cpp
  static RecipeSearchIndex build(
      const GamePackage& pkg,
      const std::atomic<bool>* cancelFlag = nullptr,
      const std::function<void(float)>& progressCb = nullptr);
  ```
  Checks `cancelFlag` every ~2,048 recipes and reports `[0..1]` progress. Returns an empty index early if cancelled.

### 3.2 Shared Pack Cache (`src/services/GameDataCache.{h,cpp}`)

```cpp
struct LoadedPack {
    std::filesystem::path canonical_manifest_path;
    std::shared_ptr<const GameData> game_data;
    std::shared_ptr<const gamedata::RecipeSearchIndex> recipe_search_index;
    gamedata::LoadReport load_report;
};
```

**Design invariants:**
- **Cache key:** `(canonical_manifest_path, manifest_mtime, manifest_size, cache_epoch)`.
  - `invalidateAll()` bumps `m_cacheEpoch` (called from `Application::syncIconCacheWithSettings(/*forceRescan=*/true)` and whenever `gameDataPath` changes). Already-open editors retain their existing `std::shared_ptr<const LoadedPack>` safely; any *new* load reads fresh data from disk.
- **Resident storage (`std::weak_ptr<const LoadedPack>`):**
  - Hit path locks `m_mutex`, upgrades `weak_ptr`; if alive and matching `(mtime, size, epoch)`, returns immediately with zero disk I/O and zero index rebuild!
  - When the last `FactoryNodeEditor` (and migration preview) holding a pack is destroyed, the `shared_ptr` refcount drops to 0 and all pack memory (~hundreds of MB for GTNH) is reclaimed immediately.
- **Single-flight in-flight deduplication:**
  - Maintain `std::unordered_map<CacheKey, std::shared_ptr<InFlightEntry>> m_inFlight`.
  - Each `InFlightEntry` tracks:
    - `std::mutex`, `std::condition_variable`, `bool done`, `std::shared_ptr<const LoadedPack> result`, `std::string error`, `bool cancelled`
    - Latest `LoadProgress` (so late waiters immediately observe current progress!)
    - Reference-counted waiter cancellation: `size_t activeWaiters` + `std::atomic<bool> loaderCancelFlag`.
  - **Cancellation semantics with multiple waiters:**
    - If Tab A and Tab B both request GTNH simultaneously, both attach to the same `InFlightEntry` (`activeWaiters == 2`).
    - If Tab A cancels, Tab A immediately wakes and exits (`activeWaiters` drops to `1`), while the underlying pack load **continues** for Tab B!
    - Only when **all** waiters cancel (`activeWaiters == 0`) is `loaderCancelFlag` set to `true` to abort the pack load itself!
- **Progress weights during a cache miss:**
  - `loadGamePackage`: `0.00 → 0.80`
  - `RecipeSearchIndex::build`: `0.80 → 1.00`
- **FactoryNodeEditor integration:**
  - Change `FactoryNodeEditor::m_recipeSearchIndex` from by-value `gamedata::RecipeSearchIndex` to `std::shared_ptr<const gamedata::RecipeSearchIndex>` (and hold `std::shared_ptr<const LoadedPack> m_loadedPack` so the cache entry stays alive for the lifetime of the editor).
  - On `applyMigration()`, pass the target `std::shared_ptr<const LoadedPack>` directly from the migration preview so migrating doesn't rebuild the search index on the UI thread!

### 3.3 Side-Effect-Free Project Loading (`ProjectIO`)

Add a headless, thread-safe load entrypoint to `src/services/ProjectIo.{h,cpp}`:

```cpp
struct ProjectLoadHeader {
    std::string game_id;
    std::string data_version;
    nlohmann::json project_json; // Parsed root JSON (format_version already validated)
};

struct ProjectLoadResult {
    bool ok = false;
    bool cancelled = false;
    std::string error;
    std::vector<std::string> warnings;
    std::shared_ptr<const LoadedPack> pack;
    std::unique_ptr<FactoryGraph> graph;
    SubgraphCamera root_camera;
};
```

- `ProjectIO::readAndValidateProjectHeader(path, outHeader, outError)`: reads `.fpp`, parses JSON, validates `format_version` and `graph_data` presence, extracts `(game.id, game.data_version)` — **no `NotificationManager`, no `ed::SetViewState`**.
- `ProjectIO::resolvePackageManifestForProject(gameId, dataVersion, gameDataRoot)`: pure helper reusing the exact `(game.id, data_version)` → `game.id` fallback logic currently inline in `ProjectIo.cpp:297-318`.
- `ProjectIO::deserializeProjectFromHeader(header, pack, outResult)`: constructs `FactoryGraph(pack->game_data)`, deserializes `graph_data`, collects `warnings`, extracts `root_camera` — **zero ImGui/GL/NodeEditor calls**.
- Existing `ProjectIO::loadProject(...)` delegates to these helpers (plus posts notifications and calls `ed::SetViewState` if an editor context is active) so existing tests and synchronous paths stay intact with zero duplicated logic.

### 3.4 Thread-Safety Fix in `FactorySolver`

Currently [FactorySolver.cpp](file:///home/hagoel/Projects/factory-planner/src/core/graph/FactorySolver.cpp#L1107) calls `absl::SetStderrThreshold(absl::LogSeverityAtLeast::kWarning)` before solving and resets it to `kInfo` afterward. Mutating process-global Abseil state from a background load thread is a data race.
- Replace those calls with per-instance `m_solver->SuppressOutput()` in `FactorySolver`'s constructor (which silences GLOP's per-solve stdout/stderr chatter cleanly per solver instance without touching process globals). Verify no solver tests or stderr expectations break.

### 3.5 Asynchronous Project Load Pipeline & Placeholder Tabs (`Application`)

#### Off-thread `PreparedProject`
```cpp
struct PreparedProject {
    std::filesystem::path project_file_path;
    std::string title;
    bool is_new_project = false; // Brand-new file not yet on disk
    bool add_to_recent = true;
    std::shared_ptr<const LoadedPack> pack;
    std::unique_ptr<FactoryGraph> graph;
    std::unique_ptr<FactorySolver> solver; // Already solved on worker
    FactorySolver::SolverResult initial_solve_result{};
    SubgraphCamera root_camera;
    std::vector<std::string> load_warnings;
};
```

#### Worker pipeline stages (per `PendingProjectLoad`)
1. **Stage 1 (`0.00–0.05`):** If opening an existing `.fpp`, run `ProjectIO::readAndValidateProjectHeader(...)` and resolve the target pack manifest path (if not already given).
2. **Stage 2 (`0.05–0.85`):** Acquire `std::shared_ptr<const LoadedPack>` via `GameDataCache::acquire(manifestPath, cancelFlag, progressCb)`. (Cache hit jumps straight from `0.05` to `0.85`!)
3. **Stage 3 (`0.85–0.92`):** Deserialize `FactoryGraph` (or construct empty `FactoryGraph(pack->game_data)` for brand-new projects).
4. **Stage 4 (`0.92–1.00`):** Construct `FactorySolver` and run initial `solver->solve(*graph)` on the worker.
5. Notify wakeup callback (`glfwPostEmptyEvent()`).

#### Placeholder Tab & Seamless Dock Handoff (`Application`)
```cpp
struct PendingProjectLoad {
    uint64_t id = 0;
    std::filesystem::path projectPath;
    std::string displayName;
    std::string windowId; // Matches FactoryNodeEditor's canonical path ID for in-place dock swap
    bool isNewProject = false;
    bool addToRecent = true;
    bool fromSessionRestore = false;
    bool focusOnReady = true;
    uint64_t notificationId = 0;

    std::shared_ptr<std::atomic<bool>> cancelFlag;
    std::shared_ptr<PendingLoadSharedState> shared; // Mutex-guarded stage, fraction, done, PreparedProject, error
    std::thread worker;
};
```

- **Seamless tab replacement:**
  - Both `PendingProjectLoad` and `FactoryNodeEditor` derive `windowId` via the exact same canonical-path helper (`computeEditorWindowId(path, fallbackName)`).
  - While loading, `Application::draw()` renders a dockable window titled `<displayName> (Loading…)###<windowId>` into `projectDockId`, displaying:
    - Centered project name & file path
    - Animated `ui_icons::drawSpinner`
    - Current stage label (e.g. `Loading GregTech: New Horizons 2.9.2 — Validating recipes…`)
    - Determinate/indeterminate progress bar
    - **Cancel** button (and closing the tab via `×` triggers the exact same cancel).
  - On the frame `shared->done` becomes true:
    - Join/reap the worker cleanly.
    - **If cancelled:** remove the placeholder tab, dismiss progress notification, done.
    - **If failed:** remove the placeholder tab, transition progress notification to `Error` (with clear message).
    - **If succeeded:** construct `FactoryNodeEditor(std::move(prepared))` on the UI thread (fast: only creates `ed::EditorContext`, applies camera, registers `IconCache`, builds quadtree, saves brand-new project to disk), insert into `m_editors`, remove the placeholder tab in the **same frame** before drawing so ImGui seamlessly keeps the tab in the exact same dock slot! Complete the progress notification cleanly (auto-dismiss or brief `Success` linger, plus emit any `load_warnings` as `Warning` notifications).
- **Duplicate-open protection:** `validateNewEditor()` checks both `m_editors` and `m_pendingLoads` (comparing canonical paths). If already loading, focus that placeholder tab (or show `FileAlreadyOpen`).
- **Session restore & `saveSession()`:**
  - `restoreSession()` starts a `PendingProjectLoad` for each existing path in `session.openProjectPaths` in order (setting `focusOnReady = (i == session.activeProjectIndex)`).
  - Because `GameDataCache` deduplicates concurrent loads, restoring 3 tabs for the same game parses/indexes that pack **once** while all 3 placeholder tabs progress together and commit in place in their exact saved tab positions.
  - `saveSession()` records paths from both `m_editors` and active non-cancelled `m_pendingLoads` (preserving order via a monotonic `tabOrderSeq` counter) so closing/switching mid-restore never truncates the user's saved session.
- **Shutdown / Quit:**
  - `Application::requestQuit()` cancels all in-flight `m_pendingLoads` (no unsaved user edits exist on a loading tab).
  - `Application::~Application()` cancels and joins all remaining `m_pendingLoads` and migration workers cleanly before destroying state (zero detached threads referencing `Application`).

### 3.6 Async Pack Migration — Analyze / Preview (`Application::drawMigratePackModal`)

- Clicking **Analyze / Preview** launches a cancellable background job on a dedicated `MigrateAnalyzeJob` (`cancelFlag`, `shared` state with stage/progress/result, `worker` thread):
  1. Snapshot current graph (`std::unique_ptr<FactoryGraph>` via serialize/deserialize or `FactoryGraph` copy, or pass `m_graph->serialize()` JSON + `sourceGameData` — note: serializing `m_graph` on UI thread takes < 1 ms and completely isolates the worker from live UI state!).
  2. Acquire target `std::shared_ptr<const LoadedPack>` via `GameDataCache::acquire(...)` (instant if another open tab already uses the target pack!).
  3. Run `ProjectMigrator::migrate(snapshotGraph, targetPack->game_data, opts)`.
- While running:
  - Modal shows inline spinner, stage text, progress bar, and **Cancel** button (disabling target pack combo and Migrate buttons while analyzing).
  - Closing the modal or switching the target pack cancels any in-flight analysis job.
- On completion: stores `MigrationResult` + `targetPack` in `m_migrateModal`, so clicking **Migrate** applies immediately using the already-cached `LoadedPack` (no second `RecipeSearchIndex::build`!).

### 3.7 Test Determinism Strategy

- Add `Application::setAsyncLoadingEnabled(bool)` (defaults to `true` in production; tests can either keep it `false` for existing synchronous `ApplicationLifecycleTest` assertions OR keep it `true` and call `Application::waitForPendingLoads()` / `Application::pumpAsyncTasks()` to test the real async pipeline end-to-end!).
- Specifically:
  - Existing `tests/test_application.cpp` tests continue to pass without flaky timing loops (by using `waitForPendingLoads()` where appropriate or an explicit helper).
  - New dedicated test suites verify real concurrent threading, cancellation, single-flight cache deduplication, and notification thread-safety.

---

## 4. Sequential Implementation Plan

Following `docs/ROADMAP.md` (Decision D1 — one tightly scoped task/branch at a time, each leaving a green build + full `ctest` pass):

### Task 1 — Notifications Rework & Notification Center
- **Branch:** `feat/notifications-rework`
- **Files:**
  - `src/services/NotificationManager.{h,cpp}` (thread-safe store, `NotificationSpec`, `Progress`, `tag` dedup, hover-to-pause, actions, history ring buffer, wakeup callback, upgraded toast & center popover rendering)
  - `src/editor/widgets/VectorIcons.{h,cpp}` (`drawInfoCircle`, `drawBell`, `drawSpinner`)
  - `src/app/Application.{h,cpp}` (Status Bar activity spinner + bell button with unread badge + Notification Center toggle)
  - `src/app/main.cpp` (register `glfwPostEmptyEvent()` wakeup callback)
  - `tests/test_notifications.cpp` + update existing `NotificationManager` tests in `tests/test_application.cpp` / `tests/test_factory_graph.cpp`
- **Verification:** Thread-safety stress test (multiple producer threads calling `notify`/`updateProgress`/`completeProgress`), tag dedup, history eviction, hover-pause timing logic, action dispatch, full `ctest`.

### Task 2 — Loader Progress/Cancellation, `GameDataCache` & Side-Effect-Free `ProjectIO`
- **Branch:** `feat/gamedata-cache-progress`
- **Files:**
  - `src/core/data/GameDataV4.h`, `src/core/data/GameDataLoader.{h,cpp}` (`LoadProgress`, `cancel_flag`, `progress_cb`, `LoadReport::cancelled`)
  - `src/core/data/RecipeSearchIndex.{h,cpp}` (optional `cancelFlag` + `progressCb` in `build()`)
  - `src/services/GameDataCache.{h,cpp}` (`LoadedPack`, `weak_ptr` cache, single-flight in-flight deduplication, multi-waiter cancel semantics, epoch invalidation)
  - `src/services/ProjectIo.{h,cpp}` (`readAndValidateProjectHeader`, `resolvePackageManifestForProject`, `deserializeProjectFromHeader`, `ProjectLoadResult`)
  - `src/core/graph/FactorySolver.cpp` (replace global `absl::SetStderrThreshold` with per-instance `SuppressOutput()`)
  - `src/editor/factory_planner/FactoryNodeEditor.{h,cpp}` (hold `std::shared_ptr<const gamedata::RecipeSearchIndex>` + `std::shared_ptr<const LoadedPack>`, add `FactoryNodeEditor(PreparedProject&&)` constructor)
  - `src/app/Application.cpp` (`syncIconCacheWithSettings` invalidates `GameDataCache` epoch on rescan)
  - `tests/test_gamedata_cache.cpp`
- **Verification:** Cache hit/miss, `weak_ptr` release after last holder drops, concurrent single-flight deduplication (verify loader runs once for N concurrent callers), partial-waiter vs all-waiter cancellation, epoch invalidation, loader cancellation at Stage 0 & Stage 8, full `ctest`.

### Task 3 — Async Project Loading, Placeholder Tabs & Async Migration Preview
- **Branch:** `feat/async-project-load`
- **Files:**
  - `src/app/Application.{h,cpp}` (`PendingProjectLoad`, placeholder tab rendering & seamless `###<windowId>` dock replacement, async `createNewEditor` / Open / Recent / Reopen / `restoreSession`, session persistence including in-flight loads, duplicate-open checks, quit/destructor cancellation & join, async `drawMigratePackModal` Analyze/Preview, `waitForPendingLoads()` test hook)
  - `src/editor/factory_planner/FactoryNodeEditor.{h,cpp}` (`applyMigration` accepts `std::shared_ptr<const LoadedPack>` to skip rebuilding `RecipeSearchIndex`)
  - `tests/test_async_load.cpp` + updates in `tests/test_application.cpp`
  - `docs/CHANGELOG.md` (user-visible entries under `## Unreleased`)
- **Verification:** Async open/new/session-restore tests (including duplicate-open during load, cancel mid-load, invalid project error handling, multi-tab shared-pack session restore, async migration preview + cancel, clean shutdown while loading), full `ctest`, plus manual GTNH multi-tab open & cancel smoke test.

---

## 5. Verification Checklist (End-to-End)

- [ ] Opening a GTNH project shows a placeholder tab immediately with smooth stage progress, keeps other tabs at 60 FPS, and swaps into the loaded graph in the exact same dock tab slot.
- [ ] Restoring a session with 2+ GTNH projects loads the GTNH pack **once**, updates all placeholder tabs smoothly, and preserves exact tab order.
- [ ] Closing the last GTNH tab releases pack memory (`GameDataCache` `weak_ptr` expires).
- [ ] Cancelling a loading tab (via Cancel button, tab `×`, or quitting the app) aborts cleanly with no leaked threads, crashes, or stale tabs.
- [ ] Clicking **Settings → Rescan** invalidates the pack cache so subsequent opens pick up modified packs on disk.
- [ ] **Migrate / Switch Game Data → Analyze / Preview** stays responsive while loading the target pack, supports Cancel, and applies migration without rebuilding the recipe index.
- [ ] Status Bar shows live background progress + bell icon with unread indicator; clicking opens the Notification Center popover (hiding floating toasts while open); hovering a toast pauses auto-dismiss.
- [ ] All unit and integration tests pass under `ctest` on Linux (and CI Windows + Linux) with zero new compiler warnings.
