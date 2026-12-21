# Factory Planner — Road to v1.0-Beta

This is the handbook for development after v0.10-alpha. It records the decisions already made, the order of work, and a **ready-to-paste prompt for every step**.

It lives in the repo so that every agent conversation can read it. Prompts refer to it as `docs/ROADMAP.md`.

---

## 1. Decisions already made

| # | Decision | Why |
|---|---|---|
| D1 | **Strictly sequential**: one task at a time, merged before the next starts | You prefer quality over speed |
| D2 | **The in-app GameData editor is deleted** | It's slow and nobody would use it for 50k-recipe games; game data comes from AI-assisted converter scripts, hand-authored templates, and offline validation instead |
| D3 | **No Python** (or other extra runtimes) in the main app repo | You don't want venvs and library version conflicts in the C++ build. Committed tooling here is C++; game packs, icons, and converter scripts live in `factory-planner-packs` |
| D4 | Old GameData and project formats **don't need backward compatibility** | There are no users yet |
| D5 | GameData v4 is a **custom schema with formulas**; **GTNH is the stress test** | Goal: support as many games as possible |
| D6 | **Two kinds of formulas**: *pre-solve* (constants per node → recipe amounts, enabled ports, crafting time; the solver stays linear) and *post-solve* (solved values → displayed metrics such as power or cost, plus graph-wide totals) | Your GTNH examples (tier-gated byproducts, crop manager) change what the solver works with |
| D7 | Formula language: **a small expression language written in C++**, no new dependency | No extra runtime; good error messages |
| D8 | `gamedata_tool` (a C++ CLI validator, packager, and evaluation oracle) **gets its own design conversation** in Step 4 | Shared `core_gamedata` library guarantees zero drift; powers human + AI + script pack authoring (`init`, `validate`, `eval`, `stats`, `check-icons`, `pack-icons`) instead of hardcoded C++ per-game parsers |
| D9 | GameData v4 comes **before** the node-editor rework | v4 decides what a node shows; the canvas is designed around that |
| D10 | The node-editor rework is **premium-led (Opus or Neon)** and preceded by a premium **UI/UX audit** | It needs real decisions, not mechanical pruning |
| D11 | **Auto-layout** ships first as a standalone "Auto-arrange" command, then Generate reuses it | Useful on its own; Generate needs it anyway |
| D12 | **Packs split + all-in-one Releases (no server)** | Official packs, icons (square PNG `≤ 64×64`), converter scripts, and AI authoring prompts live in a separate public `factory-planner-packs` repo; `release.yml` pulls them into an all-in-one release zip after migrating `data/game_data/` out of the main repo |
| D13 | **`icons.pak` + async lazy icon loading (no atlases, no Data Browser)** | Releases pack icons into uncompressed per-pack `icons.pak` containers (index + raw PNG bytes, loose PNG fallback for local dev) decoded asynchronously on a background thread with capped per-frame GL uploads and clipped pickers — smooth 50k fast-scrolling without UV/atlas complexity |

---

## 2. Milestones

| Version | Contents (steps below) | Done when |
|---|---|---|
| **v0.11-alpha** | 0, 1, 2 | Tests run in CI on every push; GameData editor removed; golden tests in place; audit findings fixed or logged |
| **v0.12-alpha** | 3, 4 | GameData v4 + expression engine; `gamedata_tool` + AI/script authoring guide; async lazy loading + `icons.pak` + clipped 50k pickers; `factory-planner-packs` split; GTNH (50k+ recipes) + additional packs bundled in all-in-one release; solver golden tests pass |
| **v0.13-alpha** | 5, 6 | UI/UX decisions doc; GTNH-grade recipe picker (amounts, machines, tiers); workbench shell + customizable side panel & node body + dynamic tier/parameter node icons; node editor reworked (app-owned state, link waypoints, link styles, no default snapping, smooth `showFlow`) |
| **v0.14-alpha** | 7 | Auto-arrange + Generate |
| **v1.0-Beta** | 8 + polish | See the criteria below |

**v1.0-Beta criteria** (proposal; adjust as you like):
- GameData v4 and the project file format are versioned and considered stable.
- At least 3 games supported; a "how to add a game" guide exists.
- Large-pack load performance: GTNH-scale pack (~200k recipes / ~57k resources) loads in `< 2 s` (parallel Stage 0 JSON parsing + Stage 8 chunking).
- No known crash or data-loss bugs; CI green on Windows and Linux.
- README, GIFs, `docs/solver.md` and `docs/gamedata-v4.md` are up to date.

---

## 3. How to run each task (the routine)

