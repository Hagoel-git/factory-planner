#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <string>
#include <vector>

#include "core/data/GameDataLoader.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"
#include "core/graph/GraphDiagnostics.h"
#include "core/graph/ScopedTotals.h"
#include "core/graph/Subgraph.h"

namespace {

gamedata::GamePackage makeTestPackage() {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "subgraph_core_test", "name": "Subgraph Core Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore", "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" },
        { "id": "plate", "name": "Iron Plate" },
        { "id": "copper", "name": "Copper Ore" }
      ],
      "metrics": {
        "power": { "label": "Power", "unit": "MW", "aggregate": "sum", "display": ["totals", "body"] }
      },
      "profiles": {
        "powered": {
          "metrics": { "power": { "value": "node.machines * 5.0" } }
        }
      },
      "machines": [
        { "id": "miner", "name": "Miner", "profile": "powered" },
        { "id": "smelter", "name": "Smelter", "profile": "powered" },
        { "id": "press", "name": "Press", "profile": "powered" }
      ],
      "recipes": [
        { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "mine_copper", "name": "Mine Copper", "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["copper", 10.0]] },
        { "id": "smelt", "name": "Smelt", "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] },
        { "id": "make_plate", "name": "Make Plate", "time": 1.0, "machines": ["press"],
          "in": [["ingot", 10.0]], "out": [["plate", 5.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    const bool ok = gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report);
    EXPECT_TRUE(ok) << (report.errors.empty() ? "" : report.errors.front().formatted);
    return pkg;
}

} // namespace

TEST(SubgraphCoreTest, CrudPreassignedIdsEmptySurvivalAndClear) {
    const auto pkg = makeTestPackage();
    FactoryGraph g(pkg);

    EXPECT_TRUE(g.getSubgraphs().empty());
    EXPECT_EQ(g.getSubgraph(kRootSubgraphId), nullptr);
    EXPECT_EQ(g.getActiveSubgraphId(), kRootSubgraphId);

    // Rejects invalid parent_id
    EXPECT_EQ(g.addSubgraph("InvalidParent", 999), kRootSubgraphId);
    EXPECT_TRUE(g.getSubgraphs().empty());

    // First ID must be >= 1 (0 is reserved for Root)
    const uint64_t sgA = g.addSubgraph("Alpha", kRootSubgraphId, Vec2{120.0f, 45.0f});
    EXPECT_EQ(sgA, 1u);
    ASSERT_NE(g.getSubgraph(sgA), nullptr);
    EXPECT_EQ(g.getSubgraph(sgA)->name, "Alpha");
    EXPECT_EQ(g.getSubgraph(sgA)->parent_id, kRootSubgraphId);
    EXPECT_EQ(g.getSubgraph(sgA)->position, (Vec2{120.0f, 45.0f}));

    // Non-finite position is sanitized
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const uint64_t sgB = g.addSubgraph("Beta", sgA, Vec2{nanVal, 10.0f}, 10u);
    EXPECT_EQ(sgB, 10u);
    ASSERT_NE(g.getSubgraph(sgB), nullptr);
    EXPECT_EQ(g.getSubgraph(sgB)->position, (Vec2{0.0f, 0.0f}));

    // Next allocated ID advances past preassigned ID
    const uint64_t sgC = g.addSubgraph("Gamma", kRootSubgraphId);
    EXPECT_EQ(sgC, 11u);

    // Preassigned ID 0 or existing ID falls back to fresh ID
    const uint64_t sgD = g.addSubgraph("Delta", kRootSubgraphId, Vec2{0, 0}, 0u);
    EXPECT_EQ(sgD, 12u);
    const uint64_t sgE = g.addSubgraph("Epsilon", kRootSubgraphId, Vec2{0, 0}, sgA);
    EXPECT_EQ(sgE, 13u);

    // Empty subgraph persists when its only node is removed (S11)
    const uint64_t n1 = g.addNode("Miner", "mine_ore");
    ASSERT_TRUE(g.setNodeSubgraph(n1, sgB));
    ASSERT_TRUE(g.removeNode(n1));
    EXPECT_NE(g.getSubgraph(sgB), nullptr);
    EXPECT_TRUE(g.getDirectChildNodes(sgB).empty());

    // Active subgraph falls back to parent when removed
    ASSERT_TRUE(g.setActiveSubgraphId(sgB));
    EXPECT_EQ(g.getActiveSubgraphId(), sgB);
    EXPECT_FALSE(g.setActiveSubgraphId(9999u));
    EXPECT_EQ(g.getActiveSubgraphId(), sgB);

    ASSERT_TRUE(g.removeSubgraph(sgB));
    EXPECT_EQ(g.getSubgraph(sgB), nullptr);
    EXPECT_EQ(g.getActiveSubgraphId(), sgA);
    EXPECT_FALSE(g.removeSubgraph(kRootSubgraphId));
    EXPECT_FALSE(g.removeSubgraph(sgB));

    // Restore subgraph restores exact ID and properties
    Subgraph restored;
    restored.id = 42u;
    restored.name = "Restored";
    restored.parent_id = sgA;
    restored.position = Vec2{30.0f, -40.0f};
    restored.accent_color = "teal";
    restored.icon = SubgraphIconSpec{SubgraphIconKind::Resource, "ingot"};
    restored.hide_unwired_pins = true;
    restored.camera = SubgraphCamera{Vec2{-10.0f, 20.0f}, 0.75f, true};
    g.restoreSubgraph(restored);
    const Subgraph* gotRestored = g.getSubgraph(42u);
    ASSERT_NE(gotRestored, nullptr);
    EXPECT_EQ(gotRestored->name, "Restored");
    EXPECT_EQ(gotRestored->accent_color, "teal");
    EXPECT_EQ(gotRestored->icon.kind, SubgraphIconKind::Resource);
    EXPECT_EQ(gotRestored->icon.id, "ingot");
    EXPECT_TRUE(gotRestored->hide_unwired_pins);
    EXPECT_TRUE(gotRestored->camera.initialized);
    EXPECT_FLOAT_EQ(gotRestored->camera.zoom, 0.75f);
    EXPECT_EQ(g.addSubgraph("AfterRestore"), 43u);

    // Clear resets all subgraph state and restarts next ID at 1
    g.clear();
    EXPECT_TRUE(g.getSubgraphs().empty());
    EXPECT_EQ(g.getActiveSubgraphId(), kRootSubgraphId);
    EXPECT_EQ(g.addSubgraph("Fresh"), 1u);
}

TEST(SubgraphCoreTest, HierarchyPathsDescendantsAndCycleRejection) {
    const auto pkg = makeTestPackage();
    FactoryGraph g(pkg);

    const uint64_t sgA = g.addSubgraph("Petrochem", kRootSubgraphId);
    const uint64_t sgB = g.addSubgraph("Polyethylene", sgA);
    const uint64_t sgC = g.addSubgraph("Cracker", sgB);
    const uint64_t sgD = g.addSubgraph("Smelting", kRootSubgraphId);
    const uint64_t sgUnnamed = g.addSubgraph("", sgA);

    const uint64_t nRoot = g.addNode("RootMiner", "mine_ore");
    const uint64_t nA = g.addNode("NodeA", "smelt");
    const uint64_t nB = g.addNode("NodeB", "make_plate");
    const uint64_t nC = g.addNode("NodeC", "mine_ore");
    const uint64_t nD = g.addNode("NodeD", "smelt");

    ASSERT_TRUE(g.setNodeSubgraph(nA, sgA));
    ASSERT_TRUE(g.setNodeSubgraph(nB, sgB));
    ASSERT_TRUE(g.setNodeSubgraph(nC, sgC));
    ASSERT_TRUE(g.setNodeSubgraph(nD, sgD));
    EXPECT_FALSE(g.setNodeSubgraph(nA, 9999u));
    EXPECT_FALSE(g.setNodeSubgraph(9999u, sgA));

    // Path & formatting
    EXPECT_EQ(g.getSubgraphPath(kRootSubgraphId), (std::vector<uint64_t>{0u}));
    EXPECT_EQ(g.getSubgraphPath(sgC), (std::vector<uint64_t>{0u, sgA, sgB, sgC}));
    EXPECT_EQ(g.getSubgraphPath(9999u), (std::vector<uint64_t>{0u}));
    EXPECT_EQ(g.formatSubgraphPath(kRootSubgraphId), "");
    EXPECT_EQ(g.formatSubgraphPath(sgC), "Petrochem / Polyethylene / Cracker");
    EXPECT_EQ(g.formatSubgraphPath(sgC, " > "), "Petrochem > Polyethylene > Cracker");
    EXPECT_EQ(g.formatSubgraphPath(sgUnnamed), "Petrochem / Subgraph #" + std::to_string(sgUnnamed));

    // Descendant checks
    EXPECT_TRUE(g.isSubgraphDescendantOf(sgC, sgC));
    EXPECT_TRUE(g.isSubgraphDescendantOf(sgC, sgB));
    EXPECT_TRUE(g.isSubgraphDescendantOf(sgC, sgA));
    EXPECT_TRUE(g.isSubgraphDescendantOf(sgC, kRootSubgraphId));
    EXPECT_TRUE(g.isSubgraphDescendantOf(kRootSubgraphId, kRootSubgraphId));
    EXPECT_FALSE(g.isSubgraphDescendantOf(sgA, sgC));
    EXPECT_FALSE(g.isSubgraphDescendantOf(sgD, sgA));
    EXPECT_FALSE(g.isSubgraphDescendantOf(kRootSubgraphId, sgA));
    EXPECT_FALSE(g.isSubgraphDescendantOf(9999u, kRootSubgraphId));

    EXPECT_TRUE(g.isNodeInSubgraphSubtree(nRoot, kRootSubgraphId));
    EXPECT_TRUE(g.isNodeInSubgraphSubtree(nC, kRootSubgraphId));
    EXPECT_TRUE(g.isNodeInSubgraphSubtree(nC, sgA));
    EXPECT_TRUE(g.isNodeInSubgraphSubtree(nC, sgB));
    EXPECT_TRUE(g.isNodeInSubgraphSubtree(nC, sgC));
    EXPECT_FALSE(g.isNodeInSubgraphSubtree(nA, sgB));
    EXPECT_FALSE(g.isNodeInSubgraphSubtree(nD, sgA));

    // Collect descendants (deterministic sorted / top-down)
    EXPECT_EQ(g.collectSubgraphDescendantSubgraphs(sgA), (std::vector<uint64_t>{sgB, sgUnnamed, sgC}));
    EXPECT_EQ(g.collectSubgraphDescendantSubgraphs(sgB), (std::vector<uint64_t>{sgC}));
    EXPECT_TRUE(g.collectSubgraphDescendantSubgraphs(sgC).empty());

    EXPECT_EQ(g.collectSubgraphDescendantNodes(sgA), (std::vector<uint64_t>{nA, nB, nC}));
    EXPECT_EQ(g.collectSubgraphDescendantNodes(sgB), (std::vector<uint64_t>{nB, nC}));
    EXPECT_EQ(g.collectSubgraphDescendantNodes(kRootSubgraphId),
              (std::vector<uint64_t>{nRoot, nA, nB, nC, nD}));

    EXPECT_EQ(g.getDirectChildNodes(kRootSubgraphId), (std::vector<uint64_t>{nRoot}));
    EXPECT_EQ(g.getDirectChildNodes(sgA), (std::vector<uint64_t>{nA}));
    EXPECT_EQ(g.getDirectChildSubgraphs(kRootSubgraphId), (std::vector<uint64_t>{sgA, sgD}));
    EXPECT_EQ(g.getDirectChildSubgraphs(sgA), (std::vector<uint64_t>{sgB, sgUnnamed}));

    // Cycle rejection in setSubgraphParent
    EXPECT_FALSE(g.setSubgraphParent(sgA, sgA));   // self-loop
    EXPECT_FALSE(g.setSubgraphParent(sgA, sgB));   // direct cycle
    EXPECT_FALSE(g.setSubgraphParent(sgA, sgC));   // deep cycle
    EXPECT_FALSE(g.setSubgraphParent(sgA, 9999u)); // missing parent
    EXPECT_EQ(g.getSubgraph(sgA)->parent_id, kRootSubgraphId);

    // Valid reparenting succeeds
    EXPECT_TRUE(g.setSubgraphParent(sgC, sgD));
    EXPECT_EQ(g.getSubgraph(sgC)->parent_id, sgD);
    EXPECT_EQ(g.formatSubgraphPath(sgC), "Smelting / Cracker");
    EXPECT_EQ(g.collectSubgraphDescendantNodes(sgA), (std::vector<uint64_t>{nA, nB}));
    EXPECT_EQ(g.collectSubgraphDescendantNodes(sgD), (std::vector<uint64_t>{nC, nD}));
}

TEST(SubgraphCoreTest, GenerationCountersAndPropertySanitization) {
    const auto pkg = makeTestPackage();
    FactoryGraph g(pkg);

    const uint64_t sg = g.addSubgraph("GenTest");
    uint64_t topo = g.getTopologyGen();
    uint64_t geom = g.getGeometryGen();

    // Geometry-only mutations bump geometryGen without bumping topologyGen
    ASSERT_TRUE(g.setSubgraphPosition(sg, Vec2{50.0f, 75.0f}));
    EXPECT_EQ(g.getTopologyGen(), topo);
    EXPECT_GT(g.getGeometryGen(), geom);
    geom = g.getGeometryGen();

    ASSERT_TRUE(g.setSubgraphAccentColor(sg, "amber"));
    EXPECT_EQ(g.getTopologyGen(), topo);
    EXPECT_GT(g.getGeometryGen(), geom);
    geom = g.getGeometryGen();

    ASSERT_TRUE(g.setSubgraphIcon(sg, SubgraphIconSpec{SubgraphIconKind::Auto, "should_clear"}));
    EXPECT_TRUE(g.getSubgraph(sg)->icon.id.empty());
    ASSERT_TRUE(g.setSubgraphIcon(sg, SubgraphIconSpec{SubgraphIconKind::Machine, "smelter"}));
    EXPECT_EQ(g.getTopologyGen(), topo);
    EXPECT_GT(g.getGeometryGen(), geom);
    geom = g.getGeometryGen();

    ASSERT_TRUE(g.setSubgraphPortalPosition(sg, 7u, Vec2{-100.0f, 20.0f}));
    EXPECT_EQ(g.getTopologyGen(), topo);
    EXPECT_GT(g.getGeometryGen(), geom);
    geom = g.getGeometryGen();

    ASSERT_TRUE(g.eraseSubgraphPortalPosition(sg, 7u));
    EXPECT_EQ(g.getTopologyGen(), topo);
    EXPECT_GT(g.getGeometryGen(), geom);
    geom = g.getGeometryGen();

    // Camera mutation does NOT bump topologyGen or geometryGen and sanitizes invalid values
    const float infVal = std::numeric_limits<float>::infinity();
    ASSERT_TRUE(g.setSubgraphCamera(sg, SubgraphCamera{Vec2{infVal, 1.0f}, -2.0f, true}));
    EXPECT_EQ(g.getTopologyGen(), topo);
    EXPECT_EQ(g.getGeometryGen(), geom);
    EXPECT_EQ(g.getSubgraph(sg)->camera.scroll, (Vec2{0.0f, 0.0f}));
    EXPECT_FLOAT_EQ(g.getSubgraph(sg)->camera.zoom, 1.0f);
    EXPECT_TRUE(g.getSubgraph(sg)->camera.initialized);

    // Topology mutations bump topologyGen
    ASSERT_TRUE(g.setSubgraphName(sg, "Renamed"));
    EXPECT_GT(g.getTopologyGen(), topo);
    topo = g.getTopologyGen();

    ASSERT_TRUE(g.setSubgraphHideUnwiredPins(sg, true));
    EXPECT_GT(g.getTopologyGen(), topo);
    topo = g.getTopologyGen();

    ASSERT_TRUE(g.setSubgraphMuted(sg, true));
    EXPECT_GT(g.getTopologyGen(), topo);
}

TEST(SubgraphCoreTest, InheritedMuteQueriesWireStatesTotalsAndDiagnostics) {
    const auto pkg = makeTestPackage();
    FactoryGraph g(pkg);

    const uint64_t sgOuter = g.addSubgraph("Outer");
    const uint64_t sgInner = g.addSubgraph("Inner", sgOuter);

    const uint64_t nMine = g.addNode("Mine", "mine_ore");
    const uint64_t nSmelt = g.addNode("Smelt", "smelt");
    const uint64_t nPress = g.addNode("Press", "make_plate");
    const uint64_t nCopper = g.addNode("Copper", "mine_copper");

    ASSERT_TRUE(g.setNodeSubgraph(nSmelt, sgInner));
    ASSERT_TRUE(g.setNodeSubgraph(nPress, sgInner));

    const uint64_t c1 = g.addConnection(g.getPortBySlot(nMine, "out:0")->id, g.getPortBySlot(nSmelt, "in:0")->id);
    const uint64_t c2 = g.addConnection(g.getPortBySlot(nSmelt, "out:0")->id, g.getPortBySlot(nPress, "in:0")->id);
    ASSERT_NE(c1, static_cast<uint64_t>(-1));
    ASSERT_NE(c2, static_cast<uint64_t>(-1));

    // Give nPress an invalid machine constraint formula & nCopper a target so problems/totals are non-empty
    ASSERT_TRUE(g.setNodeMachineConstraintExpr(nPress, "1 + *"));
    ASSERT_TRUE(g.setPortConstraint(g.getPortBySlot(nCopper, "out:0")->id, 20.0, ConstraintMode::TARGET));
    ASSERT_TRUE(g.setPortConstraint(g.getPortBySlot(nPress, "out:0")->id, 10.0, ConstraintMode::TARGET));

    FactorySolver solver;
    ASSERT_EQ(solver.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);

    // Before muting: nPress formula error is reported in Problems and explorer shows not muted
    EXPECT_FALSE(g.isSubgraphEffectivelyMuted(sgOuter));
    EXPECT_FALSE(g.isSubgraphEffectivelyMuted(sgInner));
    EXPECT_FALSE(g.isNodeEffectivelyMuted(nPress));
    EXPECT_FALSE(g.getEffectiveMutingAncestor(sgInner).has_value());
    EXPECT_EQ(g.getConnection(c1)->state, WireState::OK);
    EXPECT_EQ(g.getConnection(c2)->state, WireState::OK);

    {
        const auto problems = collectProblems(g, solver);
        bool foundPressProblem = false;
        for (const auto& p : problems) {
            if (p.node_id == nPress) foundPressProblem = true;
        }
        EXPECT_TRUE(foundPressProblem);

        const auto totals = computeScopedTotals(g, solver, TotalsScope::Project);
        EXPECT_EQ(totals.scoped_node_count, 4u);
    }

    // Mute Outer subgraph -> Inner and its nodes inherit mute while keeping node.muted == false
    ASSERT_TRUE(g.setSubgraphMuted(sgOuter, true));
    EXPECT_TRUE(g.isSubgraphEffectivelyMuted(sgOuter));
    EXPECT_TRUE(g.isSubgraphEffectivelyMuted(sgInner));
    EXPECT_TRUE(g.isNodeEffectivelyMuted(nSmelt));
    EXPECT_TRUE(g.isNodeEffectivelyMuted(nPress));
    EXPECT_FALSE(g.getNode(nPress)->muted);
    EXPECT_EQ(g.getEffectiveMutingAncestor(sgInner), std::optional<uint64_t>(sgOuter));

    // Wires touching effectively-muted nodes immediately flip to INACTIVE
    EXPECT_EQ(g.getConnection(c1)->state, WireState::INACTIVE);
    EXPECT_EQ(g.getConnection(c2)->state, WireState::INACTIVE);

    // If Inner is ALSO muted, nearest muting ancestor of Inner is Inner itself
    ASSERT_TRUE(g.setSubgraphMuted(sgInner, true));
    EXPECT_EQ(g.getEffectiveMutingAncestor(sgInner), std::optional<uint64_t>(sgInner));
    ASSERT_TRUE(g.setSubgraphMuted(sgInner, false));
    EXPECT_EQ(g.getEffectiveMutingAncestor(sgInner), std::optional<uint64_t>(sgOuter));

    ASSERT_EQ(solver.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);

    // Problems excludes nodes inside muted subgraph
    {
        const auto problems = collectProblems(g, solver);
        for (const auto& p : problems) {
            EXPECT_NE(p.node_id, nSmelt);
            EXPECT_NE(p.node_id, nPress);
        }
    }

    // Explorer marks nodes inside muted subgraph as muted
    {
        const auto entries = filterExplorerNodes(g, solver, "");
        bool checkedPress = false;
        bool checkedMine = false;
        for (const auto& e : entries) {
            if (e.node_id == nPress) {
                checkedPress = true;
                EXPECT_TRUE(e.muted);
                EXPECT_EQ(e.health, ExplorerNodeHealth::Muted);
            } else if (e.node_id == nMine) {
                checkedMine = true;
                EXPECT_FALSE(e.muted);
            }
        }
        EXPECT_TRUE(checkedPress);
        EXPECT_TRUE(checkedMine);
    }

    // ScopedTotals excludes effectively-muted nodes across Project, Selection, Subgraph, and tooltip
    {
        const auto projTotals = computeScopedTotals(g, solver, TotalsScope::Project);
        EXPECT_EQ(projTotals.scoped_node_count, 2u); // nMine and nCopper only

        const std::vector<uint64_t> sel{nSmelt, nPress, nCopper};
        const auto selTotals = computeScopedTotals(g, solver, TotalsScope::Selection, sel);
        EXPECT_EQ(selTotals.scoped_node_count, 1u); // nCopper only

        const std::vector<uint64_t> sgNodes = g.collectSubgraphDescendantNodes(sgInner);
        const auto sgTotals = computeScopedTotals(g, solver, TotalsScope::Subgraph, {}, sgNodes);
        EXPECT_EQ(sgTotals.scoped_node_count, 0u);

        // Tooltip excludes muted nodes even if manually passed in row.node_ids
        const auto sections = resolveTotalsSections(pkg);
        gamedata::PanelSectionDef groupDef;
        for (const auto& s : sections) {
            if (s.kind == gamedata::PanelBlockKind::GroupBreakdown) {
                groupDef = s;
                break;
            }
        }
        GroupBreakdownRow syntheticRow;
        syntheticRow.bucket_key = "test";
        syntheticRow.node_ids = {nCopper, nSmelt, nPress};
        const auto tip = computeGroupBreakdownTooltip(g, solver, groupDef, syntheticRow);
        EXPECT_EQ(tip.total_node_count, 1u);
    }

    // Moving node out of muted subgraph restores wire state
    ASSERT_TRUE(g.setNodeSubgraph(nSmelt, kRootSubgraphId));
    EXPECT_FALSE(g.isNodeEffectivelyMuted(nSmelt));
    EXPECT_EQ(g.getConnection(c1)->state, WireState::OK);
    EXPECT_EQ(g.getConnection(c2)->state, WireState::INACTIVE); // nPress still in muted Outer/Inner
}

TEST(SubgraphCoreTest, CrossingWaypointsAndPruneOrphanedRoutingData) {
    const auto pkg = makeTestPackage();
    FactoryGraph g(pkg);

    // Hierarchy: Root -> A -> B, Root -> C
    const uint64_t sgA = g.addSubgraph("A", kRootSubgraphId);
    const uint64_t sgB = g.addSubgraph("B", sgA);
    const uint64_t sgC = g.addSubgraph("C", kRootSubgraphId);

    const uint64_t nMineRoot = g.addNode("RootMine", "mine_ore");
    const uint64_t nSmeltB1 = g.addNode("SmeltB1", "smelt");
    const uint64_t nPressB2 = g.addNode("PressB2", "make_plate");
    const uint64_t nPressC = g.addNode("PressC", "make_plate");

    ASSERT_TRUE(g.setNodeSubgraph(nSmeltB1, sgB));
    ASSERT_TRUE(g.setNodeSubgraph(nPressB2, sgB));
    ASSERT_TRUE(g.setNodeSubgraph(nPressC, sgC));

    const uint64_t pMineOut = g.getPortBySlot(nMineRoot, "out:0")->id;
    const uint64_t pSmeltIn = g.getPortBySlot(nSmeltB1, "in:0")->id;
    const uint64_t pSmeltOut = g.getPortBySlot(nSmeltB1, "out:0")->id;
    const uint64_t pPressBIn = g.getPortBySlot(nPressB2, "in:0")->id;
    const uint64_t pPressCIn = g.getPortBySlot(nPressC, "in:0")->id;

    // Crossings: Root -> B (ore), B -> C (ingot), and direct same-subgraph inside B (ingot)
    const uint64_t cRootToB = g.addConnection(pMineOut, pSmeltIn);
    const uint64_t cBToC = g.addConnection(pSmeltOut, pPressCIn);
    const uint64_t cSameB = g.addConnection(pSmeltOut, pPressBIn);
    ASSERT_NE(cRootToB, static_cast<uint64_t>(-1));
    ASSERT_NE(cBToC, static_cast<uint64_t>(-1));
    ASSERT_NE(cSameB, static_cast<uint64_t>(-1));

    // Valid portal positions:
    // - pMineOut enters A and B
    // - pPressCIn leaves B and A
    // - pSmeltOut enters C
    ASSERT_TRUE(g.setSubgraphPortalPosition(sgA, pMineOut, Vec2{-200.0f, 10.0f}));
    ASSERT_TRUE(g.setSubgraphPortalPosition(sgB, pMineOut, Vec2{-180.0f, 20.0f}));
    ASSERT_TRUE(g.setSubgraphPortalPosition(sgA, pPressCIn, Vec2{200.0f, 30.0f}));
    ASSERT_TRUE(g.setSubgraphPortalPosition(sgB, pPressCIn, Vec2{180.0f, 40.0f}));
    ASSERT_TRUE(g.setSubgraphPortalPosition(sgC, pSmeltOut, Vec2{-220.0f, 50.0f}));
    // Stale/invalid portal positions:
    ASSERT_TRUE(g.setSubgraphPortalPosition(sgB, pPressBIn, Vec2{10.0f, 10.0f})); // same-subgraph, not external
    ASSERT_TRUE(g.setSubgraphPortalPosition(sgC, 99999u, Vec2{10.0f, 10.0f}));    // nonexistent port

    // Valid crossing waypoint keys across all 4 canvases:
    // 1. Root LCA for B -> C: proxy(A, ingot, out) -> proxy(C, ingot, in)
    const CrossingWaypointKey kRootAC{
        kRootSubgraphId,
        VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, sgA, "ingot", true},
        VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, sgC, "ingot", false}
    };
    // 2. Canvas A for B -> C: proxy(B, ingot, out) -> portal(pPressCIn, in)
    const CrossingWaypointKey kA_BC{
        sgA,
        VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, sgB, "ingot", true},
        VisualEndpointKey{VisualEndpointKind::BoundaryPortal, pPressCIn, "", false}
    };
    // 3. Canvas B for Root -> B: portal(pMineOut, out) -> port(pSmeltIn, in)
    const CrossingWaypointKey kB_RootB{
        sgB,
        VisualEndpointKey{VisualEndpointKind::BoundaryPortal, pMineOut, "", true},
        VisualEndpointKey{VisualEndpointKind::RealPort, pSmeltIn, "", false}
    };
    // 4. Stale crossing waypoint: same-subgraph inside B
    const CrossingWaypointKey kStaleSame{
        sgB,
        VisualEndpointKey{VisualEndpointKind::RealPort, pSmeltOut, "", true},
        VisualEndpointKey{VisualEndpointKind::RealPort, pPressBIn, "", false}
    };
    // 5. Stale crossing waypoint: wrong resource key on Root
    const CrossingWaypointKey kStaleWrongRes{
        kRootSubgraphId,
        VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, sgA, "copper", true},
        VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, sgC, "copper", false}
    };

    // Also test non-finite sanitization + label index remapping in setCrossingWaypoints
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    g.setCrossingWaypoints(kRootAC, CrossingWaypointData{{Vec2{nanVal, 0.0f}, Vec2{10.0f, 20.0f}, Vec2{30.0f, 40.0f}}, 2u});
    ASSERT_NE(g.getCrossingWaypoints(kRootAC), nullptr);
    EXPECT_EQ(g.getCrossingWaypoints(kRootAC)->waypoints.size(), 2u);
    EXPECT_EQ(g.getCrossingWaypoints(kRootAC)->label_waypoint_index, std::optional<size_t>(1u));

    g.setCrossingWaypoints(kA_BC, CrossingWaypointData{{Vec2{50.0f, 60.0f}}, 0u});
    g.setCrossingWaypoints(kB_RootB, CrossingWaypointData{{Vec2{-50.0f, 15.0f}}, std::nullopt});
    g.setCrossingWaypoints(kStaleSame, CrossingWaypointData{{Vec2{1.0f, 2.0f}}, std::nullopt});
    g.setCrossingWaypoints(kStaleWrongRes, CrossingWaypointData{{Vec2{3.0f, 4.0f}}, std::nullopt});

    // Mute A so wires are INACTIVE — muting MUST NOT cause pruning of valid portals/crossing waypoints!
    ASSERT_TRUE(g.setSubgraphMuted(sgA, true));
    EXPECT_EQ(g.getConnection(cBToC)->state, WireState::INACTIVE);

    g.pruneOrphanedRoutingData();

    // Valid portals kept; stale portals pruned
    EXPECT_EQ(g.getSubgraph(sgA)->portal_positions.size(), 2u);
    EXPECT_TRUE(g.getSubgraph(sgA)->portal_positions.contains(pMineOut));
    EXPECT_TRUE(g.getSubgraph(sgA)->portal_positions.contains(pPressCIn));
    EXPECT_EQ(g.getSubgraph(sgB)->portal_positions.size(), 2u);
    EXPECT_TRUE(g.getSubgraph(sgB)->portal_positions.contains(pMineOut));
    EXPECT_TRUE(g.getSubgraph(sgB)->portal_positions.contains(pPressCIn));
    EXPECT_FALSE(g.getSubgraph(sgB)->portal_positions.contains(pPressBIn));
    EXPECT_EQ(g.getSubgraph(sgC)->portal_positions.size(), 1u);
    EXPECT_TRUE(g.getSubgraph(sgC)->portal_positions.contains(pSmeltOut));
    EXPECT_FALSE(g.getSubgraph(sgC)->portal_positions.contains(99999u));

    // Valid crossing waypoints kept; stale entries pruned
    EXPECT_NE(g.getCrossingWaypoints(kRootAC), nullptr);
    EXPECT_NE(g.getCrossingWaypoints(kA_BC), nullptr);
    EXPECT_NE(g.getCrossingWaypoints(kB_RootB), nullptr);
    EXPECT_EQ(g.getCrossingWaypoints(kStaleSame), nullptr);
    EXPECT_EQ(g.getCrossingWaypoints(kStaleWrongRes), nullptr);

    // Removing the connection cBToC and re-pruning removes B -> C portals and crossing waypoints
    ASSERT_TRUE(g.removeConnection(cBToC));
    g.pruneOrphanedRoutingData();
    EXPECT_FALSE(g.getSubgraph(sgA)->portal_positions.contains(pPressCIn));
    EXPECT_FALSE(g.getSubgraph(sgB)->portal_positions.contains(pPressCIn));
    EXPECT_TRUE(g.getSubgraph(sgC)->portal_positions.empty());
    EXPECT_EQ(g.getCrossingWaypoints(kRootAC), nullptr);
    EXPECT_EQ(g.getCrossingWaypoints(kA_BC), nullptr);
    EXPECT_NE(g.getCrossingWaypoints(kB_RootB), nullptr);

    // Setting empty waypoints erases the entry
    g.setCrossingWaypoints(kB_RootB, CrossingWaypointData{{}, std::nullopt});
    EXPECT_EQ(g.getCrossingWaypoints(kB_RootB), nullptr);
    EXPECT_FALSE(g.clearCrossingWaypoints(kB_RootB));
}
