# Production Generator — Hardening, CLI Harness & Simplicity Plan (Step 7d)

This document captures the concrete issues identified from real-pack runs (`build/bin/factory_planner.log` + source inspection of `src/core/graph/ProductionGenerator.cpp`) and the step-by-step plan to fix them **without guessing**—starting with clean logging and a headless CLI tool, then validating progressively from simplest pack to hardest.

---

## 1. Progressive Pack Validation Ladder

Never jump straight to the hardest GTNH target when developing or tuning generator behavior. Validate every change up this ladder in order:

1. **Mindustry** (`~125` recipes) — fast baseline sanity check (already working well).
2. **Satisfactory** (`~434` recipes) — alternate-recipe chains (e.g., *Fused Modular Frame*); primary proving ground for discrete simplicity / node-count reduction.
3. **Factorio** (`~651` recipes) — byproducts, oil cracking, Kovarex catalytic cycles, `power_mode=resource`, modules/beacons.
4. **GTNH** (`~224,778` recipes) — real-world stress test:
   - Simple early/mid-tier items first,
   - Strict input monotonicity tests (e.g., *Strict: Oil Berry* vs *Strict: Oil Berry + Nitrogen*),
   - Progression-gated runs (`max_unlocked_tier = EV`),
   - Ultimate stress test: **High Octane Gasoline** (massive branching & downstream recipe fanout).

---

## 2. Verified Problems & Root Causes

### 2.1 Log spam & zero generator observability
- `src/app/main.cpp` sets `absl::SetGlobalVLogLevel(2)` with unbuffered `stderr` (`_IONBF`). `MPSolver::SuppressOutput()` does not suppress Abseil `VLOG`, so GLOP dumps ~99.4% of the log (~34,350 / 34,568 lines in one session) from `preprocessor.cc`, `matrix_scaler.cc`, `lp_data.cc`, and `revised_simplex.cc`.
- `ProductionGenerator::generate()` currently logs nothing on success or infeasibility, making real-pack debugging blind.

### 2.2 ~510–620 ms stall in Stage F (preview-graph synthesis) on GTNH
- In `src/core/graph/ProductionGenerator.cpp` (Stage F, ~L3539–3545):
  - `previewGraph->addNode(...)` evaluates the node (`collectUi = true`),
  - each `previewGraph->setNodeParam(...)` re-evaluates the entire node,
  - `previewGraph->evaluateAllNodes()` evaluates every node again.
- On GTNH, every evaluation scans GTNH's 6 `resource_choice` OreDict parameters (`collectAllowedUiKeys` in `NodeEvaluator.cpp`), multiplying synthesis work ~8–10× per node (~508–617 ms per generation while the 3 LP stages only took ~15–20 ms).
- Note: `build/` was also configured as `Debug`, amplifying GTNH load time (41.9 s) and Stage F time.

### 2.3 Severe LP ill-conditioning & singular LU pivots (`markowitz.cc`)
- Stage D scales rows by `rowScale[c] = max_k |net_{c,k}|` without scaling columns (`ProductionGenerator.cpp` ~L2822–2865).
- On GTNH, high-parallel candidates push `rowScale[c]` up to `2.68e11`–`3.44e11`, shrinking normal recipes and `u_c`/`s_c` in the same row to `~3e-12`, producing objective ranges like `[4.2e-15, 113525]` and triggering repeated `markowitz.cc:93 ERROR_LU: The matrix is singular!` events.

### 2.4 Stage B `largeConeMode` bugs (confirmed in code)
- Triggered when unconstrained backward BFS exceeds `kUnconstrainedConeThreshold` (`2,500` recipes), e.g., on GTNH.
- **Bug 1 (OreDict inputs ignored in forward BFS, ~L1476–1486):** Forward BFS only counts `m_recipeMandatoryInputs` and ignores `m_recipeParamInputGroups`. Any recipe whose inputs are OreDict-only has `unmet == 0` and is marked reachable at distance `0` even in **Strict** mode, poisoning `resDist`.
- **Bug 2 (Non-monotonic early stop & fanout eviction, ~L1502–1504 & L1546–1585):** Forward BFS stops at `d > maxTargetDist`, and `collectRankedProducers` caps each resource to top `4` (spine) / `16` (alternates) by hop count. Adding an available input (e.g., *Strict: Oil Berry* → *Strict: Oil Berry + Nitrogen*) can shorten `maxTargetDist` or rank broken/unbalanced Nitrogen-using recipes ahead of working Oil-Berry recipes, **evicting the working path and turning a feasible query into `INFEASIBLE`** with no widening/fallback.
- **Open investigation (trace via CLI, do not guess):** Inspect exact active recipes in *Strict: Oil Berry* (why it synthesized resources "from nothing") and *Strict: Oil Berry + Nitrogen* (exact evicted recipes / empty-constraint `[3.125e-06, inf]` infeasibility).

### 2.5 Continuous LP produces 30+ tiny `0.1`-machine nodes instead of simple factories
- Currently `ProductionGenerator` is a pure continuous LP (`x_k >= 0`):
  - `MinimizeMachines` minimizes fractional `sum(M_k)` and Stage 3 `termsPars` is also linear in `x_k`.
  - Thirty `0.1`-machine nodes (`sum = 3.0`) look "cheaper" than `1 node × 30` or `3 nodes × 2`, even though real factories require at least `1` built machine per active node (`sum(ceil(M_k)) >= 30`) plus 30 distinct setups/belts/pipes.
  - Status bar displays fractional `total_machines` only (`"3.56 machines"` for 30 nodes), which is misleading.