1. **Start a new conversation per task.** Long conversations waste quota and lose focus. Use `/compact` if one grows too long.
2. **Pick the model** given for the step (see the model guide below). For complex design or implementation tasks (**Neon**, **Orchestrator (Neon)**, or **Opus**), start the prompt with `/plan` so the agent proposes a plan before writing code and you approve it.
3. **Branch first (you do this)**: `git switch dev && git pull && git switch -c <branch-name-given-in-step>`.
4. **Paste the prompt.** Every prompt tells the agent to read this file and the rules file (`AGENTS.md`).
5. **Agents never touch git** (AGENTS.md Hard Rule 5). They leave changes uncommitted and end with a handover report and a suggested commit message. You review `git status` / `git diff`, then commit and push yourself.
6. **Run CI before merging.** `ci.yml` runs automatically for pull requests into `dev`/`main` and for pushes to them. For a feature branch without a PR, start it manually: GitHub → Actions → CI → "Run workflow" → pick the branch. Merge into `dev` only when CI is green. Merge `dev → main` only at a milestone, then tag the release.
7. **Write things down.** If the agent made a mistake you had to correct, use `/learn` (or add a line to the rules file) so the next agent doesn't repeat it.
8. **Record what each step produced** (a document, decisions) under `docs/design/` or `docs/audits/`. Later prompts refer to those files, which is how one conversation hands over to the next.

### Model roles (updated for Gemini 4 Neon & Hydrogen)

**Gemini 4 Neon** and **Gemini 4 Hydrogen** supersede **Argon** and **3.8 Flash** respectively (older steps 0–3 below retain their historical labels).

| Model | Strengths | Best used for |
|---|---|---|
| **Gemini 4 Hydrogen** (`Medium` / `High`) | Ultra-fast, native parallel file reads, low hallucination rate (~5× lower than 3.8 Flash), matches older Argon on hard coding benchmarks | Everyday coding, well-scoped features, tests, bug-audit scans, context gathering, migrations, and follow-up polish |
| **Gemini 4 Neon** (`High` / `XHigh`) | Near-Carbon reasoning, 1M context, lowest hallucination rate, strong multi-file refactoring & design; supersedes Argon and matches/edges Opus on most coding benchmarks | Architecture & algorithm design (`XHigh`), adversarial reviews, UI/UX audits, documentation synthesis, and complex C++ implementation |
| **Orchestrator (Neon)** | Pairs **Neon** (Architect/Planner/Reviewer) with **Hydrogen** (fast Executor/Builder) in one session with an automatic test-failure feedback loop | Medium-to-large **spec-driven implementation** tasks where a design doc already exists (e.g. 4a, 4c, 6.x, 7b, 7c) — Neon-grade judgment with faster execution and lower quota burn |
| **Claude Opus 5.5** *(optional / specialist)* | Slight qualitative edge in messy legacy/vendored C++ refactors and deep terminal debugging | Hardest vendored-library work (e.g. Step 6 `external/imgui-node-editor` state ownership) or as a second-opinion reviewer alongside Neon |

**Saving quota:**
- Prefer **Orchestrator (Neon)** over standalone **Neon (High/XHigh)** or **Opus** whenever a detailed design spec already exists — Neon plans/reviews while Hydrogen writes the code and runs tests.
- Before a heavy **Neon** or **Opus** design/audit task, have **Hydrogen** gather the raw codebase inventory first (e.g. Step 5), and pass that file in.
- Ask **Neon / Opus** for **decisions + core code**. Leave follow-up polish (renames, extra tests, changelog) to a **Hydrogen** conversation.
- If a session runs out of quota midway, ask it first: *"Write a handoff note to `docs/handoff/<step>.md`: what's done, what's left, open decisions."* A new conversation can continue from that file.

---

## 4. Steps and prompts

### Step 0 — Agent infrastructure · Flash · branch `chore/agent-infra` · ✅ done

The rules file is `AGENTS.md` in the repository root. After the first attempt, a review fixed: the git rule, the changelog policy, factual errors in `AGENTS.md` and `docs/solver.md`, the obsolete class comment in `FactorySolver.h`, and CI permissions/concurrency/timeouts. The prompt is kept below for reference.

