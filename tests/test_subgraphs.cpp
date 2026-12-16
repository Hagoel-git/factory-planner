#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <string>
#include <vector>

#include "common/IdUtils.h"
#include "core/data/GameDataLoader.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"
#include "core/graph/GraphDiagnostics.h"
#include "core/graph/NodeLayout.h"
#include "core/graph/ScopedTotals.h"
#include "core/graph/Subgraph.h"
#include "core/graph/SubgraphView.h"
#include "services/BulkEdit.h"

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

// ============================================================================
// Task S.2 Tests: IdUtils Handle Spaces, SubgraphView Projection, Layout & History
// ============================================================================

namespace {

gamedata::GamePackage makeRichSubgraphTestPackage() {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "subgraph_view_test", "name": "Subgraph View Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore", "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" },
        { "id": "plate", "name": "Iron Plate" },
        { "id": "copper", "name": "Copper Ore" },
        { "id": "slag", "name": "Slag" }
      ],
      "metrics": {
        "power": { "label": "Power", "unit": "MW", "aggregate": "sum", "display": ["totals", "body"] },
        "heat": { "label": "Heat", "unit": "HU", "aggregate": "sum", "display": ["totals"] },
        "body_only": { "label": "BodyOnly", "unit": "u", "aggregate": "sum", "display": ["body"] }
      },
      "parameters": {
        "clock": { "type": "number", "label": "Clock", "min": 1.0, "max": 250.0, "default": 100.0 }
      },
      "profiles": {
        "powered": {
          "params": ["clock"],
          "metrics": {
            "power": { "value": "node.machines * 5.0" },
            "heat": { "value": "node.machines * 2.0" },
            "body_only": { "value": "node.machines * 1.0" }
          }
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
        { "id": "smelt_with_slag", "name": "Smelt With Slag", "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0], ["slag", 2.0]] },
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

const SubgraphCardView* findCard(const SubgraphCanvasView& view, uint64_t sgId) {
    for (const auto& c : view.subgraph_cards) {
        if (c.subgraph_id == sgId) return &c;
    }
    return nullptr;
}

const ProxyPinView* findPin(const std::vector<ProxyPinView>& pins, std::string_view res) {
    for (const auto& p : pins) {
        if (p.resource_key == res) return &p;
    }
    return nullptr;
}

const BoundaryPortalView* findPortal(const SubgraphCanvasView& view, uint64_t peerPortId) {
    for (const auto& p : view.portals) {
        if (p.peer_port_id == peerPortId) return &p;
    }
    return nullptr;
}

} // namespace

TEST(SubgraphViewTest, IdUtilsDisjointRangesAndHandleTable) {
    namespace ed = ax::NodeEditor;

    // Invalid handles classify as Unknown
    EXPECT_EQ(IdUtils::classifyNodeId(ed::NodeId::Invalid), IdUtils::NodeIdKind::Unknown);
    EXPECT_EQ(IdUtils::classifyPinId(ed::PinId::Invalid), IdUtils::PinIdKind::Unknown);
    EXPECT_EQ(IdUtils::classifyLinkId(ed::LinkId::Invalid), IdUtils::LinkIdKind::Unknown);

    // Round-trip & classification across boundary values
    const uint64_t sampleIds[] = {0u, 1u, 42u, 123456u, 0x0FFFFFFFu};
    for (uint64_t id : sampleIds) {
        const auto nReal = IdUtils::toNodeId(id);
        const auto nSg = IdUtils::toSubgraphNodeId(id);
        const auto nPortal = IdUtils::toPortalNodeId(id);
        EXPECT_EQ(IdUtils::classifyNodeId(nReal), IdUtils::NodeIdKind::RealNode);
        EXPECT_EQ(IdUtils::classifyNodeId(nSg), IdUtils::NodeIdKind::SubgraphCard);
        EXPECT_EQ(IdUtils::classifyNodeId(nPortal), IdUtils::NodeIdKind::BoundaryPortal);
        EXPECT_EQ(IdUtils::fromNodeId(nReal), id);
        EXPECT_EQ(IdUtils::fromSubgraphNodeId(nSg), id);
        EXPECT_EQ(IdUtils::fromPortalNodeId(nPortal), id);
        EXPECT_NE(nReal, nSg);
        EXPECT_NE(nReal, nPortal);
        EXPECT_NE(nSg, nPortal);

        const auto pReal = IdUtils::toPinId(id);
        const auto pProxy = IdUtils::toProxyPinId(id);
        const auto pPortal = IdUtils::toPortalPinId(id);
        EXPECT_EQ(IdUtils::classifyPinId(pReal), IdUtils::PinIdKind::RealPin);
        EXPECT_EQ(IdUtils::classifyPinId(pProxy), IdUtils::PinIdKind::ProxyPin);
        EXPECT_EQ(IdUtils::classifyPinId(pPortal), IdUtils::PinIdKind::PortalPin);
        EXPECT_EQ(IdUtils::fromPinId(pReal), id);
        EXPECT_EQ(IdUtils::fromProxyPinId(pProxy), id);
        EXPECT_EQ(IdUtils::fromPortalPinId(pPortal), id);
        EXPECT_NE(pReal, pProxy);
        EXPECT_NE(pReal, pPortal);
        EXPECT_NE(pProxy, pPortal);

        const auto lReal = IdUtils::toLinkId(id);
        const auto lVis = IdUtils::toVisualLinkId(id);
        EXPECT_EQ(IdUtils::classifyLinkId(lReal), IdUtils::LinkIdKind::RealLink);
        EXPECT_EQ(IdUtils::classifyLinkId(lVis), IdUtils::LinkIdKind::VisualLink);
        EXPECT_EQ(IdUtils::fromLinkId(lReal), id);
        EXPECT_EQ(IdUtils::fromVisualLinkId(lVis), id);
        EXPECT_NE(lReal, lVis);
    }

    // Cross-kind classification returns Unknown (e.g. a Pin handle passed to classifyNodeId)
    EXPECT_EQ(IdUtils::classifyNodeId(ed::NodeId(IdUtils::toPinId(1u).AsPointer())),
              IdUtils::NodeIdKind::Unknown);
    EXPECT_EQ(IdUtils::classifyLinkId(ed::LinkId(IdUtils::toSubgraphNodeId(1u).AsPointer())),
              IdUtils::LinkIdKind::Unknown);

    // SubgraphHandleTable stable interning
    SubgraphHandleTable table;
    const ProxyPinHandleKey pk1{1u, false, "ore"};
    const ProxyPinHandleKey pk2{1u, true, "ingot"};
    const uint64_t h1 = table.internProxyPin(pk1);
    const uint64_t h2 = table.internProxyPin(pk2);
    EXPECT_NE(h1, h2);
    EXPECT_EQ(table.internProxyPin(pk1), h1);
    ASSERT_NE(table.findProxyPin(h1), nullptr);
    EXPECT_EQ(*table.findProxyPin(h1), pk1);
    EXPECT_EQ(table.findProxyPin(9999u), nullptr);

    const CrossingWaypointKey lk1{
        kRootSubgraphId,
        VisualEndpointKey{VisualEndpointKind::RealPort, 10u, "", true},
        VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, 1u, "ore", false}
    };
    const uint64_t lh1 = table.internVisualLink(lk1);
    EXPECT_EQ(table.internVisualLink(lk1), lh1);
    ASSERT_NE(table.findVisualLink(lh1), nullptr);
    EXPECT_EQ(*table.findVisualLink(lh1), lk1);
    table.clear();
    EXPECT_EQ(table.findProxyPin(h1), nullptr);
    EXPECT_EQ(table.findVisualLink(lh1), nullptr);
}

TEST(SubgraphViewTest, ProxyPinsHideUnwiredMutedStabilityAndVirtualTerminals) {
    const auto pkg = makeRichSubgraphTestPackage();
    FactoryGraph g(pkg);
    FactorySolver solver;

    // Root Miner -> Subgraph S containing: Smelter1 (wired from Miner), Smelter2 (unwired ore input),
    // Press (wired internally from Smelter1, unwired plate output), and an unwired virtual ResourceSource.
    const uint64_t nMiner = g.addNode("Miner", "mine_ore");
    const uint64_t nSmelt1 = g.addNode("Smelt1", "smelt");
    const uint64_t nSmelt2 = g.addNode("Smelt2", "smelt");
    const uint64_t nPress = g.addNode("Press", "make_plate");
    const uint64_t nVSource = g.addVirtualNode(NodeKind::ResourceSource, "copper", "Local Copper");

    const uint64_t sg = g.addSubgraph("Iron Line", kRootSubgraphId, Vec2{300.0f, 0.0f});
    ASSERT_TRUE(g.setNodeSubgraph(nSmelt1, sg));
    ASSERT_TRUE(g.setNodeSubgraph(nSmelt2, sg));
    ASSERT_TRUE(g.setNodeSubgraph(nPress, sg));
    ASSERT_TRUE(g.setNodeSubgraph(nVSource, sg));

    const uint64_t pMinerOut = g.getNode(nMiner)->output_ports[0];
    const uint64_t pSmelt1In = g.getNode(nSmelt1)->input_ports[0];
    const uint64_t pSmelt1Out = g.getNode(nSmelt1)->output_ports[0];
    const uint64_t pSmelt2In = g.getNode(nSmelt2)->input_ports[0];
    const uint64_t pSmelt2Out = g.getNode(nSmelt2)->output_ports[0];
    const uint64_t pPressIn = g.getNode(nPress)->input_ports[0];
    const uint64_t pPressOut = g.getNode(nPress)->output_ports[0];

    ASSERT_NE(g.addConnection(pMinerOut, pSmelt1In), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(pSmelt1Out, pPressIn), static_cast<uint64_t>(-1));
    ASSERT_TRUE(g.setPortConstraint(pPressOut, 5.0, ConstraintMode::TARGET));
    ASSERT_TRUE(g.setPortConstraint(pSmelt2Out, 10.0, ConstraintMode::TARGET));
    ASSERT_EQ(solver.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);

    const SubgraphCanvasView rootView = buildSubgraphCanvasView(g, &solver, kRootSubgraphId);
    EXPECT_TRUE(rootView.portals.empty());
    ASSERT_EQ(rootView.subgraph_cards.size(), 1u);
    const SubgraphCardView* card = findCard(rootView, sg);
    ASSERT_NE(card, nullptr);
    EXPECT_EQ(card->total_recipe_nodes, 3u);
    EXPECT_EQ(card->total_virtual_terminals, 1u);
    EXPECT_NEAR(card->total_machines, 3.0, 1e-6); // Smelt1 (1) + Smelt2 (1) + Press (1)

    // Virtual terminal's unwired copper output must NOT sprout an unwired proxy pin
    EXPECT_EQ(findPin(card->output_pins, "copper"), nullptr);

    // Ore input pin is MIXED: wired crossing (Smelt1: 10/s) + unwired inner port (Smelt2: 10/s)
    const ProxyPinView* oreIn = findPin(card->input_pins, "ore");
    ASSERT_NE(oreIn, nullptr);
    EXPECT_TRUE(oreIn->has_crossing_wires);
    EXPECT_TRUE(oreIn->has_ok_crossing_wire);
    EXPECT_TRUE(oreIn->has_unwired_ports);
    EXPECT_NEAR(oreIn->wired_rate, 10.0, 1e-6);
    EXPECT_NEAR(oreIn->unwired_rate, 10.0, 1e-6);
    EXPECT_EQ(oreIn->underlying_port_ids.size(), 2u);
    EXPECT_EQ(oreIn->unwired_port_ids.size(), 1u);
    EXPECT_EQ(oreIn->unwired_port_ids[0], pSmelt2In);

    const PinVisualState oreVis = resolveProxyPinVisualState(*oreIn);
    EXPECT_EQ(oreVis.socket_shape, PinSocketShape::FilledCircle);
    EXPECT_TRUE(oreVis.show_outside_label);

    // Output pins: Iron Ingot (unwired from Smelt2, 10/s) and Iron Plate (unwired from Press, 5/s)
    ASSERT_EQ(card->output_pins.size(), 2u);
    const ProxyPinView* ingotOut = findPin(card->output_pins, "ingot");
    const ProxyPinView* plateOut = findPin(card->output_pins, "plate");
    ASSERT_NE(ingotOut, nullptr);
    ASSERT_NE(plateOut, nullptr);
    EXPECT_FALSE(ingotOut->has_crossing_wires);
    EXPECT_TRUE(ingotOut->has_unwired_ports);
    EXPECT_NEAR(ingotOut->unwired_rate, 10.0, 1e-6);
    EXPECT_TRUE(plateOut->has_constraint);
    EXPECT_EQ(plateOut->single_user_mode, ConstraintMode::TARGET);
    EXPECT_EQ(resolveProxyPinVisualState(*plateOut).socket_shape, PinSocketShape::HollowCircle);
    EXPECT_EQ(resolveProxyPinVisualState(*plateOut).constraint_glyph, ConstraintGlyphKind::Target);

    // Hide unwired pins: hides ingot/plate unwired outputs, keeps crossing ore input (now wired-only!)
    ASSERT_TRUE(g.setSubgraphHideUnwiredPins(sg, true));
    const SubgraphCanvasView hiddenView = buildSubgraphCanvasView(g, &solver, kRootSubgraphId);
    const SubgraphCardView* hiddenCard = findCard(hiddenView, sg);
    ASSERT_NE(hiddenCard, nullptr);
    EXPECT_TRUE(hiddenCard->output_pins.empty());
    ASSERT_EQ(hiddenCard->input_pins.size(), 1u);
    EXPECT_EQ(hiddenCard->input_pins[0].resource_key, "ore");
    EXPECT_TRUE(hiddenCard->input_pins[0].has_crossing_wires);
    EXPECT_FALSE(hiddenCard->input_pins[0].has_unwired_ports);
    EXPECT_EQ(hiddenCard->input_pins[0].underlying_port_ids, std::vector<uint64_t>{pSmelt1In});

    // Muted-card pin stability rule (§3.3): muting S must NOT sprout unwired pins for internally-wired Smelt1->Press
    ASSERT_TRUE(g.setSubgraphHideUnwiredPins(sg, false));
    ASSERT_TRUE(g.setSubgraphMuted(sg, true));
    ASSERT_EQ(solver.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    const SubgraphCanvasView mutedView = buildSubgraphCanvasView(g, &solver, kRootSubgraphId);
    const SubgraphCardView* mutedCard = findCard(mutedView, sg);
    ASSERT_NE(mutedCard, nullptr);
    EXPECT_TRUE(mutedCard->is_effectively_muted);
    EXPECT_EQ(mutedCard->health, SubgraphHealth::Muted);
    EXPECT_EQ(mutedCard->input_pins.size(), card->input_pins.size());
    EXPECT_EQ(mutedCard->output_pins.size(), card->output_pins.size());
    // Internally-wired pPressIn must NOT appear as an unwired input pin!
    EXPECT_EQ(findPin(mutedCard->input_pins, "ingot"), nullptr);
}

TEST(SubgraphViewTest, LinkBundlingMultiLevelNestingPortalsAndAutoPlacement) {
    const auto pkg = makeRichSubgraphTestPackage();
    FactoryGraph g(pkg);
    FactorySolver solver;

    // Topology:
    // Root: Miner1 (ore), Miner2 (ore)
    // A (child of Root):
    //   B (child of A): Smelt1 (ore->ingot), Smelt2 (ore->ingot)
    // C (sibling of A under Root): Press1 (ingot->plate), Press2 (ingot->plate)
    // Wires:
    //   Miner1 -> Smelt1, Miner1 -> Smelt2 (2 parallel wires from Miner1.out -> A's ore proxy -> B's ore proxy)
    //   Miner2 -> Smelt2
    //   Smelt1 -> Press1, Smelt2 -> Press2 (2 parallel wires A's ingot proxy -> C's ingot proxy!)
    const uint64_t nMiner1 = g.addNode("Miner A", "mine_ore");
    const uint64_t nMiner2 = g.addNode("Miner B", "mine_ore");
    const uint64_t nSmelt1 = g.addNode("Smelt 1", "smelt");
    const uint64_t nSmelt2 = g.addNode("Smelt 2", "smelt");
    const uint64_t nPress1 = g.addNode("Press 1", "make_plate");
    const uint64_t nPress2 = g.addNode("Press 2", "make_plate");

    const uint64_t sgA = g.addSubgraph("Smelting", kRootSubgraphId, Vec2{300.0f, 100.0f});
    const uint64_t sgB = g.addSubgraph("Furnaces", sgA, Vec2{100.0f, 50.0f});
    const uint64_t sgC = g.addSubgraph("Stamping", kRootSubgraphId, Vec2{700.0f, 100.0f});

    ASSERT_TRUE(g.setNodeSubgraph(nSmelt1, sgB));
    ASSERT_TRUE(g.setNodeSubgraph(nSmelt2, sgB));
    ASSERT_TRUE(g.setNodeSubgraph(nPress1, sgC));
    ASSERT_TRUE(g.setNodeSubgraph(nPress2, sgC));

    g.setNodePosition(nSmelt1, Vec2{200.0f, 100.0f});
    g.setNodePosition(nSmelt2, Vec2{200.0f, 100.0f}); // Same Y so auto-placed portals trigger de-overlap!
    g.setNodePosition(nPress1, Vec2{100.0f, 50.0f});
    g.setNodePosition(nPress2, Vec2{100.0f, 200.0f});

    const uint64_t pM1Out = g.getNode(nMiner1)->output_ports[0];
    const uint64_t pM2Out = g.getNode(nMiner2)->output_ports[0];
    const uint64_t pS1In = g.getNode(nSmelt1)->input_ports[0];
    const uint64_t pS2In = g.getNode(nSmelt2)->input_ports[0];
    const uint64_t pS1Out = g.getNode(nSmelt1)->output_ports[0];
    const uint64_t pS2Out = g.getNode(nSmelt2)->output_ports[0];
    const uint64_t pP1In = g.getNode(nPress1)->input_ports[0];
    const uint64_t pP2In = g.getNode(nPress2)->input_ports[0];
    const uint64_t pP1Out = g.getNode(nPress1)->output_ports[0];
    const uint64_t pP2Out = g.getNode(nPress2)->output_ports[0];

    const uint64_t cM1S1 = g.addConnection(pM1Out, pS1In);
    const uint64_t cM1S2 = g.addConnection(pM1Out, pS2In);
    const uint64_t cM2S2 = g.addConnection(pM2Out, pS2In);
    const uint64_t cS1P1 = g.addConnection(pS1Out, pP1In);
    const uint64_t cS2P2 = g.addConnection(pS2Out, pP2In);
    ASSERT_TRUE(g.setPortConstraint(pP1Out, 5.0, ConstraintMode::TARGET));
    ASSERT_TRUE(g.setPortConstraint(pP2Out, 10.0, ConstraintMode::TARGET));
    ASSERT_EQ(solver.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);

    // --- Check Root canvas projection ---
    const SubgraphCanvasView rootView = buildSubgraphCanvasView(g, &solver, kRootSubgraphId);
    EXPECT_EQ(rootView.direct_node_ids.size(), 2u);
    EXPECT_EQ(rootView.subgraph_cards.size(), 2u);
    EXPECT_TRUE(rootView.portals.empty());

    const SubgraphCardView* cardA = findCard(rootView, sgA);
    ASSERT_NE(cardA, nullptr);
    EXPECT_EQ(cardA->direct_child_subgraphs, 1u);
    EXPECT_EQ(cardA->total_nested_subgraphs, 1u);
    EXPECT_EQ(cardA->total_recipe_nodes, 2u);

    // Root visual links:
    // 1) Miner A -> A(ore): bundled {cM1S1, cM1S2}
    // 2) Miner B -> A(ore): single {cM2S2}
    // 3) A(ingot) -> C(ingot): bundled {cS1P1, cS2P2} with summed rate 10 + 20 = 30
    ASSERT_EQ(rootView.visual_links.size(), 3u);
    const VisualLinkView* linkAC = nullptr;
    const VisualLinkView* linkM1A = nullptr;
    for (const auto& vl : rootView.visual_links) {
        if (vl.key.from.kind == VisualEndpointKind::SubgraphProxyPin &&
            vl.key.from.id == sgA &&
            vl.key.to.kind == VisualEndpointKind::SubgraphProxyPin &&
            vl.key.to.id == sgC) {
            linkAC = &vl;
        }
        if (vl.key.from.kind == VisualEndpointKind::RealPort &&
            vl.key.from.id == pM1Out) {
            linkM1A = &vl;
        }
    }
    ASSERT_NE(linkAC, nullptr);
    EXPECT_TRUE(linkAC->is_bundled());
    EXPECT_EQ(linkAC->connection_ids, (std::vector<uint64_t>{cS1P1, cS2P2}));
    EXPECT_NEAR(linkAC->total_rate, 30.0, 1e-6);
    EXPECT_EQ(linkAC->aggregate_state, WireState::OK);

    ASSERT_NE(linkM1A, nullptr);
    EXPECT_TRUE(linkM1A->is_bundled());
    EXPECT_EQ(linkM1A->connection_ids, (std::vector<uint64_t>{cM1S1, cM1S2}));

    // --- Check inside B (Root > A > B) projection: portals & de-overlap & LCA-relative labels ---
    const SubgraphCanvasView viewB = buildSubgraphCanvasView(g, &solver, sgB);
    EXPECT_EQ(viewB.direct_node_ids.size(), 2u);
    ASSERT_EQ(viewB.portals.size(), 4u); // Incoming: pM1Out, pM2Out; Outgoing: pP1In, pP2In

    const BoundaryPortalView* portM1 = findPortal(viewB, pM1Out);
    const BoundaryPortalView* portM2 = findPortal(viewB, pM2Out);
    const BoundaryPortalView* portP1 = findPortal(viewB, pP1In);
    const BoundaryPortalView* portP2 = findPortal(viewB, pP2In);
    ASSERT_NE(portM1, nullptr);
    ASSERT_NE(portM2, nullptr);
    ASSERT_NE(portP1, nullptr);
    ASSERT_NE(portP2, nullptr);

    EXPECT_TRUE(portM1->is_incoming);
    EXPECT_TRUE(portM2->is_incoming);
    EXPECT_FALSE(portP1->is_incoming);
    EXPECT_FALSE(portP2->is_incoming);
    // LCA(B, Root) = Root -> peer label is just "Miner A"
    EXPECT_EQ(portM1->peer_label, "Miner A");
    // LCA(B, C) = Root -> peer label is "Stamping / Press 1"
    EXPECT_EQ(portP1->peer_label, "Stamping / Press 1");
    EXPECT_EQ(portP2->peer_label, "Stamping / Press 2");

    // De-overlap: since Smelt1 and Smelt2 share Y=100, auto-placed incoming portals must be >= 40 px apart
    EXPECT_GE(std::abs(portM2->position.y - portM1->position.y), 40.0f - 1e-3f);
    // Same for auto-placed outgoing portals
    EXPECT_GE(std::abs(portP2->position.y - portP1->position.y), 40.0f - 1e-3f);
    // Incoming portals placed to the left of Smelt1 (x=200 -> 200 - 220 = -20)
    EXPECT_LT(portM1->position.x, 200.0f);
    // Outgoing portals placed to the right of Smelt1
    EXPECT_GT(portP1->position.x, 200.0f);

    // Saved portal position is respected verbatim
    ASSERT_TRUE(g.setSubgraphPortalPosition(sgB, pM1Out, Vec2{-400.0f, 333.0f}));
    const SubgraphCanvasView viewBSaved = buildSubgraphCanvasView(g, &solver, sgB);
    const BoundaryPortalView* portM1Saved = findPortal(viewBSaved, pM1Out);
    ASSERT_NE(portM1Saved, nullptr);
    EXPECT_TRUE(portM1Saved->has_saved_position);
    EXPECT_EQ(portM1Saved->position, (Vec2{-400.0f, 333.0f}));

    // --- Check inside C (sibling of A): incoming portal labels show "Smelting / Furnaces / Smelt 1" ---
    const SubgraphCanvasView viewC = buildSubgraphCanvasView(g, &solver, sgC);
    const BoundaryPortalView* portS1InC = findPortal(viewC, pS1Out);
    ASSERT_NE(portS1InC, nullptr);
    EXPECT_EQ(portS1InC->peer_label, "Smelting / Furnaces / Smelt 1");
}

TEST(SubgraphViewTest, AutoIconHealthPriorityMetricsCardAndPortalLayout) {
    const auto pkg = makeRichSubgraphTestPackage();
    FactoryGraph g(pkg);
    FactorySolver solver;

    const uint64_t sgEmpty = g.addSubgraph("Empty", kRootSubgraphId);
    const uint64_t sgAutoIcon = g.addSubgraph("Prod", kRootSubgraphId);
    const uint64_t sgMachOnly = g.addSubgraph("NoOut", kRootSubgraphId);

    // sgAutoIcon: smelt_with_slag produces 10 ingot + 2 slag -> auto-icon picks highest-rate output ("ingot")
    const uint64_t nSmelt = g.addNode("Smelter", "smelt_with_slag");
    ASSERT_TRUE(g.setNodeSubgraph(nSmelt, sgAutoIcon));
    ASSERT_TRUE(g.setPortConstraint(g.getNode(nSmelt)->output_ports[0], 10.0, ConstraintMode::TARGET));

    // sgMachOnly: hide_unwired_pins = true so no output_pins -> falls back to dominant machine ("miner")
    const uint64_t nM1 = g.addNode("M1", "mine_ore");
    const uint64_t nM2 = g.addNode("M2", "mine_copper");
    ASSERT_TRUE(g.setNodeSubgraph(nM1, sgMachOnly));
    ASSERT_TRUE(g.setNodeSubgraph(nM2, sgMachOnly));
    ASSERT_TRUE(g.setSubgraphHideUnwiredPins(sgMachOnly, true));

    ASSERT_EQ(solver.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);

    const SubgraphCanvasView view1 = buildSubgraphCanvasView(g, &solver, kRootSubgraphId);
    const SubgraphCardView* cEmpty = findCard(view1, sgEmpty);
    const SubgraphCardView* cProd = findCard(view1, sgAutoIcon);
    const SubgraphCardView* cMach = findCard(view1, sgMachOnly);
    ASSERT_NE(cEmpty, nullptr);
    ASSERT_NE(cProd, nullptr);
    ASSERT_NE(cMach, nullptr);

    // Auto-icon priority
    EXPECT_EQ(cEmpty->resolved_icon_kind, SubgraphIconKind::Auto);
    EXPECT_TRUE(cEmpty->resolved_icon_id.empty());
    EXPECT_EQ(cProd->resolved_icon_kind, SubgraphIconKind::Resource);
    EXPECT_EQ(cProd->resolved_icon_id, "ingot");
    EXPECT_EQ(cMach->resolved_icon_kind, SubgraphIconKind::Machine);
    EXPECT_EQ(cMach->resolved_icon_id, "miner");

    // Explicit icon override takes precedence
    ASSERT_TRUE(g.setSubgraphIcon(sgAutoIcon, SubgraphIconSpec{SubgraphIconKind::Machine, "press"}));
    const SubgraphCanvasView viewOverride = buildSubgraphCanvasView(g, &solver, kRootSubgraphId);
    const SubgraphCardView* cProdOvr = findCard(viewOverride, sgAutoIcon);
    ASSERT_NE(cProdOvr, nullptr);
    EXPECT_EQ(cProdOvr->resolved_icon_kind, SubgraphIconKind::Machine);
    EXPECT_EQ(cProdOvr->resolved_icon_id, "press");

    // Metrics: only display: ["totals"] metrics (power, heat) appear; body_only is excluded!
    EXPECT_EQ(cProd->summary_metrics.size(), 2u);
    for (const auto& mt : cProd->summary_metrics) {
        EXPECT_NE(mt.metric_id, "body_only");
    }

    // Health rollup: Ok -> Warning -> Bottleneck -> Error (priority: Error > Bottleneck > Warning > Muted > Ok)
    EXPECT_EQ(cProd->health, SubgraphHealth::Ok);

    // Trigger Warning (out-of-range numeric parameter clamped with WARNING)
    ASSERT_TRUE(g.setNodeParam(nSmelt, "clock", gamedata::ParamValue::number(999.0)));
    ASSERT_EQ(solver.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(findCard(buildSubgraphCanvasView(g, &solver, kRootSubgraphId), sgAutoIcon)->health,
              SubgraphHealth::Warning);

    // Trigger Bottleneck (cap ore input below 10/s target) -> overrides Warning
    ASSERT_TRUE(g.setPortConstraint(g.getNode(nSmelt)->input_ports[0], 5.0, ConstraintMode::LIMIT));
    ASSERT_EQ(solver.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    {
        const SubgraphCanvasView bv = buildSubgraphCanvasView(g, &solver, kRootSubgraphId);
        const SubgraphCardView* bc = findCard(bv, sgAutoIcon);
        ASSERT_NE(bc, nullptr);
        EXPECT_EQ(bc->health, SubgraphHealth::Bottleneck);
        const ProxyPinView* ingotPin = findPin(bc->output_pins, "ingot");
        ASSERT_NE(ingotPin, nullptr);
        EXPECT_TRUE(ingotPin->is_bottlenecked);
        EXPECT_NEAR(ingotPin->min_goal_saturation, 0.5, 1e-4);
    }

    // Trigger Error (invalid formula on machine constraint) -> overrides Bottleneck
    ASSERT_TRUE(g.setNodeMachineConstraintExpr(nSmelt, "1 / 0"));
    EXPECT_EQ(findCard(buildSubgraphCanvasView(g, &solver, kRootSubgraphId), sgAutoIcon)->health,
              SubgraphHealth::Error);

    // Muting all descendants overrides to Muted (no active non-muted nodes have errors)
    ASSERT_TRUE(g.setNodeMuted(nSmelt, true));
    {
        const SubgraphCanvasView mv = buildSubgraphCanvasView(g, &solver, kRootSubgraphId);
        const SubgraphCardView* mc = findCard(mv, sgAutoIcon);
        ASSERT_NE(mc, nullptr);
        EXPECT_TRUE(mc->all_descendants_muted);
        EXPECT_EQ(mc->health, SubgraphHealth::Muted);
    }

    // --- Deterministic Card Layout across Minimal / Default / Detailed ---
    const NodeLayout layMin = computeSubgraphCardLayout(*cProd, NodeDensity::Minimal);
    const NodeLayout layDef = computeSubgraphCardLayout(*cProd, NodeDensity::Default);
    const NodeLayout layDet = computeSubgraphCardLayout(*cProd, NodeDensity::Detailed);

    EXPECT_TRUE(layMin.isSubgraphCard);
    EXPECT_TRUE(layMin.showHeader); // Header ALWAYS shown on Subgraph Cards (§4.2)
    EXPECT_TRUE(layDef.showHeader);
    EXPECT_TRUE(layDet.showHeader);
    EXPECT_FALSE(layMin.showResourceNames);
    EXPECT_FALSE(layDef.showResourceNames);
    EXPECT_TRUE(layDet.showResourceNames);
    EXPECT_FALSE(layMin.showMachineSubtitle);
    EXPECT_FALSE(layDef.showMachineSubtitle);
    EXPECT_FALSE(layDet.showMachineSubtitle);
    EXPECT_EQ(layDef.inputPinRects.size(), cProd->input_pins.size());
    EXPECT_EQ(layDef.outputPinRects.size(), cProd->output_pins.size());
    EXPECT_TRUE(layMin.middleMetricRects.empty());
    EXPECT_EQ(layDef.middleMetricRects.size(), 2u);
    EXPECT_TRUE(layDef.bodyRowRects.empty());
    EXPECT_TRUE(layDet.middleMetricRects.empty());
    EXPECT_EQ(layDet.bodyRowRects.size(), 2u);
    EXPECT_GT(layDet.footerRect.height(), 0.0f);
    EXPECT_LE(layMin.size.x, layDef.size.x);
    EXPECT_LT(layDef.size.x, layDet.size.x);
    EXPECT_LT(layMin.size.y, layDef.size.y);
    EXPECT_LT(layDef.size.y, layDet.size.y);

    // --- Boundary Portal Layout ---
    BoundaryPortalView inPortal;
    inPortal.is_incoming = true;
    inPortal.peer_label = "Miner A";
    const NodeLayout pInDef = computePortalCardLayout(inPortal, NodeDensity::Default);
    const NodeLayout pInMin = computePortalCardLayout(inPortal, NodeDensity::Minimal);
    EXPECT_TRUE(pInDef.isPortal);
    EXPECT_TRUE(pInDef.isTerminal);
    EXPECT_TRUE(pInDef.isTerminalSource);
    EXPECT_FLOAT_EQ(pInDef.size.y, NodeLayoutMetrics::kTerminalHeight);
    EXPECT_EQ(pInDef.outputPinRects.size(), 1u);
    EXPECT_TRUE(pInDef.inputPinRects.empty());
    EXPECT_LT(pInMin.size.x, pInDef.size.x);

    BoundaryPortalView outPortal;
    outPortal.is_incoming = false;
    outPortal.peer_label = "Press 1";
    const NodeLayout pOutDef = computePortalCardLayout(outPortal, NodeDensity::Default);
    EXPECT_TRUE(pOutDef.isPortal);
    EXPECT_FALSE(pOutDef.isTerminalSource);
    EXPECT_FLOAT_EQ(pOutDef.size.y, NodeLayoutMetrics::kTerminalHeight);
    EXPECT_EQ(pOutDef.inputPinRects.size(), 1u);
    EXPECT_TRUE(pOutDef.outputPinRects.empty());
}

TEST(SubgraphViewTest, CompatibleInnerPortsCardBodyDetectionAndSmartNaming) {
    const auto pkg = makeRichSubgraphTestPackage();
    FactoryGraph g(pkg);
    FactorySolver solver;

    const uint64_t nMiner = g.addNode("RootMiner", "mine_ore");
    const uint64_t sg = g.addSubgraph("Smelting", kRootSubgraphId);
    const uint64_t sgSub = g.addSubgraph("Bay 2", sg);

    const uint64_t nS1 = g.addNode("Smelter 1", "smelt"); // Wired from RootMiner
    const uint64_t nS2 = g.addNode("Smelter 2", "smelt"); // Unwired in sgSub
    const uint64_t nS3 = g.addNode("Smelter 3", "smelt"); // Muted -> excluded
    ASSERT_TRUE(g.setNodeSubgraph(nS1, sg));
    ASSERT_TRUE(g.setNodeSubgraph(nS2, sgSub));
    ASSERT_TRUE(g.setNodeSubgraph(nS3, sg));
    ASSERT_TRUE(g.setNodeMuted(nS3, true));

    const uint64_t pMinerOut = g.getNode(nMiner)->output_ports[0];
    const uint64_t pS1In = g.getNode(nS1)->input_ports[0];
    const uint64_t pS2In = g.getNode(nS2)->input_ports[0];
    ASSERT_NE(g.addConnection(pMinerOut, pS1In), static_cast<uint64_t>(-1));

    // Even when hide_unwired_pins = true, card-body detection finds compatible inner ore inputs!
    ASSERT_TRUE(g.setSubgraphHideUnwiredPins(sg, true));
    EXPECT_TRUE(subgraphHasCompatibleInnerPort(g, sg, "ore", /*wantInput=*/true, nMiner));
    EXPECT_FALSE(subgraphHasCompatibleInnerPort(g, sg, "copper", /*wantInput=*/true, nMiner));

    const auto ports = collectCompatibleInnerPorts(g, sg, "ore", /*wantInput=*/true, pMinerOut);
    ASSERT_EQ(ports.size(), 2u); // Muted nS3 excluded
    // Unwired port (Smelter 2 in Bay 2) sorts BEFORE already-wired port (Smelter 1)
    EXPECT_EQ(ports[0].port_id, pS2In);
    EXPECT_TRUE(ports[0].is_unwired);
    EXPECT_EQ(ports[0].relative_path, "Bay 2");
    EXPECT_FALSE(ports[0].already_connected_to_exclude);

    EXPECT_EQ(ports[1].port_id, pS1In);
    EXPECT_FALSE(ports[1].is_unwired);
    EXPECT_TRUE(ports[1].relative_path.empty());
    EXPECT_TRUE(ports[1].already_connected_to_exclude);

    // Smart naming (proposeSubgraphName, §6.1)
    // 1. Single output resource -> resource display name ("Iron Ingot")
    EXPECT_EQ(proposeSubgraphName(g, kRootSubgraphId, std::vector<uint64_t>{nS1}), "Iron Ingot");

    // 2. Multiple outputs with unique highest rate -> highest-rate resource name
    const uint64_t nSlagSmelt = g.addNode("SlagSmelt", "smelt_with_slag");
    ASSERT_TRUE(g.setPortConstraint(g.getNode(nSlagSmelt)->output_ports[0], 10.0, ConstraintMode::TARGET));
    ASSERT_EQ(solver.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(proposeSubgraphName(g, kRootSubgraphId, std::vector<uint64_t>{nSlagSmelt}), "Iron Ingot");

    // 3. No outputs / tied 0-rate outputs -> fallback "Subgraph 1", then "Subgraph 2" skipping existing
    const uint64_t nV1 = g.addVirtualNode(NodeKind::ResourceSink, "ore");
    EXPECT_EQ(proposeSubgraphName(g, kRootSubgraphId, std::vector<uint64_t>{nV1}), "Subgraph 1");
    g.addSubgraph("Subgraph 1", kRootSubgraphId);
    EXPECT_EQ(proposeSubgraphName(g, kRootSubgraphId, std::vector<uint64_t>{nV1}), "Subgraph 2");
}

TEST(SubgraphViewTest, NavHistoryPushBackForwardTruncationDeletedSkippingAndFallback) {
    const auto pkg = makeRichSubgraphTestPackage();
    FactoryGraph g(pkg);

    const uint64_t sgA = g.addSubgraph("A", kRootSubgraphId);
    const uint64_t sgB = g.addSubgraph("B", sgA);
    const uint64_t sgC = g.addSubgraph("C", kRootSubgraphId);

    SubgraphNavHistory hist;
    EXPECT_FALSE(hist.canGoBack(g));
    EXPECT_FALSE(hist.canGoForward(g));

    // Duplicate push is a no-op
    hist.push(kRootSubgraphId);
    EXPECT_EQ(hist.entries.size(), 1u);

    hist.push(sgA);
    hist.push(sgB);
    EXPECT_TRUE(hist.canGoBack(g));
    EXPECT_FALSE(hist.canGoForward(g));

    // Back -> A -> Root
    EXPECT_EQ(hist.goBack(g), std::optional<uint64_t>(sgA));
    EXPECT_TRUE(hist.canGoForward(g));
    EXPECT_EQ(hist.goBack(g), std::optional<uint64_t>(kRootSubgraphId));
    EXPECT_FALSE(hist.canGoBack(g));

    // Forward -> A, then push C truncates B from forward stack
    EXPECT_EQ(hist.goForward(g), std::optional<uint64_t>(sgA));
    hist.push(sgC);
    EXPECT_FALSE(hist.canGoForward(g));
    EXPECT_EQ(hist.entries, (std::vector<uint64_t>{kRootSubgraphId, sgA, sgC}));

    // Delete sgA -> goBack from C skips deleted A and lands directly on Root!
    ASSERT_TRUE(g.setSubgraphParent(sgB, kRootSubgraphId));
    ASSERT_TRUE(g.removeSubgraph(sgA));
    EXPECT_TRUE(hist.canGoBack(g));
    EXPECT_EQ(hist.goBack(g), std::optional<uint64_t>(kRootSubgraphId));
    EXPECT_EQ(hist.goForward(g), std::optional<uint64_t>(sgC));

    // Silent undo/redo ancestor fallback (§6.5)
    const uint64_t sgX = g.addSubgraph("X", kRootSubgraphId);
    const uint64_t sgY = g.addSubgraph("Y", sgX);
    const uint64_t sgZ = g.addSubgraph("Z", sgY);
    const std::vector<uint64_t> chain = g.getSubgraphPath(sgZ); // [0, X, Y, Z]
    EXPECT_EQ(resolveSurvivingSubgraphAncestor(g, chain), sgZ);
    ASSERT_TRUE(g.removeSubgraph(sgZ));
    EXPECT_EQ(resolveSurvivingSubgraphAncestor(g, chain), sgY);
    ASSERT_TRUE(g.removeSubgraph(sgY));
    EXPECT_EQ(resolveSurvivingSubgraphAncestor(g, chain), sgX);
    ASSERT_TRUE(g.removeSubgraph(sgX));
    EXPECT_EQ(resolveSurvivingSubgraphAncestor(g, chain), kRootSubgraphId);

    // kMaxEntries cap enforcement
    hist.reset(kRootSubgraphId);
    for (size_t i = 0; i < SubgraphNavHistory::kMaxEntries + 20; ++i) {
        hist.push((i % 2 == 0) ? sgB : sgC);
    }
    EXPECT_EQ(hist.entries.size(), SubgraphNavHistory::kMaxEntries);
    EXPECT_EQ(hist.cursor, SubgraphNavHistory::kMaxEntries - 1);
}

TEST(SubgraphViewTest, BreadcrumbLayoutCollapsingAndWidthBudget) {
    // Empty
    {
        const auto layout = computeBreadcrumbLayout({}, 12.0f, 24.0f, 300.0f);
        EXPECT_TRUE(layout.leading_indices.empty());
        EXPECT_FALSE(layout.is_collapsed());
    }

    // Single segment (Root) and 2 segments (Root > A) never collapse
    {
        const float w1[] = {40.0f};
        const auto l1 = computeBreadcrumbLayout(w1, 12.0f, 24.0f, 10.0f);
        EXPECT_EQ(l1.leading_indices, (std::vector<size_t>{0}));
        EXPECT_FALSE(l1.is_collapsed());

        const float w2[] = {40.0f, 100.0f};
        const auto l2 = computeBreadcrumbLayout(w2, 12.0f, 24.0f, 50.0f);
        EXPECT_EQ(l2.leading_indices, (std::vector<size_t>{0, 1}));
        EXPECT_FALSE(l2.is_collapsed());
    }

    // 5 segments: Root (40) > A (60) > B (60) > Cracker (80) > Polyethylene (100)
    // Full width = 40+60+60+80+100 + 4*10 = 380
    const float w5[] = {40.0f, 60.0f, 60.0f, 80.0f, 100.0f};

    // Fits comfortably -> uncollapsed
    {
        const auto l = computeBreadcrumbLayout(w5, 10.0f, 24.0f, 400.0f);
        EXPECT_FALSE(l.is_collapsed());
        EXPECT_EQ(l.leading_indices, (std::vector<size_t>{0, 1, 2, 3, 4}));
        EXPECT_TRUE(l.collapsed_indices.empty());
        EXPECT_TRUE(l.trailing_indices.empty());
    }

    // Medium budget (280): Root(40) + sep(10) + ellip(24) + sep(10) + Cracker(80) + sep(10) + Polyethylene(100) = 274 <= 280
    // Adding B(60)+sep(10) = 344 > 280 -> collapses {1, 2} (A, B) and keeps Cracker + Polyethylene!
    {
        const auto l = computeBreadcrumbLayout(w5, 10.0f, 24.0f, 280.0f);
        EXPECT_TRUE(l.is_collapsed());
        EXPECT_EQ(l.leading_indices, (std::vector<size_t>{0}));
        EXPECT_EQ(l.collapsed_indices, (std::vector<size_t>{1, 2}));
        EXPECT_EQ(l.trailing_indices, (std::vector<size_t>{3, 4}));
    }

    // Narrow budget (200): only Root > ... > Polyethylene fits -> collapses {1, 2, 3}
    {
        const auto l = computeBreadcrumbLayout(w5, 10.0f, 24.0f, 200.0f);
        EXPECT_TRUE(l.is_collapsed());
        EXPECT_EQ(l.leading_indices, (std::vector<size_t>{0}));
        EXPECT_EQ(l.collapsed_indices, (std::vector<size_t>{1, 2, 3}));
        EXPECT_EQ(l.trailing_indices, (std::vector<size_t>{4}));
    }

    // 3 segments under tight budget -> collapses middle index {1}
    {
        const float w3[] = {40.0f, 80.0f, 100.0f};
        const auto l = computeBreadcrumbLayout(w3, 10.0f, 24.0f, 180.0f);
        EXPECT_TRUE(l.is_collapsed());
        EXPECT_EQ(l.leading_indices, (std::vector<size_t>{0}));
        EXPECT_EQ(l.collapsed_indices, (std::vector<size_t>{1}));
        EXPECT_EQ(l.trailing_indices, (std::vector<size_t>{2}));
    }
}

TEST(SubgraphWorkbenchTest, ScopedTotalsSubgraphEmptyAndBulkEditEffectiveMute) {
    auto gd = makeTestPackage();
    FactoryGraph g(gd);

    // Root miner -> sgA smelter -> Root assembler
    const uint64_t nMine = g.addNode("Miner", "mine_ore");
    const uint64_t nSmelt = g.addNode("Smelter", "smelt");
    const uint64_t nAsm = g.addNode("Assembler", "make_plate");

    const uint64_t sgA = g.addSubgraph("Smelting", kRootSubgraphId);
    const uint64_t sgEmpty = g.addSubgraph("EmptyUnit", kRootSubgraphId);
    ASSERT_TRUE(g.setNodeSubgraph(nSmelt, sgA));

    const uint64_t pMineOut = g.getNode(nMine)->output_ports[0];
    const uint64_t pSmeltIn = g.getNode(nSmelt)->input_ports[0];
    const uint64_t pSmeltOut = g.getNode(nSmelt)->output_ports[0];
    const uint64_t pAsmIn = g.getNode(nAsm)->input_ports[0];
    const uint64_t pAsmOut = g.getNode(nAsm)->output_ports[0];

    ASSERT_NE(g.addConnection(pMineOut, pSmeltIn), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(pSmeltOut, pAsmIn), static_cast<uint64_t>(-1));
    ASSERT_TRUE(g.setPortConstraint(pAsmOut, 1.0, ConstraintMode::TARGET));

    FactorySolver solver;
    ASSERT_EQ(solver.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);

    // 1. Populated subgraph scope: only nSmelt is in scope; crossing wires become Net Input (ore) & Net Output (ingot)!
    const std::vector<uint64_t> sgANodes = g.collectSubgraphDescendantNodes(sgA);
    const ScopedTotalsResult sgATotals = computeScopedTotals(g, solver, TotalsScope::Subgraph, {}, sgANodes);
    EXPECT_EQ(sgATotals.scoped_node_count, 1u);
    bool foundBalance = false;
    for (const auto& sec : sgATotals.sections) {
        if (sec.kind == gamedata::PanelBlockKind::ResourceBalance) {
            foundBalance = true;
            ASSERT_EQ(sec.balance.inputs.size(), 1u);
            EXPECT_EQ(sec.balance.inputs[0].resource_key, "ore");
            EXPECT_NEAR(sec.balance.inputs[0].rate_per_s, 2.0, 1e-6);
            ASSERT_EQ(sec.balance.outputs.size(), 1u);
            EXPECT_EQ(sec.balance.outputs[0].resource_key, "ingot");
            EXPECT_NEAR(sec.balance.outputs[0].rate_per_s, 2.0, 1e-6);
        }
    }
    EXPECT_TRUE(foundBalance);

    // 2. Empty subgraph scope MUST report 0 nodes (not fall back to whole Project!)
    const std::vector<uint64_t> emptyNodes = g.collectSubgraphDescendantNodes(sgEmpty);
    EXPECT_TRUE(emptyNodes.empty());
    const ScopedTotalsResult emptyTotals = computeScopedTotals(g, solver, TotalsScope::Subgraph, {}, emptyNodes);
    EXPECT_EQ(emptyTotals.scoped_node_count, 0u);

    // 3. BulkEdit effective-mute check: muting sgA makes inner nSmelt effectively muted in SharedInspectorData
    ASSERT_TRUE(g.setSubgraphMuted(sgA, true));
    const SharedInspectorData sharedMuted = computeSharedInspectorData(g, {nSmelt});
    EXPECT_TRUE(sharedMuted.all_muted);
    EXPECT_FALSE(sharedMuted.any_unmuted);
}

TEST(SubgraphWorkbenchTest, ExplorerTreeHierarchyHealthAndMultiTokenSearch) {
    auto gd = makeTestPackage();
    FactoryGraph g(gd);

    const uint64_t sgPetro = g.addSubgraph("Petrochem", kRootSubgraphId);
    const uint64_t sgPoly = g.addSubgraph("Polyethylene", sgPetro);
    const uint64_t sgSmelt = g.addSubgraph("Smelting", kRootSubgraphId);
    const uint64_t sgEmpty = g.addSubgraph("Storage", kRootSubgraphId);

    ASSERT_TRUE(g.setSubgraphAccentColor(sgPetro, "teal"));
    ASSERT_TRUE(g.setSubgraphMuted(sgSmelt, true));

    const uint64_t nRootMine = g.addNode("Root Miner", "mine_ore");
    const uint64_t nSmelt = g.addNode("Ore Furnace", "smelt");
    const uint64_t nPlate = g.addNode("Plate Press", "make_plate");
    const uint64_t nBad = g.addNode("Broken Reactor", "mine_copper");
    ASSERT_TRUE(g.setNodeSubgraph(nSmelt, sgSmelt));
    ASSERT_TRUE(g.setNodeSubgraph(nPlate, sgPoly));
    ASSERT_TRUE(g.setNodeSubgraph(nBad, sgPetro));

    // Give nBad an invalid formula error -> Petrochem health rolls up to Error
    ASSERT_TRUE(g.setNodeMachineConstraintExpr(nBad, "1 / 0 +", ConstraintMode::LIMIT));

    FactorySolver solver;
    (void)solver.solve(g);

    // 1. Unfiltered hierarchy tree
    const ExplorerTree full = buildExplorerTree(g, solver, "");
    EXPECT_FALSE(full.query_active);
    EXPECT_EQ(full.root.subgraph_id, kRootSubgraphId);
    EXPECT_EQ(full.root.total_node_count, 4u);
    EXPECT_EQ(full.root.direct_nodes.size(), 1u);
    EXPECT_EQ(full.root.direct_nodes[0].node_id, nRootMine);
    ASSERT_EQ(full.root.child_subgraphs.size(), 3u);
    // Natural alphabetical order: Petrochem, Smelting, Storage
    EXPECT_EQ(full.root.child_subgraphs[0].name, "Petrochem");
    EXPECT_EQ(full.root.child_subgraphs[1].name, "Smelting");
    EXPECT_EQ(full.root.child_subgraphs[2].name, "Storage");

    EXPECT_EQ(full.root.child_subgraphs[0].total_node_count, 2u);
    EXPECT_EQ(full.root.child_subgraphs[0].health, ExplorerNodeHealth::Error);
    EXPECT_EQ(full.root.child_subgraphs[0].accent_color, "teal");
    ASSERT_EQ(full.root.child_subgraphs[0].child_subgraphs.size(), 1u);
    EXPECT_EQ(full.root.child_subgraphs[0].child_subgraphs[0].subgraph_id, sgPoly);
    EXPECT_EQ(full.root.child_subgraphs[0].child_subgraphs[0].total_node_count, 1u);

    EXPECT_EQ(full.root.child_subgraphs[1].health, ExplorerNodeHealth::Muted);
    EXPECT_TRUE(full.root.child_subgraphs[1].effectively_muted);
    EXPECT_EQ(full.root.child_subgraphs[2].total_node_count, 0u);

    // 2. Search matching subgraph name directly -> prunes Smelting & Storage, first_match is Petrochem
    const ExplorerTree qPetro = buildExplorerTree(g, solver, "petrochem");
    EXPECT_TRUE(qPetro.query_active);
    EXPECT_EQ(qPetro.first_match_kind, ExplorerFirstMatchKind::Subgraph);
    EXPECT_EQ(qPetro.first_match_id, sgPetro);
    ASSERT_EQ(qPetro.root.child_subgraphs.size(), 1u);
    EXPECT_EQ(qPetro.root.child_subgraphs[0].subgraph_id, sgPetro);
    EXPECT_TRUE(qPetro.root.child_subgraphs[0].direct_matches_query);

    // 3. Multi-token search combining ancestor subgraph name + inner node name -> matches Plate Press only
    const ExplorerTree qPlate = buildExplorerTree(g, solver, "petrochem plate");
    EXPECT_EQ(qPlate.first_match_kind, ExplorerFirstMatchKind::Node);
    EXPECT_EQ(qPlate.first_match_id, nPlate);
    EXPECT_EQ(qPlate.total_matched_nodes, 1u);
    ASSERT_EQ(qPlate.root.child_subgraphs.size(), 1u);
    EXPECT_TRUE(qPlate.root.child_subgraphs[0].has_matching_descendant);
    ASSERT_EQ(qPlate.root.child_subgraphs[0].child_subgraphs.size(), 1u);
    ASSERT_EQ(qPlate.root.child_subgraphs[0].child_subgraphs[0].direct_nodes.size(), 1u);
    EXPECT_EQ(qPlate.root.child_subgraphs[0].child_subgraphs[0].direct_nodes[0].node_id, nPlate);

    // 4. Search matching empty subgraph directly
    const ExplorerTree qEmpty = buildExplorerTree(g, solver, "storage");
    EXPECT_EQ(qEmpty.first_match_kind, ExplorerFirstMatchKind::Subgraph);
    EXPECT_EQ(qEmpty.first_match_id, sgEmpty);
    ASSERT_EQ(qEmpty.root.child_subgraphs.size(), 1u);
    EXPECT_EQ(qEmpty.root.child_subgraphs[0].subgraph_id, sgEmpty);

    // 5. Non-matching search
    const ExplorerTree qNone = buildExplorerTree(g, solver, "zzz_no_match");
    EXPECT_EQ(qNone.first_match_kind, ExplorerFirstMatchKind::None);
    EXPECT_TRUE(qNone.root.child_subgraphs.empty());
    EXPECT_TRUE(qNone.root.direct_nodes.empty());
}

TEST(SubgraphWorkbenchTest, ProblemsIncludeSubgraphIdAndPath) {
    auto gd = makeTestPackage();
    FactoryGraph g(gd);

    const uint64_t sgOuter = g.addSubgraph("Petrochem", kRootSubgraphId);
    const uint64_t sgInner = g.addSubgraph("Polyethylene", sgOuter);

    const uint64_t nMine = g.addNode("Root Miner", "mine_ore");
    const uint64_t nSmelt = g.addNode("Inner Smelter", "smelt");
    const uint64_t nBroken = g.addNode("Bad Formula Node", "make_plate");
    ASSERT_TRUE(g.setNodeSubgraph(nSmelt, sgInner));
    ASSERT_TRUE(g.setNodeSubgraph(nBroken, sgInner));

    const uint64_t pMineOut = g.getNode(nMine)->output_ports[0];
    const uint64_t pSmeltIn = g.getNode(nSmelt)->input_ports[0];
    const uint64_t pSmeltOut = g.getNode(nSmelt)->output_ports[0];
    ASSERT_NE(g.addConnection(pMineOut, pSmeltIn), static_cast<uint64_t>(-1));

    // Cap Root Miner at 1.0 ore/s, target Inner Smelter at 10.0 ingot/s -> Bottleneck inside sgInner caused by Root Miner!
    ASSERT_TRUE(g.setPortConstraint(pMineOut, 1.0, ConstraintMode::LIMIT));
    ASSERT_TRUE(g.setPortConstraint(pSmeltOut, 10.0, ConstraintMode::TARGET));
    // Invalid formula on nBroken inside sgInner
    ASSERT_TRUE(g.setNodeMachineConstraintExpr(nBroken, "((bad", ConstraintMode::LIMIT));
    // Invalid formula on Root Miner too (must have empty subgraph_path)
    ASSERT_TRUE(g.setNodeMachineConstraintExpr(nMine, "bad+", ConstraintMode::LIMIT));

    FactorySolver solver;
    ASSERT_EQ(solver.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);

    const std::vector<GraphProblem> problems = collectProblems(g, solver);
    bool foundInnerBottleneck = false;
    bool foundInnerFormula = false;
    bool foundRootFormula = false;

    for (const GraphProblem& p : problems) {
        if (p.severity == ProblemSeverity::Bottleneck && p.node_id == nSmelt) {
            foundInnerBottleneck = true;
            EXPECT_EQ(p.subgraph_id, sgInner);
            EXPECT_EQ(p.subgraph_path, "Petrochem / Polyethylene");
            ASSERT_FALSE(p.causes.empty());
            EXPECT_EQ(p.causes[0].node_id, nMine);
        } else if (p.tag == "INVALID FORMULA" && p.node_id == nBroken) {
            foundInnerFormula = true;
            EXPECT_EQ(p.subgraph_id, sgInner);
            EXPECT_EQ(p.subgraph_path, "Petrochem / Polyethylene");
        } else if (p.tag == "INVALID FORMULA" && p.node_id == nMine) {
            foundRootFormula = true;
            EXPECT_EQ(p.subgraph_id, kRootSubgraphId);
            EXPECT_TRUE(p.subgraph_path.empty());
        }
    }
    EXPECT_TRUE(foundInnerBottleneck);
    EXPECT_TRUE(foundInnerFormula);
    EXPECT_TRUE(foundRootFormula);
}

TEST(SubgraphViewTest, VirtualTerminalsExposedAsStubPinsLocalOnlyAndAutoNaming) {
    const auto pkg = makeTestPackage();
    FactoryGraph g(pkg);
    FactorySolver solver;

    // Standalone subgraph: Import(ore) -> Smelt1 & Smelt2 -> Export(ingot)
    // Plus: unconnected Import(copper), and local_only Export(plate) wired from Press.
    const uint64_t sg = g.addSubgraph("Module", kRootSubgraphId, Vec2{300.0f, 0.0f});
    const uint64_t nImpOre = g.addVirtualNode(NodeKind::ResourceSource, "ore", "Ore In");
    const uint64_t nSmelt1 = g.addNode("Smelt 1", "smelt");
    const uint64_t nSmelt2 = g.addNode("Smelt 2", "smelt");
    const uint64_t nExpIngot = g.addVirtualNode(NodeKind::ResourceSink, "ingot", "Ingot Out");
    const uint64_t nUnwiredCopper = g.addVirtualNode(NodeKind::ResourceSource, "copper", "Dangling Copper");
    const uint64_t nPress = g.addNode("Press", "make_plate");
    const uint64_t nLocalPlate = g.addVirtualNode(NodeKind::ResourceSink, "plate", "Local Plate Void");

    for (uint64_t nid : {nImpOre, nSmelt1, nSmelt2, nExpIngot, nUnwiredCopper, nPress, nLocalPlate}) {
        ASSERT_TRUE(g.setNodeSubgraph(nid, sg));
    }
    ASSERT_TRUE(g.setNodeLocalOnly(nLocalPlate, true));

    const uint64_t pImpOreOut = g.getNode(nImpOre)->output_ports[0];
    const uint64_t pSmelt1In = g.getNode(nSmelt1)->input_ports[0];
    const uint64_t pSmelt1Out = g.getNode(nSmelt1)->output_ports[0];
    const uint64_t pSmelt2In = g.getNode(nSmelt2)->input_ports[0];
    const uint64_t pSmelt2Out = g.getNode(nSmelt2)->output_ports[0];
    const uint64_t pExpIngotIn = g.getNode(nExpIngot)->input_ports[0];
    const uint64_t pPressOut = g.getNode(nPress)->output_ports[0];
    const uint64_t pLocalPlateIn = g.getNode(nLocalPlate)->input_ports[0];

    ASSERT_NE(g.addConnection(pImpOreOut, pSmelt1In), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(pImpOreOut, pSmelt2In), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(pSmelt1Out, pExpIngotIn), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(pSmelt2Out, pExpIngotIn), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(pPressOut, pLocalPlateIn), static_cast<uint64_t>(-1));
    ASSERT_TRUE(g.setPortConstraint(pExpIngotIn, 20.0, ConstraintMode::TARGET));
    ASSERT_EQ(solver.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);

    auto findPinByRes = [](const std::vector<ProxyPinView>& pins, std::string_view resKey) -> const ProxyPinView* {
        for (const auto& p : pins) {
            if (p.resource_key == resKey) return &p;
        }
        return nullptr;
    };

    // Hide unwired recipe ports to verify exposed virtual terminal stubs STILL appear!
    ASSERT_TRUE(g.setSubgraphHideUnwiredPins(sg, true));

    const SubgraphCanvasView view = buildSubgraphCanvasView(g, &solver, kRootSubgraphId);
    ASSERT_EQ(view.subgraph_cards.size(), 1u);
    const SubgraphCardView& card = view.subgraph_cards[0];

    // 1. Import(ore) exposed as Input stub pin (TerminalSource accent, HollowDiamond, outside label)
    const ProxyPinView* oreIn = findPinByRes(card.input_pins, "ore");
    ASSERT_NE(oreIn, nullptr);
    EXPECT_TRUE(oreIn->has_stub_terminals);
    EXPECT_FALSE(oreIn->has_crossing_wires);
    EXPECT_EQ(oreIn->stub_terminal_ids, (std::vector<uint64_t>{nImpOre}));
    EXPECT_NEAR(oreIn->stub_rate, 20.0, 1e-6);
    const PinVisualState oreVis = resolveProxyPinVisualState(*oreIn);
    EXPECT_EQ(oreVis.socket_shape, PinSocketShape::HollowDiamond);
    EXPECT_EQ(oreVis.accent, PinStatusAccent::TerminalSource);
    EXPECT_TRUE(oreVis.show_outside_label);

    // 2. Export(ingot) exposed as Output stub pin (TerminalSink accent, HollowCircle, Target glyph rolled up)
    const ProxyPinView* ingotOut = findPinByRes(card.output_pins, "ingot");
    ASSERT_NE(ingotOut, nullptr);
    EXPECT_TRUE(ingotOut->has_stub_terminals);
    EXPECT_EQ(ingotOut->stub_terminal_ids, (std::vector<uint64_t>{nExpIngot}));
    EXPECT_NEAR(ingotOut->stub_rate, 20.0, 1e-6);
    EXPECT_TRUE(ingotOut->has_constraint);
    const PinVisualState ingotVis = resolveProxyPinVisualState(*ingotOut);
    EXPECT_EQ(ingotVis.socket_shape, PinSocketShape::HollowCircle);
    EXPECT_EQ(ingotVis.accent, PinStatusAccent::TerminalSink);
    EXPECT_EQ(ingotVis.constraint_glyph, ConstraintGlyphKind::Target);

    // 3. Unconnected Import(copper) and local_only Export(plate) are NOT exposed!
    EXPECT_EQ(findPinByRes(card.input_pins, "copper"), nullptr);
    EXPECT_EQ(findPinByRes(card.output_pins, "copper"), nullptr);
    EXPECT_EQ(findPinByRes(card.output_pins, "plate"), nullptr);

    // 4. Auto-icon and smart Ctrl+G naming both recognize Export(ingot) stub!
    EXPECT_EQ(card.resolved_icon_kind, SubgraphIconKind::Resource);
    EXPECT_EQ(card.resolved_icon_id, "ingot");
    const std::vector<uint64_t> allGroupNodes = {nImpOre, nSmelt1, nSmelt2, nExpIngot};
    EXPECT_EQ(proposeSubgraphName(g, kRootSubgraphId, allGroupNodes), "Iron Ingot");

    // 5. Compatible inner ports lists virtual stubs FIRST with exact peer count
    EXPECT_TRUE(subgraphHasCompatibleInnerPort(g, sg, "ore", /*wantInput=*/true));
    EXPECT_TRUE(subgraphHasCompatibleInnerPort(g, sg, "ingot", /*wantInput=*/false));
    const auto oreCands = collectCompatibleInnerPorts(g, sg, "ore", /*wantInput=*/true);
    ASSERT_GE(oreCands.size(), 1u);
    EXPECT_TRUE(oreCands[0].is_virtual_stub);
    EXPECT_EQ(oreCands[0].node_id, nImpOre);
    EXPECT_EQ(oreCands[0].stub_peer_count, 2u);

    // 6. Toggling local_only hides Import(ore) stub immediately
    ASSERT_TRUE(g.setNodeLocalOnly(nImpOre, true));
    const SubgraphCanvasView afterLocal = buildSubgraphCanvasView(g, &solver, kRootSubgraphId);
    EXPECT_EQ(findPinByRes(afterLocal.subgraph_cards[0].input_pins, "ore"), nullptr);

    // 7. .fpp v2 JSON round-trip preserves local_only flag
    const nlohmann::json serialized = g.serialize();
    FactoryGraph loaded(pkg);
    ASSERT_TRUE(loaded.deserialize(serialized, pkg));
    ASSERT_NE(loaded.getNode(nLocalPlate), nullptr);
    EXPECT_TRUE(loaded.getNode(nLocalPlate)->local_only);
    ASSERT_NE(loaded.getNode(nImpOre), nullptr);
    EXPECT_TRUE(loaded.getNode(nImpOre)->local_only);
    ASSERT_NE(loaded.getNode(nExpIngot), nullptr);
    EXPECT_FALSE(loaded.getNode(nExpIngot)->local_only);
}

TEST(SubgraphViewTest, InactiveSumMetricsOmittedFromCardSummaryUntilEnabled) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_inactive_metric_test", "name": "SG Inactive Metric Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "globals": {
        "enable_pollution": { "type": "bool", "default": false }
      },
      "resources": [
        { "id": "ore", "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" }
      ],
      "metrics": {
        "power": { "label": "Power", "unit": "MW", "aggregate": "sum", "display": ["totals"] },
        "pollution": { "label": "Pollution", "unit": "gibbl/s", "aggregate": "sum", "display": ["totals"] },
        "computation": { "label": "Computation", "unit": "", "aggregate": "sum", "display": ["totals"] }
      },
      "profiles": {
        "smelter_prof": {
          "metrics": {
            "power": { "per_machine": "10.0" },
            "pollution": { "enabled": "global.enable_pollution", "per_machine": "25.0" },
            "computation": { "enabled": false, "per_machine": "1.0" }
          }
        }
      },
      "machines": [
        { "id": "smelter", "name": "Smelter", "profile": "smelter_prof" }
      ],
      "recipes": [
        { "id": "smelt", "name": "Smelt", "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 1.0]], "out": [["ingot", 1.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryGraph g(pkg);
    const uint64_t sg = g.addSubgraph("Smelting", kRootSubgraphId);
    const uint64_t n = g.addNode("Smelter", "smelt", "smelter");
    ASSERT_TRUE(g.setNodeSubgraph(n, sg));
    ASSERT_TRUE(g.setNodeMachineConstraint(n, 2.0, ConstraintMode::TARGET));

    FactorySolver solver;
    ASSERT_EQ(solver.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);

    // With enable_pollution == false and computation disabled, only active metric (power) appears
    {
        const SubgraphCanvasView view = buildSubgraphCanvasView(g, &solver, kRootSubgraphId);
        const SubgraphCardView* card = findCard(view, sg);
        ASSERT_NE(card, nullptr);
        ASSERT_EQ(card->summary_metrics.size(), 1u);
        EXPECT_EQ(card->summary_metrics[0].metric_id, "power");
        EXPECT_NEAR(card->summary_metrics[0].value, 20.0, 1e-4);
    }

    // Enabling global.enable_pollution immediately surfaces pollution on the subgraph card
    ASSERT_TRUE(g.setGlobalParam("enable_pollution", gamedata::ParamValue::boolean(true)));
    ASSERT_EQ(solver.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    {
        const SubgraphCanvasView view = buildSubgraphCanvasView(g, &solver, kRootSubgraphId);
        const SubgraphCardView* card = findCard(view, sg);
        ASSERT_NE(card, nullptr);
        ASSERT_EQ(card->summary_metrics.size(), 2u);
        EXPECT_EQ(card->summary_metrics[0].metric_id, "power");
        EXPECT_EQ(card->summary_metrics[1].metric_id, "pollution");
        EXPECT_NEAR(card->summary_metrics[1].value, 50.0, 1e-4);
    }
}