- **Bundled OR-Tools solvers:** `external/or-tools` already includes **HiGHS**, **SCIP**, and **CBC** MILP solvers (zero new dependencies).
- **Design traps that G11 MUST avoid:**
  1. **`Minimize Machines` cannot rely on a 5% Stage 3 tolerance over fractional Stage 1:** Locking `sum(M_k) <= 1.05 * 3.0` traps the solver inside the `30 × 0.1` plan and makes `1 × 30` or `3 × 2` infeasible. Discrete `Minimize Machines` / `Minimize Nodes` must optimize built machines / node count without a tight fractional-machine Stage 1 lock (using LP only as a warm start).
  2. **`fixZeroVariablesByReducedCost` & Stage 2 lock conflict with relaxed Stage 3:** Current code hard-fixes `ub = 0` on 0%-face reduced costs right after Stage 1 (`L3422`), and locks Stage 2 on the 0% face. When simplicity tolerance `tau > 0`, Stage 3 MILP must be built cleanly (using **budget-aware** reduced-cost pruning for the `+tau` slack—exact, lossless, and shrinks large cones dramatically) and handle byproducts inside the `+tau` face.
  3. **Node weight `lambda` calibration:** With `sum(N_k) + lambda * sum(y_k)`, `lambda = 1` still lets `10 nodes × 0.1` (`score 20`) beat `2 nodes × 12` (`score 26`). Node count should carry strong weight (or be a dedicated `Minimize Nodes` objective + higher internal `lambda`, tuned empirically on Satisfactory/Factorio via the CLI).

---

## 3. Sequenced Task Breakdown

Execute strictly one task at a time (per `docs/ROADMAP.md` D1):

### Task 7d.1 — Clean Logging, Generator Summary & Headless `generate` CLI
- **Logging:**
  - Change default global `VLOG` in `src/app/main.cpp` from `2` to `0` (preserving `--v` override if needed).
  - Add one concise `LOG(INFO)` summary per `ProductionGenerator::generate()` (status, pack/mode, targets, cone stats + `largeConeMode`, active recipe count, built vs fractional machines, per-stage timings, infeasibility tier/summary).
- **Headless CLI (`generate_tool` / `fp_generate`):**
  - Keep `gamedata_tool` free of OR-Tools (clean pack-authoring CLI). Add a small headless C++ CLI executable linking graph/solver/generator + OR-Tools (no GLFW/OpenGL window) into `build/bin/` so both humans and agents can run and inspect generations directly from the terminal.
  - Flags: `--pack <path/to/game.json>`, `--target <res>=<rate>[/<unit>]` (repeatable), `--input <res>[=<limit>]` (repeatable), `--strict`, `--objective <raw|machines|byproducts|metric:<id>>`, `--byproduct <allow|strict|forbid>`, `--global <id>=<val>`, `--filter <id>=<val>`, `--param <id>=<val>`, `--blacklist-recipe/machine/input <id>`, `--include-extractors`, `--no-sinks`, `--trace-cone`, `--json`, and optional `--save <out.fpp>` (to inspect generated graphs in the GUI).
  - Rebuild in `Release` and run baseline experiments across Mindustry → Satisfactory → Factorio → GTNH to gather real traces before changing algorithms.

### Task 7d.2 — Stage F Performance Fix & Stage D Column Scaling
- **Stage F batching:** Populate node recipes and parameters on `previewGraph` before evaluating once (avoiding 8–10× redundant `evaluateNode()` / GTNH OreDict UI scans per node).
- **Stage D column scaling:** Normalize each candidate column by its characteristic stoichiometric magnitude before row scaling; add a synthetic `1e11`-coefficient regression test in `tests/test_production_generator.cpp`.
- **Global-change sync check:** Verify changing Project Globals (e.g. `max_unlocked_tier`) invalidates/refreshes Generator UI & index cleanly.

### Task 7d.3 — G11 Design Addendum & Discrete Simplicity / Node-Count MILP
- Write **G11** addendum in `docs/design/auto-layout-and-generate.md` locking exact MILP formulation, solver fallback order (`HIGHS` → `SCIP` → `CBC` → LP fallback), time limit (`1–2 s`), warm-start hint, budget-aware reduced-cost pruning, `Simplicity tolerance` slider, discrete `Minimize Nodes` / `Minimize Machines (Built)`, and UI status bar (`N nodes · B built (E eff.)`).
- Implement and tune step-by-step using the CLI on **Mindustry → Satisfactory (Fused Modular Frame) → Factorio**, with cross-platform objective-based tests (comparing objective quality rather than brittle exact recipe tie-breaks).

### Task 7d.4 — Stage B `largeConeMode` Monotonic Redesign (GTNH Stress Test)
- Using the CLI (`--trace-cone`) on GTNH:
  1. Capture and inspect the exact trace of *Strict: Oil Berry* (identify any free-lunch loops / OreDict distance-0 poisoning) and *Strict: Oil Berry + Nitrogen* (monotonicity bug).
  2. Fix OreDict `resource_param` handling in forward BFS.
  3. Replace non-monotonic fixed fanout capping with a monotonic / iterative-widening cone strategy so adding an available input can never turn a feasible query infeasible.
  4. Validate progressively on GTNH: simple items → Oil Berry / Oil Berry + Nitrogen monotonicity → EV-gated lines → **High Octane Gasoline**.

---

## 4. Open Decisions to Confirm Before Task 7d.3 (G11)

- **Objectives:** Keep `Minimize Machines` as discrete built-machines (`sum(ceil(M_k)) + lambda * sum(y_k)`) AND add a dedicated `Minimize Nodes` preset, or merge into one preset?
- **Stage 3 Simplicity defaults:** Default `Simplicity tolerance` (`5%` vs `0%`) and whether `lambda` stays internal (recommended, tuned via Satisfactory/Factorio CLI tests).
- **Raw-resource count penalty:** Deferred for now (users control inputs/blacklists; easy binary-switch extension later if still wanted).