> **Prompt:**
> ```
> Read docs/ROADMAP.md (sections 1 and 3) first.
>
> Task: set up agent infrastructure for this repo. Do the following:
>
> 1. Create a workspace rules file for Antigravity agents. Use the agy-customizations skill
>    to find the correct location and format. It must contain:
>    - Project summary (C++20, CMake 3.30+, ImGui docking, vendored imgui-node-editor in
>      external/, OR-Tools GLOP solver, nlohmann json, GoogleTest).
>    - Exact build and test commands for Linux and Windows (read readme.md,
>      .vscode/tasks.json and .github/workflows/release.yml for the real ones).
>    - Architecture map: src/core (data, graph, solver), src/editor, src/services, src/app,
>      with one line per important file describing its responsibility.
>    - Conventions you observe in the code (naming, header guards, logging, changelog
>      format in docs/CHANGELOG.md, commit message style from git log).
>    - Definition of done: builds without new warnings, all ctest tests pass, new
>      behaviour has tests, a CHANGELOG entry under "Unreleased" ONLY for user-visible
>      changes (the changelog is user-facing release notes).
>    - Hard rules: no Python or other new runtimes, no new dependencies without asking,
>      don't change the solver objective without a test, do one task at a time and don't
>      expand scope, never run git commands that change state (the human commits).
> 2. Add a GitHub Actions workflow .github/workflows/ci.yml that runs on push and
>    pull_request to dev and main: build + ctest on Linux and Windows. Reuse the
>    steps from release.yml, but don't package or release. Keep release.yml as it is.
> 3. FactorySolver.h refers to docs/solver_redesign_spec.md, which doesn't exist. Write
>    docs/solver.md describing the solver as implemented (variables, LIMIT/TARGET
>    semantics, the lexicographic stages, how machine_count is derived) from
>    FactorySolver.cpp and tests/test_factory_solver.cpp. Update the reference.
>
> Verify: configure, build and run ctest locally. Show me the rules file content and
> the test summary at the end.
> ```

**Review checklist:**
- Are the commands in the rules file correct? Try one yourself.
- Is CI green? Start it manually on the branch (Actions → CI → Run workflow) or open a PR into `dev`.
- Does `docs/solver.md` match how you understand the solver?

---

### Step 1 — Delete the in-app GameData editor · Flash · branch `refactor/remove-gamedata-editor`

> **Prompt:**
> ```
> Read docs/ROADMAP.md and the workspace rules file first.
>
> Task: completely remove the in-app Game Data Editor (decision D2).
>
> 1. Delete src/editor/game_data_editor/ and remove all wiring (Application.h/.cpp,
>    menus, windows, settings, session state, CMake).
> 2. In GameDataManager, remove every API that only the editor used (creating, renaming
>    or deleting resources/machines/recipes, saving game data files, icon setters, draft
>    state). KEEP: scanning game data packages, loading, alias resolution, lookups used by
>    the graph, solver, node editor, ProjectIo and UndoRedoSystem. Before deleting a
>    function, grep for its callers and list the removals with that evidence.
> 3. Remove or adapt the tests in tests/ that cover the removed code. Don't delete tests
>    for code that still exists.
> 4. Remove assets, settings keys and menu entries that only the editor used.
> 5. Add a CHANGELOG entry under "Unreleased".
>
> Don't refactor anything else. Verify: clean build, no new warnings, all tests pass.
> Report the net line count change (git diff --stat).
> ```

**Review checklist:** the app starts, opening and saving projects works, game data still loads, and no editor menu entries are left.

---

### Step 2a — Golden tests · Flash · branch `test/golden-tests`

> **Prompt:**
> ```
> Read docs/ROADMAP.md, the rules file and docs/solver.md first.
>
> Task: add golden (regression) tests that will protect the upcoming GameData v4
> rework. Don't change production code unless a test reveals a real bug; if it does,
> stop and report it to me instead of fixing it.
>
> 1. Project round-trip: build graphs programmatically (multiple nodes, multi-port
>    recipes, fan-out/fan-in, constraints, clock speed and production multiplier set),
>    save with ProjectIo, load again, and assert the graphs are equal (nodes, ports,
>    connections, constraints, parameters, positions).
> 2. Solver goldens: 5–8 realistic Satisfactory chains using the real data file in
>    data/game_data/satisfactory (e.g. iron plates; reinforced iron plates; a chain with
>    byproducts; a split/merge; a constrained middle stage; a 0% clock node). For each,
>    assert the port rates and machine counts with a tolerance. Compute expected values
>    by hand from the recipe data and write the arithmetic in comments; don't just copy
>    what the solver outputs.
> 3. Put them in tests/test_golden.cpp (or similar) and register them in tests/CMakeLists.txt.
>
> Verify: all tests pass locally.
> ```

### Step 2b — Scoped bug audit · Flash · one conversation per lens, in sequence

Run these **one after another**. Each one only writes findings; it doesn't fix anything. Skip the GameData code, because it gets rewritten in step 3.

> **Prompt template** (replace `<LENS>` and `<FILES>`):
> ```
> Read docs/ROADMAP.md and the rules file first.
>
> Task: bug audit, read-only. Don't modify source code.
> Scope: <FILES>
> Lens: <LENS>
>
> For each finding, write: severity (crash / data loss / wrong result / minor), file:line,
> what goes wrong, a concrete reproduction scenario or a failing test idea, and how
> confident you are. Don't report style issues or speculative "could be cleaner" items.
> Verify each finding by reading the actual call paths; if you can't build a concrete
> scenario, drop it.
> Append the results to docs/audits/bug-audit-v0.11.md under a heading for this lens.
> ```

