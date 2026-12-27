# Factory Solver

`FactorySolver` (`src/core/graph/FactorySolver.h`, `src/core/graph/FactorySolver.cpp`) computes the steady-state flow rates, machine counts, craft rates, and post-solve metrics of a factory graph by combining **GameData v4 expression evaluation** (`NodeEvaluator`) with a **Linear Program (LP)** solved per weakly connected component using Google OR-Tools' **GLOP** simplex solver.

This document describes the **v4 two-phase evaluation and 4-stage lexicographic LP formulation** implemented by `FactorySolver`: pre-solve expression evaluation, connected-component partitioning over active elements, port constraint modes (`AUTO`, `LIMIT`, `TARGET`, `PUSH`), the sink-dedicated and target-serving subgraphs, no-overflow rules, the 4-stage lexicographic optimization sequence, and post-solve metric evaluation.

---

## 1. Two-Phase Evaluation Model & Canonical Rate Units

Under GameData v4 (`docs/design/gamedata-v4-spec.md` §7), all user- and profile-defined formulas are functions of fixed parameters (`param.*`, `global.*`, `machine.*`, `recipe.*`, `port.*`, `metric.*`), never of the unknown LP flow variables. Evaluation is therefore split into three stages around a purely linear LP:

1. **Pre-Solve Evaluation (`NodeEvaluator::evaluateNode`):**
   - Resolves project-wide global parameters (`resolveProjectGlobals(pkg, graph.getGlobals())`).
   - For each node $n$, evaluates its assigned machine's `profile` against `node.params`, resolved globals, and custom attributes:
     - **Effective craft duration:** $t'_n = \text{eval.craft\_time\_s} > 0$ (in seconds).
     - **Effective port stoichiometry & activity:** For every recipe port (`in:i`, `out:i`) and machine extra port (`xin:<id>`, `xout:<id>`), evaluates whether the port is `active` (`when` predicate is true and evaluated amount $> 0$), its resolved `resource_key` (static `resource` or `resource_from_param`), and its effective amount per craft $a_p = \text{amount\_per\_craft}$.
   - **Error / Blocked / Muted Exclusion:** If a node is unresolved (`node.is_unresolved`), effectively muted (`graph.isNodeEffectivelyMuted(node.id)`, i.e. `node.muted == true` or any ancestor `Subgraph` has `muted == true`), lacks a valid recipe or machine, or its `NodeEval` status is `EVAL_ERROR` or `BLOCKED` (including $t'_n \le 0$ or no active ports with $a_p > 0$), the node is excluded from the LP and its ports, incident wires, `machine_count`, `crafts`, and metrics are clamped to `0`. Muting is a plain on/off switch: an effectively muted node is excluded by `isNodeActiveInSolver()` and its incident wires become `WireState::INACTIVE`, so the solver produces the exact same result on the remaining graph as if the muted node (or muted subgraph subtree) and its wires were temporarily deleted (while preserving all node settings, parameters, constraints, individual `node.muted` flags, and wires in the project).
   - **Wire States (`Connection::state`):** Each connection $c = (p_{\text{out}} \to p_{\text{in}})$ is classified by `FactoryGraph::updateWireStates()`:
     - `WireState::OK`: Both endpoint nodes are effectively unmuted and resolved, both ports are `active`, and both ports currently resolve to the same `resource_key`.
     - `WireState::INACTIVE`: At least one endpoint node is effectively muted (`graph.isNodeEffectivelyMuted(id) == true`) or at least one endpoint port is currently inactive (`!port.active`), while resources do not conflict. The wire remains in the project and graph, but is excluded from the LP ($F_c = 0$).
     - `WireState::INVALID`: Both endpoint nodes are effectively unmuted and both endpoint ports are active, but their resolved `resource_key`s differ (e.g. after changing a `resource_from_param` selector), or an endpoint is unresolved. Excluded from the LP ($F_c = 0$).

2. **Canonical LP Rate Unit (`units.time_base`):**
   - Every solver variable ($R_p$, $F_c$, $E_p$) and every stored `Port::user_constraint` is expressed in **items per `units.time_base`** (`"s"`, i.e., items per second).
   - Project `rate_unit` (`"s"`, `"m"`, `"h"`) is a display/input conversion applied only at the UI and test helper boundary (`GameData::toDisplayRate` / `fromDisplayRate`). Changing `rate_unit` never mutates stored `user_constraint` values or re-triggers the LP.

---

## 2. Graph Elements & Connected Component Partitioning

Before building LP variables or resolving `AUTO` constraint modes, `FactorySolver::solve` refreshes pre-solve evaluations and partitions the active graph into **weakly connected components** $\mathcal{K}$ over the undirected projection of nodes and **`WireState::OK`** connections (including inactive/error nodes only for failure isolation bookkeeping, while only `EvalStatus::OK` nodes and active ports enter the LP constraints).

Each component $K = (\mathcal{N}_K, \mathcal{P}_K, \mathcal{W}_K) \in \mathcal{K}$ is analyzed and solved in its own independent `MPSolver` pass:
- **Active Nodes ($\mathcal{N}_K$):** Each active node $n \in \mathcal{N}_K$ is either a `Recipe` node (running `selected_recipe_key` on `machine_key` with schema-defined parameters `node.params`, writing back solved `machine_count` $M_n$ and `crafts` $\text{crafts}_n$) or a **virtual resource terminal** (`NodeKind::ResourceSource` import with 1 active output `out:0`, or `NodeKind::ResourceSink` export with 1 active input `in:0`, both with $a_p = 1$, $t'_n = 1$, zero machine-activity objective weight $w_n = 0$, zero `machine_count`/`crafts`, and zero post-solve pack metrics). Muting a virtual terminal excludes it identically to deletion.
- **Active Ports ($\mathcal{P}_K = \mathcal{P}^{\text{in}}_K \cup \mathcal{P}^{\text{out}}_K$):** Input and output pins on active nodes in $\mathcal{N}_K$ for which `port.active && port.amount_per_craft > 0` (spanning both recipe ports `in:i`/`out:i` and active machine extra ports `xin:<id>`/`xout:<id>`). Inactive ports (`!port.active` or `amount_per_craft <= 0`) are clamped to $R_p = 0, E_p = 0$ and ignored by all structural sets and LP constraints.
  - Each port $p$ has a `slot_key`, a `user_constraint` ($-1$ when unconstrained, $\ge 0$ when active), a `constraint_mode` (`ConstraintMode::{AUTO, LIMIT, TARGET, PUSH}`), a solved `rate` $R_p$, and (for wired output ports) an unconsumed `excess_rate` $E_p$.
- **Active Connections ($\mathcal{W}_K$):** Directed edges $c = (p_{\text{out}} \to p_{\text{in}})$ in $K$ with `c.state == WireState::OK` between active ports of the same resource, each carrying a solved `rate` $F_c$.
- **Component Failure Isolation:** If one component $K \in \mathcal{K}$ fails to solve (`INFEASIBLE`, `UNBOUNDED`, or `ERROR`), only the nodes, ports, connections, and metrics belonging to $K$ are zeroed; all other valid components retain their solved rates, machine counts, and metrics.

### Structural Subsets within Component $K$

For each component $K$, let $W^+(p)$ and $W^-(p)$ denote the outgoing and incoming `WireState::OK` connections of active port $p$, and $\nu(p) \in \mathcal{N}_K$ the node owning $p$:

- **Raw Sources ($\mathcal{B}^{\text{raw}}_K$, Rule R1):** Active output ports of nodes that have **zero active input ports** ($\mathcal{P}^{\text{in}}(n) = \emptyset$) and at least one active output port ($\mathcal{P}^{\text{out}}(n) \neq \emptyset$). (In GameData v4, extraction recipes simply have `in = []`; there is no `"nothing"` sentinel resource.)
- **Unwired Imports ($\mathcal{B}^{\text{imp}}_K$):** Active input ports with no incoming `OK` connections ($W^-(p) = \emptyset$).
- **Exports ($\mathcal{X}_K$):** Active output ports with no outgoing `OK` connections ($W^+(p) = \emptyset$).
- **Sinks ($\mathcal{S}_K$, Rule R1):** Active nodes $n \in \mathcal{N}_K$ that have at least one active input port ($\mathcal{P}^{\text{in}}(n) \neq \emptyset$) and **zero active output ports** ($\mathcal{P}^{\text{out}}(n) = \emptyset$, e.g. disposal recipes with `out = []`).
- **Sink-Dedicated Subgraph ($\mathcal{S}^+_K$):** The set of active nodes $n \in \mathcal{N}_K$ that have at least one directed path (along `OK` wires) to $\mathcal{S}_K$, and for which **every** directed path starting at $n$ terminates at a sink in $\mathcal{S}_K$ without ever visiting an export port in $\mathcal{X}_K$, a pre-resolved active `TARGET` port ($g > 0$), or an explicit `PUSH` port. Computed once before Step 3 of `AUTO` resolution via backward reachability:
  1. $R_{\text{sink}} = \text{BackwardBFS}(\mathcal{S}_K)$
  2. $B = \{\nu(p) \mid p \in \mathcal{X}_K \cup G^{\text{pre}}_K \cup P^{\text{push,expl}}_K\} \cup (\mathcal{N}_K \setminus R_{\text{sink}})$
  3. $\mathcal{S}^+_K = R_{\text{sink}} \setminus \text{BackwardBFS}(B)$

---

## 3. Port & Node Machine-Count Constraint Modes & `AUTO` Resolution

Every port $p$ carries a `ConstraintMode` (`AUTO`, `LIMIT`, `TARGET`, `PUSH`), and every node $n$ may additionally carry a rated **machine-count constraint** (`node.machine_constraint >= 0`, derived from `node.machine_constraint_expr`) with `node.machine_constraint_mode` (`AUTO`, `LIMIT`, `TARGET`, `PUSH`; unrated `PUSH` is not offered on nodes—when `node.machine_constraint < 0`, the node has no machine constraint).

For any active node $n$ with reference port $p_{\text{ref}} = \text{ref}(n)$ ($a_{p_{\text{ref}}} > 0$) and effective craft time $t'_n > 0$, machine count is linear in reference-port flow:
$$M_n = w_n R_{p_{\text{ref}}}, \qquad w_n = \frac{t'_n}{a_{p_{\text{ref}}}}$$
A machine-count constraint $g_n = \text{node.machine\_constraint} \ge 0$ is therefore represented identically as an equivalent reference-port ceiling and goal rate:
$$g^{\text{ref}}_n = \frac{g_n}{w_n} = g_n \cdot \frac{a_{p_{\text{ref}}}}{t'_n}, \qquad \frac{M_n}{g_n} = \frac{R_{p_{\text{ref}}}}{g^{\text{ref}}_n}$$

| Mode | Semantics |
| :--- | :--- |
| **`AUTO`** | Default. Resolved per component $K$ into `LIMIT`, `TARGET`, or `PUSH` (see below). |
| **`LIMIT`** | Hard capacity ceiling: $R_p \le c$ (port) or $R_{p_{\text{ref}}} \le g^{\text{ref}}_n$ (node, i.e. $M_n \le g_n$). Never actively pulls or pushes flow. Setting $g_n = 0$ enforces $M_n = 0$ cleanly without muting wires. |
| **`TARGET`** | Demand pull goal: enforces $R_p \le g_p$ (or $M_n \le g_n$) and maximizes saturation $R_p / g_p \to 1$ (or $M_n / g_n \to 1$) in Stage 1 by pulling from upstream. |
| **`PUSH`** | Supply push goal:<li>**Rated (`user_constraint >= 0` on port, or `machine_constraint >= 0` on node):** enforces ceiling, maximizes saturation in Stage 1, and forces $E_q = 0$ on all downstream wired output ports reachable from the port (or from **all** active output ports of the node).</li><li>**Unrated (`user_constraint < 0`, ports only):** imposes no numeric rate ceiling or Stage 1 goal, but forces $E_q = 0$ on downstream non-target-serving wired output ports $q \in \mathrm{Cl}_{\neg\mathcal{T}}(p)$.</li> |

### 3-Step `AUTO` Resolution within Component $K$

For active ports $p \in \mathcal{P}_K$ with `constraint_mode == ConstraintMode::AUTO` and active nodes $n \in \mathcal{N}_K$ with `machine_constraint >= 0` and `machine_constraint_mode == ConstraintMode::AUTO`:

1. **Step 1 — Non-Boundary Ports, Virtual Terminals & Non-Raw Node Constraints:**
   - **Ports:**
     - **Virtual `ResourceSink` (`in:0`):** Mirrors an export port $\mathcal{X}_K$: a positively constrained (`user_constraint > 0`) `AUTO` port resolves to **`TARGET`** in Step 1 (entering $G^{\text{pre}}_K$, `B_seeds`, $G_K$, and seeding $\mathcal{T}_K$ so side-exports pull alongside other targets simultaneously); zero-constrained or unconstrained `AUTO` resolves to **`LIMIT`** (passive sink that absorbs upstream `PUSH` / coproduct surplus in Stage 2a and pulls `0` in demand-driven components).
     - **Other non-boundary ports:** Wired input ports ($p \in \mathcal{P}^{\text{in}}_K \setminus \mathcal{B}^{\text{imp}}_K$) resolve to **`LIMIT`**; non-raw output ports ($p \in \mathcal{P}^{\text{out}}_K \setminus \mathcal{B}^{\text{raw}}_K$) resolve to **`TARGET`**.
   - **Intermediate / export nodes** (has active inputs and active outputs): resolve to **`LIMIT`** if $g_n = 0$, if node $n$ has a positive `TARGET` on one of its own ports, if another pre-resolved effective `TARGET` (Step-1 `TARGET` port or explicit `TARGET` node with $g > 0$) exists **strictly downstream** of $n$ (reachable via directed `OK` wires without $n$ being reachable back), or if another positive `AUTO` intermediate/export node constraint exists strictly downstream of $n$; otherwise resolve to **`TARGET`** (so parallel non-upstream branches pull their requested machine count even when a sibling branch has a port `TARGET`, while upstream nodes act as capacity caps without creating unwanted excess).
   - **Sink nodes** ($\mathcal{S}_K$, 0 active outputs): resolve to **`LIMIT`** if $g_n = 0$ or if $K$ already has any effective `TARGET` or explicit `PUSH` (port or node); otherwise resolve to **`TARGET`**.
2. **Step 2 — Sink-Dedicated Subgraph:** Compute $\mathcal{S}^+_K$ using all pre-Step-3 effective `TARGET`s ($g > 0$, ports and nodes) and explicit `PUSH`es (ports and rated nodes) in $B$.
3. **Step 3 — Boundary Supply Ports ($p \in \mathcal{B}^{\text{raw}}_K \cup \mathcal{B}^{\text{imp}}_K$, including virtual `ResourceSource` `out:0`) & Raw Source Nodes (0 active recipe inputs, 0 wired extra inputs):**
   - **Demand-Driven Component** ($K$ has $\ge 1$ effective `TARGET` port or node with $g > 0$; a `TARGET` with $g = 0$ is only a zero cap and does not switch $K$ into demand mode): every unresolved `AUTO` boundary port and raw source node constraint resolves to **`LIMIT`**.
   - **Supply-Driven Component** ($K$ has $0$ effective `TARGET`s):
     - *Auxiliary sink-supplier demotion:* If $\mathcal{N}_K \setminus \mathcal{S}^+_K \neq \emptyset$ and the owner node lies in $\mathcal{S}^+_K$, the `AUTO` port (or `AUTO` raw source node, checked across all of its active output ports) is demoted to **`LIMIT`** if and only if every sink $s \in \mathcal{S}_K$ reachable from it is reached exclusively through sink input port(s) that have no directed path from $\mathcal{N}_K \setminus \mathcal{S}^+_K$, while $s$ has at least one other input port that *does* have a directed path from $\mathcal{N}_K \setminus \mathcal{S}^+_K$.
     - All other positive `AUTO` boundary supply ports and raw source nodes resolve to **`PUSH`** (and $g_n = 0$ resolves to **`LIMIT`**).

---

## 4. Variables & Hard Constraints

### LP Variables (per Component $K$)

All variables are non-negative ($\ge 0$) and expressed in items per `units.time_base` (`items/s`):

| Variable | Created for | Meaning |
| :--- | :--- | :--- |
| $R_p \ge 0$ | Every active port $p \in \mathcal{P}_K$ | Flow rate through port $p$ |
| $F_c \ge 0$ | Every `WireState::OK` connection $c \in \mathcal{W}_K$ | Flow rate along wire $c$ |
| $E_p \ge 0$ | Every wired active output port $p \in \mathcal{P}^{\text{out}}_K$ ($W^+(p) \neq \emptyset$) | Unconsumed production on port $p$ |
| $S \in [0, 1]$ | Stage 1 (when $G_K \neq \emptyset$) | Common water-filling saturation fraction |
| $hi^{\text{ns}}_p, lo^{\text{ns}}_p \ge 0$ | Every active output port $p$ with $\ge 2$ outgoing `OK` wires to $(\mathcal{N}_K \setminus \mathcal{S}^+_K) \setminus \mathcal{T}_K$ | Max and min branch flow across non-sink, non-target-serving outgoing wires of $p$ |
| $hi_p, lo_p \ge 0$ | Every active port $p$ with $\ge 2$ outgoing or $\ge 2$ incoming `OK` wires | Max and min branch flow across all `OK` wires of $p$ |

### Hard Constraints

1. **Pre-Evaluated Recipe & Extra-Port Stoichiometry:**
   For each active node $n \in \mathcal{N}_K$, let $p_{\text{ref}} = \text{ref}(n)$ be its **reference port**, chosen as the first active input port with $a_p > 0$, or if $n$ has no active input ports (a raw source), the first active output port with $a_p > 0$.
   - All active ports $p \in \mathcal{P}(n)$ (both recipe ports `in:i`/`out:i` and active machine extra ports `xin:<id>`/`xout:<id>`) are locked in exact linear proportion to $p_{\text{ref}}$ using their pre-evaluated amounts per craft $a_p = p.\text{amount\_per\_craft} > 0$, normalized by $c_{\max} = \max(a_{\text{ref}}, a_p)$ so every row's largest coefficient is $1$:
     $$\frac{a_{\text{ref}}}{c_{\max}} \cdot R_p - \frac{a_p}{c_{\max}} \cdot R_{\text{ref}} = 0 \qquad \forall p \in \mathcal{P}(n) \setminus \{p_{\text{ref}}\}$$
   - Because $a_p$ already incorporates any profile `input_amount` / `output_amount` scaling (such as `port.chance`, productivity bonuses, or fuel consumption per craft), the LP constraint is purely linear in $R_p$.
2. **User Rate & Machine-Count Ceilings:** Every active port $p \in \mathcal{P}_K$ with `user_constraint >= 0` enforces $R_p \le p.\text{user\_constraint}$, and every active node $n \in \mathcal{N}_K$ with `machine_constraint >= 0` enforces $R_{\text{ref}(n)} \le g^{\text{ref}}_n$ (equivalently $M_n \le g_n$).
3. **Wire Flow Conservation (over `WireState::OK` wires):**
   - Wired active output port ($W^+(p) \neq \emptyset$): $R_p - E_p - \sum_{c \in W^+(p)} F_c = 0$
   - Wired active input port ($W^-(p) \neq \emptyset$): $\sum_{c \in W^-(p)} F_c - R_p = 0$
4. **No-Overflow Rules ($E_p = 0$):**
   Let:
   - $G_K$ be the union of all **active goals** of $K$: active ports $p$ with $p.\text{user\_constraint} > 0$ and $\text{mode}(p) \in \{\text{TARGET}, \text{PUSH}\}$, together with active nodes $n$ with $n.\text{machine\_constraint} > 0$ and $\text{mode}(n) \in \{\text{TARGET}, \text{PUSH}\}$ (targeting $R_{\text{ref}(n)} \to g^{\text{ref}}_n$).
   - $\mathcal{T}_K = \text{BackwardBFS}(\{\nu(g) \mid g \in G_K \land \text{mode}(g) = \text{TARGET}\}) \setminus \mathcal{S}^+_K$ be the **target-serving subgraph** of $K$.
   - $P^{\text{push,rated}}_K$ include all rated `PUSH` ports ($p.\text{user\_constraint} > 0$) and **all** active output ports of every rated `PUSH` node ($n.\text{machine\_constraint} > 0$).
   - $Z_K = \{p \in \mathcal{P}^{\text{out}}_K \mid W^+(p) \neq \emptyset \land p \in \mathrm{Cl}(P^{\text{push,rated}}_K) \cup \mathrm{Cl}_{\neg\mathcal{T}}(P^{\text{push,unrated}}_K)\}$ be the **push-driven no-overflow port set**, where $\mathrm{Cl}$ is forward reachability over `OK` wires and active node input$\to$output links, and $\mathrm{Cl}_{\neg\mathcal{T}}$ restricts internal node traversal to $n \in \mathcal{N}_K \setminus \mathcal{T}_K$.

   Then $E_p$ is fixed to zero (`excess->SetUB(0.0)`) on every wired active output port $p$ satisfying:
   - **Rule 1:** $p \in Z_K$ (push-driven paths cannot dump flow into unconsumed wire excess), OR
   - **Rule 2:** $\nu(p) \notin \mathcal{T}_K$ (nodes outside the target-serving subgraph cannot generate unconsumed wire excess), OR
   - **Rule 3:** $\nu(p) \in \mathcal{T}_K$, $p$ itself is not an active `TARGET` goal, $\nu(p)$ does not have an active `TARGET` machine-count goal, $\nu(p)$ has no active `TARGET` goal on its input ports, $\nu(p)$ has no other active output port $q \neq p$ serving a `TARGET` ($q$ is an active `TARGET` goal or has an outgoing `OK` wire to $\mathcal{T}_K$), and $p \notin \mathrm{Cl}(P^{\text{push,unrated}}_K)$ (single-output intermediate nodes in $\mathcal{T}_K$ cannot generate unconsumed wire excess to compress upstream waste).

   Consequently, $E_p > 0$ is permitted **only** on target-serving ports that are themselves `TARGET` goals, belong to a node with an active `TARGET` machine-count constraint, share a node with an input `TARGET` or another target-serving co-product output, or receive recycled unrated `PUSH` flow, allowing co-product/byproduct and capped-target shedding without multi-input waste compression.

---

## 5. The 4-Stage Lexicographic Solve

Each component $K$ is solved through a fixed sequence of LP stages.

### Numerical Conditioning, Tolerances & GLOP Stability

Because all factory stoichiometry, wire conservation, and branch-balance equations are homogeneous in flow rates while user constraints and resource rates can span 14+ orders of magnitude within a single component (from $< 10^{-4}$ catalysts/s up to $> 10^{10}$ EU/t), `FactorySolver` conditions each component LP as follows:
- **Per-Resource BFS Scaling ($\sigma_r$ / $\sigma_K$):** Before creating variables for component $K$, `m_rateScale` ($\sigma_K$) is computed as the geometric mean of all finite positive port `user_constraint` values and equivalent machine-constraint reference rates $g^{\text{ref}}_n$ in $K$ (or $1$ if none). `computeComponentResourceScales` then seeds per-resource scales $\sigma_r$ from the geometric mean of positive constraints on each resource $r$ and propagates stoichiometry ratios $\sigma_q = \sigma_p \cdot (a_q / a_p)$ via BFS across active recipe nodes (clamped to $[10^{-18}, 10^{18}]$), falling back to $\sigma_K$ for unseeded resources. All LP flow variables solve in per-resource scaled coordinates $R'_p = R_p / \sigma_p$, $F'_c = F_c / \sigma_c$, $E'_p = E_p / \sigma_p$ with scaled ceilings $c'_p = c_p / \sigma_p$ and $g^{\prime\text{ref}}_n = g^{\text{ref}}_n / \sigma_{\text{ref}(n)}$, and stoichiometry rows divide by $\max(a_{\text{ref}}\sigma_p, a_p\sigma_{\text{ref}})$ so both variables and matrix entries stay near $O(1)$ while preserving exact physical objectives across all stages. Post-solve values snap scaled simplex noise $|v'| < 10^{-13}$ to $0$, then unscale by $\sigma_p$ (or $\sigma_c$) and snap unscaled $|v| < 10^{-9}$ to $0$.
- **GLOP Preprocessor Tolerance:** For `GLOP_LINEAR_PROGRAMMING`, `preprocessor_zero_tolerance` is set to $10^{-14}$ (tightened from GLOP's default $10^{-9}$). GLOP's default $10^{-9}$ relative bound-snapping tolerance conflicts with its absolute $10^{-6}$ postsolve residual check on `= 0` equality rows (`IMPRECISE` / `ABNORMAL`) and drops small matrix entries in wide-range constraints; $10^{-14}$ prevents both while preserving presolve speed.
- **Stage-Lock Tolerances, Reduced-Cost Zero-Fixing & Row Normalization:** `solveStage` normalizes every stage objective by its maximum absolute coefficient $c_{\max}$ before solving and restores the physical objective value $z^\star = c_{\max} \cdot z'^\star$. After each intermediate stage $k \in \{1, 2, \dots\}$ achieves optimum $z^\star$, `lockStage` computes the normalized optimum $z'^\star = z^\star / c_{\max}$ and locks the normalized row within $k \cdot \tau(z'^\star)$ where $\tau(z'^\star) = \max(10^{-12}, 10^{-8} \cdot |z'^\star|)$ (computing tolerance in row-normalized coordinates so large $c_{\max}$ values never crush tolerance below floating-point precision). When minimizing a sum of strictly positive-weighted non-negative variables (such as Stage 2a excess or Stage 3b sink flow) achieves $z'^\star \le 10^{-13}$ with every term genuinely non-basic (`AT_LOWER_BOUND`, `lb == 0`, $|v'| \le 10^{-15}$), each variable in the stage is fixed directly to $0$ (`ub = 0`), while `BASIC` variables carrying unavoidable trace flow/excess are never zero-locked. When $z'^\star > 10^{-13}$ on a minimization stage, any non-basic variable (`AT_LOWER_BOUND`) at `lb == 0` with $|v'| \le 10^{-13}$ and strictly positive normalized reduced cost $\bar{c} > 10^{-6}$ is fixed directly to $0$ (`ub = 0`), preventing later stages (such as Stage 4 branch balancing) from spending stage-lock tolerance slack to leak $\sim 10^{-6}$ phantom flow into idle branches while leaving zero-reduced-cost alternative optima completely free. On excess (`2a`) and fairness balance (`2c.2`, `4`) stages, when resource scale weights span $> 10^6$, weights are clamped to $[10^{-6} \sigma_{\max}, \sigma_{\max}]$ so small-rate splitters stay well above GLOP's dual tolerance without altering any graph within normal $10^6$ spans. Symmetrically, when Stage 1 locks a bottlenecked goal (either as the final single goal under `maximize S` or during individual suspect verification under `maximize R'_i`), `fixStage1OptimalFaceZeros` pins any non-basic flow/excess variable at `lb == 0` with $|v'| \le 10^{-13}$ and strictly negative reduced cost $\bar{c} < -\max(10^{-12} \cdot \text{obj\_scale}, 10^{-7} \cdot |\bar{c}|_{\max})$ to `ub = 0`, preventing Stage 2b from exploiting Stage 1's lock-tolerance slack to divert `PUSH` supply into strictly less-efficient parallel branches while preserving equal-efficiency alternative optima for Stage 4 balancing. Stage 1 saturated goal lower bounds include $10^{-11}\max(1, g'_p)$ slack, and bottlenecked goal lower bounds use $\tau_1(v) = \max(10^{-12}, 10^{-9} \cdot |v|)$.
- **Defensive GLOP Recovery & Lock Relaxation (`solveCurrentModel`):** If GLOP returns `ABNORMAL` or `INFEASIBLE` (or spurious `UNBOUNDED` on mathematically bounded-below minimization stages 2a–4, never on Stage 1 maximization where genuine unbounded cycles must report `UNBOUNDED`), `solveCurrentModel` retries along a deterministic ladder: fresh basis (`INCREMENTALITY_OFF`), `PRESOLVE_OFF`, `PRIMAL + PRESOLVE_OFF`, time-bounded (`1.5 s`) `SCALING_OFF + PRESOLVE_OFF` and `PRIMAL + SCALING_OFF + PRESOLVE_OFF`, and (if still `ABNORMAL`, or `INFEASIBLE` on a post-Stage-1 refinement stage after Stage 1 already proved feasibility) a last-resort `solution_feasibility_tolerance: 1e-4` solve (restoring the default `preprocessor_zero_tolerance: 1e-14` before the next solve so OR-Tools `sync_status_` stays valid while callers read values). Verified port/excess/connection rates are snapshotted after each `OPTIMAL` Stage 1 and subsequent stage solve (`has_verified_snapshot`); if a post-Stage-1 refinement stage (`2a`–`4`) still fails numerically against tight prior locks, `solveComponentLexicographic` relaxes prior `lockStage` rows ($10^{-5}$), then restores `lockStage` reduced-cost zero-locks and adds $10^{-6}$ slack to Stage 1 goal lower bounds with feasibility-tolerance relaxation before retrying, and if it still fails numerically after all fallbacks while a verified prior-stage snapshot exists, `updateComponentGraph` writes back that exact verified snapshot rather than discarding Stage 1's feasible solution or reading an unsynced solver state.

### Stage 1: Max-Min Water-Filling on Active Goals ($G_K$)

If $G_K \neq \emptyset$, let $g'_p = g_p / \sigma_K$ be each goal's scaled rate and $s_{\text{scale}}$ the geometric mean of $\{g'_p \mid p \in G_K\}$. Introduce $S \in [0, s_{\text{scale}}]$ representing $s_{\text{scale}}$ times the common saturation fraction, with row-normalized constraints $\frac{1}{m_p} R'_p - \frac{g'_p / s_{\text{scale}}}{m_p} S \ge 0$ ($m_p = \max(1, g'_p / s_{\text{scale}})$) for all $p \in G_K$, and iteratively maximize $S$ (recovering $S^\star = \mathrm{clamp}(S / s_{\text{scale}}, 0, 1)$):
- If $S^\star \ge 1 - 10^{-12}$ and $(1 - S^\star) g'_p \le 10^{-12}$ for every remaining $p \in G_{\text{active}}$, all remaining goals are locked at $R'_p \ge g'_p$ and the loop terminates.
- If $|G_{\text{active}}| = 1$, the single remaining goal is locked at $R'_p \ge g'_p S^\star - \tau_1(g'_p S^\star)$ and the loop terminates.
- Otherwise, $S$'s lower bound is temporarily raised to $(S^\star - 10^{-9}) \cdot s_{\text{scale}}$ (without tightening its upper bound, since $S^\star$ is already the LP maximum) and a **Hybrid Filter** identifies bottlenecked goals using relative growth threshold $\varepsilon_p = \max(10^{-12}, 10^{-6} \cdot g'_p)$:
  1. **Sum solve:** Maximize $\sum_{p \in G_{\text{active}}} R'_p$. Any goal with $R'_p > g'_p S^\star + \varepsilon_p$ has headroom and stays active.
  2. **Suspect verification:** Each goal that did not grow in the sum solve is maximized individually. If it still cannot exceed $g'_p S^\star + \varepsilon_p$, it is a genuine bottleneck: its lower bound is locked at $g'_p S^\star - \tau_1(g'_p S^\star)$ and its $S$-constraint is decoupled.
- When all goals are locked, all $S$-constraints are decoupled so $S$ is inert in Stages 2–4.

### Stage 2: Overflow Absorption, Upstream Conservation & Splitter Routing

- **Stage 2a — Maximal Wired Consumption (Minimal Unconsumed Excess):**
  $$\min \sum_{p \in \mathcal{P}^{\text{out}}_K,\, W^+(p) \neq \emptyset} E_p$$
  Forces all produced flow on wired output ports (including wired `TARGET` outputs and co-products) into connected downstream wires and sinks up to their capacity before locking upstream machine counts, so shared upstream producers in $\mathcal{T}_K$ automatically supply connected consumers of other `TARGET`s without manual `PUSH` overrides.
- **Stage 2b — Minimal Target-Serving Machine Activity:**
  $$\min \sum_{n \in \mathcal{T}_K} w_n \cdot R_{\text{ref}(n)}$$
  where $\text{ref}(n)$ is the node's reference port (first active input port with $a_p > 0$, or first active output port with $a_p > 0$ for raw sources), and $w_n$ is the machine-count weight per unit reference flow using the pre-evaluated effective craft duration $t'_n = \text{eval.craft\_time\_s}$ for `Recipe` nodes ($w_n = t'_n / a_{\text{ref}(n)}$) and **$w_n = 0$ for virtual terminals** (`ResourceSource`/`ResourceSink`), so virtual terminals never bias real-machine tie-breaking and explicit `ResourceSource` imports are naturally utilized up to their cap before spinning up extra extraction machines. Note that for recipe nodes, $w_n \cdot R_{\text{ref}(n)} = M_n$ is the exact solved machine count of node $n$. Only the total weighted sum (plus exact zero-flow non-basic branches with strictly positive reduced cost) is locked via `lockStage`, preserving freedom for Stage 4 to balance parallel equal-efficiency branches.
- **Stage 2c — Non-Sink Routing Priority & Fair Splitting:**
  - **Stage 2c.1 (Mixed-Splitter Sink-Branch Minimization):** For every mixed splitter port $p$ (having both sink-dedicated outgoing wires $c \in W^+_{\text{sink}}(p)$ to $\mathcal{S}^+_K$ and non-sink outgoing wires $c \in W^+_{\text{ns}}(p)$ to $\mathcal{N}_K \setminus \mathcal{S}^+_K$), minimize total flow into the sink-dedicated branches:
    $$\min \sum_{c \in W^{\text{mix-sink}}_K} F_c$$
  - **Stage 2c.2 (Non-Sink Splitter Fairness):** For every output port $p$ with $\ge 2$ outgoing wires $W^+_{\text{ns}\setminus\mathcal{T}}(p)$ to non-sink nodes outside $\mathcal{T}_K$ ($(\mathcal{N}_K \setminus \mathcal{S}^+_K) \setminus \mathcal{T}_K$), minimize the spread across those branches:
    $$\min \sum_{p:\, |W^+_{\text{ns}\setminus\mathcal{T}}(p)| \ge 2} \left(hi^{\text{ns}}_p - lo^{\text{ns}}_p\right)$$

### Stage 3: Residual & Sink Subgraph Minimization

- **Stage 3a — Minimal Remaining Non-Sink Machine Activity:**
  $$\min \sum_{n \in \mathcal{N}_K \setminus (\mathcal{T}_K \cup \mathcal{S}^+_K)} w_n \cdot R_{\text{ref}(n)}$$
  Drives unconstrained nodes, unused branches, and unconstrained amplifying cycles to zero while respecting all locked upstream pushes and targets.
- **Stage 3b — Minimal Sink-Dedicated Port Flow:**
  $$\min \sum_{p \in \mathcal{P}_K:\, \nu(p) \in \mathcal{S}^+_K} R_p$$
  Ensures sink-dedicated subgraphs run only as much as forced by Stage 1 goals or Stage 2b overflow absorption.

### Stage 4: Terminal Fair Branch Splitting

$$\min \sum_{p:\, |W^+(p)| \ge 2 \text{ or } |W^-(p)| \ge 2} \left(hi_p - lo_p\right)$$
Balances any remaining degrees of freedom across all splitters and mergers (including equal-efficiency upstream suppliers and parallel sink lines).

---

## 6. Post-Processing, Post-Solve Metrics & Diagnostics

After solving each component $K$:
1. **Zero Snapping & Flow Write-Back:**
   - Any solved value with scaled magnitude $|v'| < 10^{-13}$ or unscaled magnitude $|v| < 10^{-9}$ is snapped to `0.0`.
   - Unscaled port rates $R_p = \sigma_K R'_p$, wire rates $F_c = \sigma_K F'_c$, and unconsumed excess rates $E_p = \sigma_K E'_p$ (all in items/s) are written back to `FactoryGraph`.
2. **Craft Rate & Machine Count (§7.2):**
   - For each active node $n \in \mathcal{N}_K$ with reference port $p_{\text{ref}}$ ($a_{\text{ref}} > 0$) and effective craft time $t'_n > 0$:
     $$\text{crafts}_n = \frac{R_{p_{\text{ref}}}}{a_{\text{ref}}}, \qquad M_n = \text{crafts}_n \cdot t'_n = w_n \cdot R_{p_{\text{ref}}}$$
   - Written to `node.crafts` and `node.machine_count`.
3. **Post-Solve Metrics & Graph Totals (§7.3):**
   - For each active node $n \in \mathcal{N}_K$, `NodeEvaluator::evaluateNodeMetrics` evaluates every metric in `pkg.metrics` in declaration order using the solved `solved.machines` ($M_n$) and `solved.crafts` ($\text{crafts}_n$), supporting `"per_machine"`, `"per_craft"`, and `"value"` metric kinds as well as inter-metric references `metric.<earlier_id>`.
   - After all components finish, `NodeEvaluator::aggregateMetricTotals` aggregates the per-node metrics across all solved nodes in the graph according to each metric's `total` rule (`"sum"` with optional `split_sign: true` for `positive`/`negative`/`net`, `"max"`, `"min"`, or `"none"`).
   - Exposed on `FactorySolver` via `getNodeMetrics(node_id)`, `getAllNodeMetrics()`, and `getTotals()`.
4. **Diagnostics & Stage 1 Bottleneck Root-Cause Attribution:**
   - Diagnostic getters on `FactorySolver` expose the per-port resolved `ConstraintMode` (`getResolvedConstraintMode`), per-node resolved machine-constraint `ConstraintMode` (`getResolvedNodeConstraintMode`), per-port goal saturation $R_p / g_p \in [0, 1]$ (`getGoalSaturation`, `isGoalBottlenecked`), and per-node machine-constraint goal saturation $M_n / g_n \in [0, 1]$ (`getNodeGoalSaturation`, `isNodeGoalBottlenecked`).
   - **Bottleneck Root-Cause Attribution:** Whenever a Stage 1 active goal locks at saturation $S^\star < 1 - 10^{-6}$ (either as the final single goal in `maximize S` or during individual suspect maximization `maximize R'_i`), `FactorySolver::recordGoalBottleneckCauses` inspects GLOP's optimal basis reduced costs directly on all upper-bounded port/machine caps (`AT_UPPER_BOUND` / `FIXED_VALUE` with strictly positive reduced cost $\bar{c} > \max(10^{-12}, 10^{-6}\bar{c}_{\max})$) and no-overflow excess variables (`E_p = 0` with strictly positive reduced cost):
     - Attributes binding `LIMIT`/`TARGET`/`PUSH` port ceilings (`BottleneckCauseKind::PortCap`) and node machine-count ceilings (`BottleneckCauseKind::MachineCap`) by matching the variable's active upper bound against stored port and machine ceilings,
     - Attributes binding `E_p = 0` locks (`BottleneckCauseKind::NoOverflow`) when no explicit user cap binds (or when a distinct explicit `PUSH` port blocks excess shedding alongside a cap),
     - Attributes `BottleneckCauseKind::ClosedCycleStarvation` when neither user caps nor no-overflow locks bind (net-consuming closed feedback loops with no external supply).
   - Exposed via `getPortBottleneckCauses(port_id)`, `getNodeBottleneckCauses(node_id)`, `isPortBindingCap(port_id)`, `isNodeMachineBindingCap(node_id)`, `getBindingCapPorts()`, and `getBindingCapNodes()`.

---

## 7. Subgraph Transparency & Inherited Mute Invariants

Subgraphs (`Subgraph` containers and `Node::subgraph_id` in `src/core/graph/Subgraph.h`, designed in `docs/design/subgraphs.md`) are strictly **solver-transparent** organizational containers over the single flat `FactoryGraph`:
- Connections remain direct `Port → Port` edges regardless of `Node::subgraph_id`.
- `FactorySolver` never introduces subgraph-level LP variables, constraints, or scaling multipliers; component partitioning, `AUTO` resolution, stages 1–4, metrics, and bottleneck attribution depend solely on the flat active graph.
- **Inherited Mute (`Subgraph::muted`):** Effective mute state is computed as `FactoryGraph::isNodeEffectivelyMuted(node.id) = node.muted || isSubgraphEffectivelyMuted(node.subgraph_id)` (walking `subgraph_id → parent_id → ... → Root`), consumed by `FactorySolver::isNodeActiveInSolver()` and `FactoryGraph::updateWireStates()`.

The following solver invariants are enforced by automated tests in `tests/test_factory_solver.cpp`:
1. **`INV-SOLVE-1` (Grouping Invariance):** Solving graph $G$ before and after grouping any subset of nodes/subgraphs into an unmuted subgraph (including multi-level nesting, cycles, byproducts, and multi-goal graphs) produces identical `rate`, `excess_rate`, `machine_count`, `crafts`, per-node metrics, and project totals.
2. **`INV-SOLVE-2` (Ungrouping Invariance):** Ungrouping any subgraph $S$ (baking `muted = true` onto every direct child node and direct child subgraph of $S$ whenever `S.muted == true`) produces identical solver output before and after ungrouping.
3. **`INV-SOLVE-3` (Inherited Mute Equivalence):** Solving graph $G$ with subgraph $S$ muted (`S.muted == true`) produces identical results on all outside nodes, wires, and totals to solving a copy of $G$ with all descendant nodes of $S$ (and their wires) deleted.
4. **`INV-SOLVE-4` (Inner Mute Preservation):** Given node $n \in S$ with `n.muted == true` and sibling $m \in S$ with `m.muted == false`, muting $S$ and later unmuting $S$ leaves `n.muted == true` (still inactive) and `m.muted == false` (active again).