| Run | `<LENS>` | `<FILES>` |
|---|---|---|
| 1 | Memory, lifetime, pointer/iterator invalidation | `src/core/graph/*`, `src/services/UndoRedoSystem.*` |
| 2 | Undo/redo symmetry: every command fully restores state, including IDs, positions, constraints | `src/services/UndoRedoSystem.*`, `src/editor/factory_planner/*` |
| 3 | File I/O robustness: corrupted or partial files, paths, encodings, atomic writes | `src/services/ProjectIo.*`, `SessionManager`, `SettingsManager`, `RecentFiles` |
| 4 | Solver correctness and edge cases: cycles, zero amounts, disconnected parts, infeasible constraints | `src/core/graph/FactorySolver.*` |
| 5 | App shell: multiple windows and tabs, the close/save flow, autosave, state that leaks between frames | `src/app/*` |

**Then:** go through `docs/audits/bug-audit-v0.11.md` yourself and mark each entry *fix* / *won't fix*. Fix them in Flash conversations, a few at a time:

> ```
> Read docs/ROADMAP.md, the rules file and docs/audits/bug-audit-v0.11.md.
> Fix findings #<n>, #<m> (marked "fix"). For each: first write a failing test that
> reproduces it, then fix it, then confirm the test passes. Mark the findings as fixed in
> the audit file. Add a CHANGELOG entry.
> ```

**→ Release v0.11-alpha.**

---

### Step 3 — GameData v4

#### 3a. Mechanics research · Flash (research agent) · no branch needed (writes a document)

> **Prompt:**
> ```
> Read docs/ROADMAP.md (decisions D5–D7) first, then src/core/data/GameData.h and
> src/core/graph/FactorySolver.cpp to understand the current data model.
>
> Task: research production mechanics across factory games, to feed the design of a
> generic, formula-driven game data schema. Games: Satisfactory (clock speed, somersloop
> amplification, power shards, variable-power recipes), Factorio (incl. Space Age:
> modules, beacons, quality, spoilage, productivity research, burner/fluid fuels),
> Factorio Overhauls: Pyanodons / Seablock (tiered fuel/steam temperatures, ash/spent
> fuel outputs, plant/animal modules, T.U.R.D. global tech upgrades), Dyson Sphere
> Program (proliferator modes, ray receivers, fractionators), Mindustry (Serpulo &
> Erekir: optional boosters, overdrive auras, tile attribute efficiency, heat scaling),
> GregTech: New Horizons (voltage tiers, overclocking rules, multi-amp/multi-energy
> hatches, coil heat bonuses, tier-gated byproducts, chance outputs, non-consumed
> catalysts/programmed circuits, multiblock parallels, Processing Array, GTNH crops (2.9 update),
> Forestry/Gendustry bees), Captain of Industry (workers, maintenance, electricity,
> computing, unity), Oxygen Not Included (thermal/SHC output temperatures, geyser
> dormancy cycles, wild vs domesticated plants), Anno 1800 (trade union specialists,
> input replacements, extra cycle byproducts, workforce), Against the Storm (star
> recipe ratings, rainwater engines, crit yield chance, ingredient categories), Create
> (stress units, RPM, blaze burner heat levels, sequenced assembly), Timberborn
> (workday hours, seasonal cycles, bots), Stationeers (pressure/temperature windows,
> gas laws).
>
> Produce docs/design/mechanics-matrix.md containing:
> 1. A table: mechanic | games | a short description with the concrete math | category:
>    PRE-SOLVE (changes recipe amounts, ports or time per node, keeping the LP linear),
>    POST-SOLVE (displayed metric only), or NON-LINEAR (can't be expressed in an LP;
>    say why, and whether an approximation exists).
> 2. For each game: the 3–5 mechanics that are must-haves for a useful planner.
> 3. A list of the node parameters, machine attributes and recipe attributes a schema
>    would need to cover all PRE-SOLVE mechanics.
> 4. Data availability: where each game's recipe data can be extracted from (game files,
>    official dumps, mods, wikis) and in what format.
> Cite sources (wiki URLs). Be concrete with the formulas; avoid vague descriptions.
> ```

#### 3b. Schema design · **Opus** · `/plan` · branch `design/gamedata-v4`

> **Prompt:**
> ```
> /plan
> Read docs/ROADMAP.md (all decisions), docs/design/mechanics-matrix.md,
> src/core/data/GameData.h, src/core/data/GameDataManager.cpp,
> src/core/graph/FactorySolver.cpp, src/core/graph/Node.h, and one existing data file
> under data/game_data/.
>
> Task: design GameData v4. This is a design discussion with me, not an implementation.
> The output is docs/design/gamedata-v4-spec.md.
>
> The spec must define:
> - The file structure (JSON): game metadata, units/time base, resources (items, fluids,
>   display units), machines (attributes, e.g. tier, speed, power), recipes (ports,
>   time, allowed machines), node parameter definitions (type, range, default, UI hint),
>   pre-solve formulas (amounts, conditional ports, crafting time), post-solve metric
>   formulas (display location: node body / tooltip / totals panel; how totals are
>   aggregated). Also a strategy for splitting very large datasets (GTNH has 50k+ recipes).
> - The expression language (decision D7): grammar, types, variables available in
>   pre-solve vs post-solve context, built-in functions (min, max, pow, clamp, lookup
>   tables, if/else), error reporting, and determinism. Keep it small.
> - How the solver consumes it: what gets evaluated per node before solving, why the
>   LP stays linear, what replaces Node::clock_speed / production_multiplier.
> - What the project file stores per node (parameter values, machine, recipe).
> - Validation rules (what a validator must reject, with example error messages).
> - Worked examples in the schema: Satisfactory constructor with clock speed + power;
>   GTNH macerator with byproducts only at HV+; GTNH crop manager driven by parameters;
>   DSP proliferator (extra products vs speed); Factorio assembler with modules + a beacon.
> - Explicit non-goals for v4.
>
> Ask me about real trade-offs before deciding them. Don't write C++ yet.
> ```

#### 3c. Adversarial review · **Argon** · same branch

> **Prompt:**
> ```
> Read docs/ROADMAP.md, docs/design/mechanics-matrix.md and docs/design/gamedata-v4-spec.md.
>
> Task: review the spec adversarially. Don't rewrite it.
> 1. Try to express each must-have mechanic from the matrix in the schema. For each, write
>    the schema snippet or explain why it can't be done or is awkward.
> 2. Find ambiguities, contradictions and under-specified parts in the expression language
>    and the validation rules.
> 3. Point out anything that would make the solver non-linear, or make loading 50k recipes slow.
> 4. Judge the UX cost for people writing game data by hand.
> Write the results to docs/design/gamedata-v4-review.md, ranked by severity, each with a
> concrete suggested fix.
> ```
Then, in a short follow-up (Opus if the issues are deep, otherwise Flash): *"Apply the accepted items from gamedata-v4-review.md to the spec."* You decide which items are accepted.

#### 3d. Core implementation · **Opus** · `/plan` · branch `feat/gamedata-v4-core`

> **Prompt:**
> ```
> /plan
> Read docs/ROADMAP.md, the rules file and docs/design/gamedata-v4-spec.md (final).
>
> Task: implement the GameData v4 core per the spec. This step does NOT touch the solver
> or the UI.
> - The new data model replaces the structs in src/core/data/GameData.h.
> - Loader + validator with error messages that say exactly what's wrong and where
>   (file, JSON path), as specified.
> - The expression engine (lexer, parser, AST, evaluator) as a separate unit under
>   src/core/expr/ with no ImGui dependency.
> - Thorough unit tests: expression parsing, evaluation and errors; loader happy path;
>   every validation rule.
> Keep the old code compiling if feasible; if not, list exactly what breaks and the
> plan for step 3e.
> ```

#### 3e. Solver and graph integration · **Opus** · `/plan` · branch `feat/gamedata-v4-solver`

> **Prompt:**
> ```
> /plan
> Read docs/ROADMAP.md, the rules file, docs/design/gamedata-v4-spec.md and docs/solver.md.
>
> Task: integrate GameData v4 into FactoryGraph, FactorySolver, Node, ProjectIo and
> UndoRedoSystem per the spec.
> - Evaluate the pre-solve formulas per node; feed the resulting coefficients and active
>   ports into the LP.
> - Replace Node::clock_speed / production_multiplier with schema-defined node parameters.
> - Machine or parameter changes that change the active ports must be undoable, and must
>   handle existing connections safely.
> - Evaluate the post-solve metrics after solving (per node + graph totals), exposed
>   through an API that the UI step will use.
> - Update docs/solver.md.
> The golden tests (tests/test_golden*) are the acceptance criteria: port them to v4
> data, with the same expected numbers.
> ```

#### 3f–3h. UI, data conversion, project format · Flash · one conversation each

> **3f UI:** `Read docs/ROADMAP.md, the rules file and docs/design/gamedata-v4-spec.md. Implement the node UI for v4: parameter widgets generated from the parameter definitions (respecting type, range and UI hints), post-solve metrics shown where the spec's display location says, and a graph totals panel. Keep the visuals simple and consistent with the current style; the visual redesign comes later (step 6). Undo/redo must work for parameter edits.`
>
> **3g Data:** `Read docs/ROADMAP.md, the rules file and the v4 spec. Convert data/game_data/satisfactory and data/game_data/mindustry to v4, including clock speed and power formulas for Satisfactory as in the spec examples. Do the conversion as a one-off (don't commit any script) and validate with the v4 loader in a test. Delete the old files.`
>
> **3h Format:** `Read docs/ROADMAP.md and the rules file. Add an explicit format version to the project file format. Reject unknown or newer versions with a clear error. Add a test.`

*(Step 3 code complete; `v0.12-alpha` release is combined with Step 4 so the first post-v4 release ships with `gamedata_tool`, `factory-planner-packs`, and GTNH + additional games.)*

---

### Step 4 — `gamedata_tool`, `factory-planner-packs` & GTNH import (decisions D3, D8, D12, D13)

**Design:** ✅ done → `docs/design/gamedata-tool.md` (decisions T1–T13). Each task below implements one part of it. Measure the 50k budgets (§4.5 of the design) on the synthetic package in 4a–4c and on real GTNH in 4e.

#### 4a. Tool core · **Orchestrator (Neon)** (or Neon High) · `/plan` · branch `feat/gamedata-tool-core`

> ```
> /plan
> Read docs/ROADMAP.md, the rules file and docs/design/gamedata-tool.md (§0–§2, §8, §9).
> Implement task 4a exactly as specified: the headless core_gamedata CMake target (remove
> texture fields and ImTextureID from core), LoadDiagnostic::subject, LoadReport::drop_root
> and LoadReport::notes, ReportGrouping, the gamedata_tool skeleton (gamedata_tool_lib +
> exe, exit codes, --json), and the commands init, validate (root-cause grouping, JSON
> schema v1), eval (+ --cases) and stats. Add a synthetic 50k package generator in the
> test helpers and report the load time. Tests per §9. Don't start 4b/4c work.
> ```

#### 4b. Icon tooling · **Hydrogen (High)** · branch `feat/gamedata-tool-icons`

> ```
> Read docs/ROADMAP.md, the rules file and docs/design/gamedata-tool.md (§2.2, §2.6, §3, §9).
> Implement task 4b: IconPak reader/writer (v1 format with name_slug), PngInfo, V-ICON-1,
> the "no icons" info note, icon checks in validate (lookup order T8), and check-icons /
> prune-icons / pack-icons with --from. Tests per §9 (Icons, IconPak rows).
> ```

#### 4c. Lazy icons + 50k pickers · **Orchestrator (Neon)** (or Neon High / Opus) · `/plan` · branch `feat/lazy-icons`

> ```
> /plan
> Read docs/ROADMAP.md, the rules file and docs/design/gamedata-tool.md (§4, §9).
> Implement task 4c: IconLoader (GL-free scheduling core) + IconCache replacing
> GameDataManager::loadTextures(), T8 source resolution and "no icons" mode, the cross-pack
> icon fallback with its Settings UI, RecipeSearchIndex, and ImGuiListClipper-based pickers.
> Report picker timing on the synthetic 50k package. Add a CHANGELOG entry.
> ```

#### 4d. Authoring docs + packs repo bootstrap · **Neon (High)** · branch `docs/pack-authoring`

> ```
> Read docs/ROADMAP.md, the rules file, docs/design/gamedata-v4-spec.md,
> docs/design/mechanics-matrix.md and docs/design/gamedata-tool.md (§2.7, §5, §6.1, App. A).
> Write docs/gamedata-v4.md (author reference, §5.4) and docs/authoring/pack-author-prompt.md
> (from Appendix A), embed both via `gamedata_tool guide`, and draft the factory-planner-packs
> bootstrap text files (README, AUTHORING.md, .gitignore, validate.yml) under
> docs/authoring/packs-repo-template/ for the human to copy into the new repo. No Python
> in this repo (D3): stdlib helpers such as common/png_resize.py are written in the packs
> repo during 4e.
> ```

#### 4e. Dogfood imports · you + **Hydrogen** (simpler games) / **Orchestrator (Neon)** (GTNH) in the packs repo

Use the bootstrap prompt (design Appendix A) on a **simpler game first** (Satisfactory from `Docs.json`, or DSP), then **GTNH**. Measure the §4.5 budgets, verify the recipe and machine pickers end-to-end, and turn any tool or app problems into small follow-up tasks.

*(Tracked in `factory-planner-packs`, independent of app Steps 5–6: GTNH Centrifuge icon namespace priority over Forestry, Oxygen/fluid icon background normalization, and postponed cell ↔ fluid tank conversion / mixer cell-vs-fluid recipe alternatives.)*

#### 4f. Packs split · **Hydrogen (Medium/High)** · branch `chore/packs-split`

> ```
> Read docs/ROADMAP.md, the rules file and docs/design/gamedata-tool.md (§6.2, §7).
> Implement the migration in §7: frozen fixtures in tests/data/ (FP_TEST_DATA_DIR), remove
> data/game_data/, FP_PACKS_DIR + --game_data_dir, packs.ref, release.yml (download pack
> zips from the packs.ref tag, validate --werror, all-in-one archive incl. gamedata_tool),
> ci.yml smoke test, README/AGENTS.md/CHANGELOG updates.
> ```

**→ Release v0.12-alpha.**

---

### Step 5 — Whole-app UI/UX audit · **Neon (High/XHigh)** (or Opus) · writes a document

First have **Hydrogen (Medium)** collect raw material (fast parallel scan):
> ```
> Read docs/ROADMAP.md and the rules file. Read-only task: list every user-facing
> feature, interaction, shortcut, menu, window, popup and setting in the app, with
> where each is implemented (file:line). Include node-editor library behaviours that are
> enabled (snapping, selection, link dragging, flow animation, context menus).
> Write the list to docs/audits/ui-inventory.md.
> ```

Then the premium audit:
> ```
> /plan
> Read docs/ROADMAP.md, docs/audits/ui-inventory.md and the v4 spec. Look at the code in
> src/editor/factory_planner/ and external/imgui-node-editor/ as needed.
>
> Task: a UI/UX audit of the whole app. Output: docs/design/ui-decisions.md with three
> sections: REMOVE / REVISE / ADD. Each item gets a rationale, priority and effort.
> Must cover:
> 1. **Workbench layout & customization** (VS Code-inspired ergonomics within Dear ImGui docking:
>    activity bar, collapsible/dockable sidebars & bottom panel, status bar, command palette,
>    customizable side-panel sections and node-body density/fields).
> 2. **GTNH-grade recipe picker**: show I/O icons + amounts, craft time, compatible machines/tiers,
>    and machine/category/tier filtering so users can compare and choose optimal recipes.
> 3. **Dynamic parameter/tier-driven node icons** (e.g. updating a machine's icon when its
>    voltage tier parameter changes — decide whether this needs a small GameData v4 schema extension).
> 4. **Node-editor rework** covering my requirements:
>    - node position and size owned by our Node class (the library keeps no node state of its own),
>    - link waypoints the user can add and drag, with the link passing through them,
>    - several link render styles (bezier / straight / right-angle),
>    - snapping off by default and configurable,
>    - showFlow lag with many links or at extreme zoom-out,
>    - which unused library features (groups, shortcut actions, config callbacks, crude_json,
>      examples/, docs/) should be pruned.
> Also judge discoverability, keyboard flow and readability of large graphs. Compare with tools
> like Satisfactory Tools, Factorio's FactoryPlanner, YAFC. Discuss the major items with me before
> finalizing them. End with a proposed split of step 6 into sequential tasks.
> ```

---

### Step 6 — UI/UX & node-editor rework · **Opus** or **Orchestrator (Neon)** · one `/plan` conversation per task from the split

Suggested split (ordered by daily usability impact; the Step 5 audit may refine it):
1. **GTNH-grade recipe picker** (`feat/recipe-picker-ux`, **Orchestrator (Neon)**): rich picker rows showing I/O amounts, craft time, compatible machines/tiers, and machine/category filters.
2. **Workbench shell + customizable side panel, node body & dynamic tier icons** (`feat/workbench-layout`, **Orchestrator (Neon)**): VS Code-inspired ImGui docking layout (activity bar, collapsible sidebars, status bar), configurable side panel and node-body view, and parameter/tier-driven node icons.
3. **App-owned node state** (`feat/ne-owned-state`, **Opus** or **Neon High**): position and size live in `Node`; the library reads them from us; saving, undo and copy/paste use our fields.
4. **Link waypoints + link styles** (`feat/ne-waypoints`, **Orchestrator (Neon)**): add, drag and delete points; links pass through them; saved and undoable; style setting.
5. **Snapping + `showFlow` performance** (`feat/ne-flow-lod`, **Orchestrator (Neon)**): snapping configurable and off by default; flow animation hidden when zoomed far out and only for on-screen links; measure the improvement with a stress scene.
6. **Pruning** (`refactor/ne-prune`, **Hydrogen High**): remove what the audit marked; behaviour unchanged, tests green.

> **Prompt template:**
> ```
> /plan
> Read docs/ROADMAP.md, the rules file and docs/design/ui-decisions.md
> (node-editor section). Implement task <N>: "<title>" exactly as specified there.
> external/imgui-node-editor is vendored and already heavily modified; changing it is
> allowed. Don't start other tasks from the split. Add tests where the logic can run
> without a window; describe the manual checks for the rest.
> ```

**→ Release v0.13-alpha.**

---

### Step 7 — Auto-layout, then Generate

**7a. Algorithm design · Neon (XHigh)** → `docs/design/auto-layout-and-generate.md`
> ```
> /plan
> Read docs/ROADMAP.md, the v4 spec, docs/solver.md and docs/design/ui-decisions.md.
> Design (no code):
> (1) Auto-layout for production graphs: layered layout (Sugiyama-style: cycle handling,
>     layer assignment, crossing reduction, coordinates) that uses real node sizes and
>     creates link waypoints for clean routing. It must work on selections and whole graphs.
> (2) Generate: given available inputs (with limits) and desired outputs, choose recipes
>     and machine counts with an OR-Tools LP over v4 data. Cover the objective options
>     (minimize raw input / machines / power), alternate recipes, byproducts, and
>     infeasibility reporting. Then build the graph and place it with auto-layout.
> Include complexity notes and the test strategy.
> ```

**7b. Auto-arrange · Orchestrator (Neon)** (or Opus) (`feat/auto-layout`). **7c. Generate · Orchestrator (Neon)** (or Opus) (`feat/generate`). Both use `/plan` and the template: *"Implement part X of docs/design/auto-layout-and-generate.md."*

**7d. Generator hardening, CLI harness & Simplicity MILP** → `docs/design/generator-hardening-and-simplicity.md`
Follow-up stabilization after real-pack testing (Mindustry → Satisfactory → Factorio → GTNH):
1. **7d.1 (`chore/generator-cli-and-logging`):** Lower default `VLOG` to `0`, add concise `ProductionGenerator` summary logs, and add a headless C++ `generate` CLI tool for rapid real-pack experimentation/debugging.
2. **7d.2 (`perf/generator-stage-f-and-scaling`):** Eliminate redundant per-param `evaluateNode` calls in Stage F (~550 ms GTNH stall) and add Stage D column scaling (`1e11` conditioning fix).
3. **7d.3 (`feat/generator-simplicity-milp`):** Write G11 addendum in `docs/design/auto-layout-and-generate.md`, then implement discrete node-count / built-machine MILP (`HIGHS`/`SCIP`/`CBC` + LP fallback), Simplicity tolerance slider, and honest built/eff machine readout; validate on Mindustry → Satisfactory → Factorio.
4. **7d.4 (`fix/generator-large-cone`):** Use CLI traces to fix GTNH `largeConeMode` OreDict forward-BFS and non-monotonic fanout eviction (Strict Oil Berry / Oil Berry + Nitrogen → High Octane Gasoline).

**→ Release v0.14-alpha.**

---

### Step 8 — Audits round 2 → v1.0-Beta backlog

- **Large-pack load `< 2 s`** (`perf/parallel-pack-load`, **Orchestrator (Neon)**): parallelize Stage 0 JSON shard parsing and Stage 8 recipe validation with deterministic merge so GTNH (~200k recipes) loads under 2 seconds.
- Re-run the step 2b bug-audit template over **all** code, including the new GameData, expression and node-editor code, using **Hydrogen (High)**. Write to `docs/audits/bug-audit-v0.14.md`.
- Feature-suggestion audit (**Hydrogen High** or **Neon Medium**): *"Compare Factory Planner (read docs/ROADMAP.md and the code) with Satisfactory Tools, Factorio's FactoryPlanner, Helmod and YAFC. List missing features that matter for planning, with value and effort. Write to docs/audits/feature-ideas.md."*
- **Consolidation · Neon (High):** *"Read all files in docs/audits/. De-duplicate and rank them into a v1.0-Beta backlog in docs/design/beta-backlog.md, checked against the v1.0-Beta criteria in docs/ROADMAP.md."*

Work through the backlog, then **release v1.0-Beta**.

---

## 5. Model & quota plan (remaining Steps 4–8)

| Step | Neon (`High`/`XHigh`) | Orchestrator (Neon) | Opus *(optional)* | Hydrogen (`Medium`/`High`) |
|---|---|---|---|---|
| 4 `gamedata_tool` & packs | 1 (4d docs) | 2 (4a core, 4c lazy icons) + 4e GTNH | 0–1 (optional for 4c threading) | 2 (4b icons, 4f split) + 4e simpler packs |
| 5 UI/UX audit | 1 (UI/UX decisions) | — | — | 1 (UI inventory) |
| 6 Node editor | 0–1 (6.1 state ownership, or review) | 2 (6.2 waypoints, 6.3 flow LOD) | 1 (6.1 vendored-lib state ownership) | 1 (6.4 pruning) |
| 7 Layout + Generate | 1 (7a algorithm design, `XHigh`) | 2 (7b auto-arrange, 7c generate) | — | — |
| 8 Audits & consolidation | 1 (Beta backlog) | — | — | 5–6 (bug-audit lenses + feature audit) |
| **Total (remaining)** | **~4–5** | **~6 (+4e)** | **~1–2** | **~9–10 (+4e)** |

With **Hydrogen** handling all routine coding, audits, and migrations, and **Orchestrator (Neon)** handling spec-driven multi-file implementations, standalone **Neon (`High`/`XHigh`)** and **Opus** are reserved for high-leverage design, audits, and the trickiest vendored-library C++ refactors.
